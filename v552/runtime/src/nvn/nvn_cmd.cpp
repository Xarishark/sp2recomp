// NVN command buffers (docs/NVN.md, N3): recording. Each nvnCommandBuffer* call appends a Cmd to the buffer's list;
// nvnCommandBufferEndRecording turns the list into an NVNcommandHandle, which the game submits (possibly many times)
// or calls from other command buffers. Replaying into Vulkan is nvn_vk.cpp's job.
//
// Signatures from the game's call sites (nvn_trace.txt): SetRenderTargets(cmd, n, const NVNtexture* const* colors,
// const NVNtextureView* const* views, const NVNtexture* depth, const NVNtextureView* depthView);
// ClearColor(cmd, int index, const float* rgba, int channelMask); ClearDepthStencil(cmd, float depth [s0],
// NVNboolean depthMask, int stencil, int stencilMask); SetViewport / SetScissor(cmd, int x, int y, int w, int h);
// CallCommands(cmd, int count, const NVNcommandHandle*).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <thread>

#include "nvn.h"
#include "nvn_shaders.h"
#include "command_compaction.h"
#include "command_storage.h"

namespace nx::nvn {

std::shared_ptr<CmdList> peek_list(uint64_t handle);

namespace {

struct CommandBuffer : Object {
    std::mutex lock;
    std::shared_ptr<CmdList> recording = std::make_shared<CmdList>();
    // The memory the game hands over (AddCommandMemory / AddControlMemory) and what recording "uses" of it. Engines
    // look at the used amounts right after EndRecording (a list that used nothing is dropped, never submitted) and
    // at the free ones (to add memory in time), so usage grows with the commands recorded, survives EndRecording
    // and BeginRecording like the real memory does, and is given back only when memory is added. It never reaches
    // the total.
    uint64_t command_size = 0, control_size = 0;
    uint64_t command_base = 0, control_base = 0;  // usage before this recording
    uint64_t command_memory = 0;                  // the memory added last: its GPU address (see AddCommandMemory)
    uint64_t command_pool = 0;                    // its NVNmemoryPool*
};

constexpr uint64_t kCommandBytes = 16, kControlBytes = 4;  // per recorded command

uint64_t used(uint64_t size, uint64_t base, size_t cmds, uint64_t per) {
    return std::min(base + cmds * per, size > 64 ? size - 64 : 0);
}

// A handle lives as long as its command memory: on the GPU a list is valid until the game records over the memory it
// used, so a newer list recorded over the same bytes (our usage estimate, command_base) drops the older ones. Engines
// record some lists once and call them for a long time: Wonder's file select called handles 0x77a/0x77b recorded ~100k
// lists earlier, and every character's draw lists are recorded when a course loads and first called only after the
// intro (a count limit dropped them before that and the characters were never drawn, docs/nvn/DEBUG.md #26).
// kKeepHandles is only a safety net: past it the oldest lists that were used but not since they were queued go.
struct HandleEntry {
    std::shared_ptr<CmdList> list;
    uint64_t queued = 0, used = 0;  // g_handle_clock values
    uint64_t start = 0, end = 0;    // command memory bytes: memory address + usage estimate
    uint64_t pool = 0;              // the NVNmemoryPool* of that memory
    uint64_t cb = 0;                // the NVNcommandBuffer* it was recorded in
    double t = 0;                   // seconds since the first list, when it was recorded
    uint64_t calls = 0;             // lookups (replays and submits)
};
uint64_t g_cross_pool_drops = 0;  // lists dropped by a list recorded in another pool (only with NX_CMD_REGION_OLD)
uint64_t g_cross_cb_drops = 0;    // lists dropped by a list recorded in another command buffer (NX_TRACE_CMDMEM)

// Where command memory is, for the overlap rule above: the pool's GPU address plus the offset. It was the
// NVNmemoryPool* (the guest struct's address) plus the offset: pool structs sit a few hundred bytes apart while the
// offsets reach megabytes, so a list recorded in one pool "overlapped" lists of another and dropped them. Wonder records
// its draw lists when a course loads; a dropped one left its draws on the vertex buffers bound before them (exploded
// geometry at course 1-1's start for the session, DEBUG-2 #90). NX_CMD_REGION_OLD=1: the old key.
uint64_t command_memory_address(uint64_t pool, uint64_t offset) {
    static const bool old = std::getenv("NX_CMD_REGION_OLD") != nullptr;
    if (!old)
        if (auto* p = get<MemoryPool>(pool)) return p->gpu + offset;
    return pool + offset;
}
std::map<uint64_t, std::pair<uint64_t, uint64_t>> g_regions;  // start -> (end, handle)
std::mutex g_handles_lock;
std::map<uint64_t, HandleEntry> g_handles;
struct KeptList {
    std::shared_ptr<CmdList> list;
    uint64_t used = 0;
    uint64_t storage = 0; // original command-memory GPU address, not recycled pool object address
    std::unique_ptr<PackedCommandArrays> packed;
    bool incompressible = false;
    uint64_t last_call_ns = 0;
    uint64_t array_bytes = 0; // maintained under g_handles_lock, including packed storage
};
std::map<uint64_t, KeptList> g_kept_lists;  // NX_KEEP_LISTS: dropped but still called
std::deque<std::pair<uint64_t, uint64_t>> g_kept_order;  // (handle, used serial), oldest first
std::deque<std::pair<uint64_t, uint64_t>> g_handle_order;  // (handle, queued at), oldest first
constexpr size_t kKeepHandles = 1 << 18;
uint64_t g_handle_clock = 0;

// PATCH-KEPT-LRU: dropped lists were kept forever by handle (up to 400k, ~60-100 KB each): Splatoon 2's tutorial
// reached 110k in eight minutes and the process crossed 13 GB with only ~2 GB of live images.  Only a few kept lists
// are actually replayed (the log's kept-call rate is a handful per frame), so keep the hottest ones and evict the
// cold per-frame lists.  NX_KEEP_LISTS_MAX overrides the cap.
size_t kept_list_cap() {
    static const size_t n = [] {
        const char* e = std::getenv("NX_KEEP_LISTS_MAX");
        return e ? size_t(std::strtoull(e, nullptr, 0)) : size_t(8192);
    }();
    return n;
}
// Immutable recording arrays only. Shared texture metadata and replay-mutated
// scan caches are intentionally excluded from this allocation census.
uint64_t recorded_list_bytes(const CmdList& list) {
    uint64_t bytes = list.cmds.capacity() * sizeof(Cmd) +
        list.blobs.capacity() * sizeof(std::vector<uint8_t>) +
        list.textures.capacity() * sizeof(std::shared_ptr<RecordedTexture>);
    for (const auto& blob : list.blobs) bytes += blob.capacity();
    return bytes;
}
uint64_t kept_byte_budget() {
    static const uint64_t bytes = [] {
        const char* value = std::getenv("NX_KEEP_LISTS_MB"); char* end = nullptr;
        uint64_t mb = value ? std::strtoull(value, &end, 10) : 256;
        if ((value && (!*value || !end || *end)) || (mb && (mb < 16 || mb > 2048))) mb = 256;
        return mb << 20; // zero disables packing for controlled comparisons
    }();
    return bytes;
}
uint64_t kept_array_bytes(const KeptList& entry) {
    return entry.array_bytes;
}
uint64_t g_kept_array_bytes = 0;
void update_kept_bytes(KeptList& entry) {
    g_kept_array_bytes -= entry.array_bytes;
    entry.array_bytes = (entry.list ? recorded_list_bytes(*entry.list) : 0) + (entry.packed ? entry.packed->resident_bytes() : 0);
    g_kept_array_bytes += entry.array_bytes;
}
auto erase_kept_list(std::map<uint64_t, KeptList>::iterator it) {
    g_kept_array_bytes -= it->second.array_bytes;
    return g_kept_lists.erase(it);
}
uint64_t g_command_packs = 0, g_command_restores = 0;
uint64_t g_command_pack_peak_ns = 0, g_command_restore_peak_ns = 0;
uint64_t g_command_maintenance_peak_ns = 0, g_command_pack_rejected = 0;
uint64_t g_command_autonomous_passes = 0;
uint64_t command_now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
struct CommandPackTask {
    uint64_t handle = 0, serial = 0, elapsed_ns = 0;
    std::shared_ptr<CmdList> list;
    std::unique_ptr<PackedCommandArrays> packed;
    CmdList retired; // detached buffers are freed by the worker, never during commit
    bool cleanup = false;
};
void continue_command_packing();
class CommandPackWorker {
    using Continuation = void (*)();
    std::mutex lock_;
    std::condition_variable wake_, changed_;
    bool stop_ = false, busy_ = false;
    std::optional<CommandPackTask> job_, result_;
    Continuation continuation_ = nullptr;
    std::thread thread_;
    void continue_if_running() {
        Continuation next;
        { std::lock_guard lock(lock_); next = stop_ ? nullptr : continuation_; }
        // Never acquire the cache lock while holding the worker lock. Recorder
        // polling takes those locks in the opposite order.
        if (next) next();
    }
    void run() {
        for (;;) {
            CommandPackTask task;
            {
                std::unique_lock lock(lock_);
                if (!wake_.wait_for(lock, std::chrono::milliseconds(100), [&] { return stop_ || job_.has_value(); })) {
                    lock.unlock();
                    // Hot or shared lists may become cold after recording
                    // stops. Recheck eligibility without needing another frame.
                    continue_if_running();
                    continue;
                }
                if (stop_) break;
                task = std::move(*job_); job_.reset();
            }
            if (task.cleanup) {
                // All large deallocations, including stale jobs after a pool
                // finalization, happen without the command-handle lock.
                task = {};
                { std::lock_guard lock(lock_); busy_ = false; }
                changed_.notify_all();
                continue_if_running();
            } else {
                const uint64_t started = command_now_ns();
                task.packed = PackedCommandArrays::create(*task.list);
                task.elapsed_ns = command_now_ns() - started;
                { std::lock_guard lock(lock_); result_.emplace(std::move(task)); }
                changed_.notify_all();
                continue_if_running();
            }
        }
    }
public:
    explicit CommandPackWorker(Continuation next = nullptr) : continuation_(next), thread_([this] { run(); }) {}
    ~CommandPackWorker() {
        { std::lock_guard lock(lock_); stop_ = true; }
        wake_.notify_one(); thread_.join();
    }
    bool busy() { std::lock_guard lock(lock_); return busy_; }
    bool submit(CommandPackTask&& task) {
        std::lock_guard lock(lock_);
        if (busy_ || stop_) return false;
        busy_ = true; job_.emplace(std::move(task)); wake_.notify_one(); return true;
    }
    std::optional<CommandPackTask> take() {
        std::lock_guard lock(lock_);
        if (!result_) return {};
        auto result = std::move(result_); result_.reset(); busy_ = false; return result;
    }
    // Deterministic synchronization for standalone ownership tests. Runtime
    // maintenance only polls take()/busy() and never waits for the codec.
    void wait() {
        std::unique_lock lock(lock_);
        changed_.wait(lock, [&] { return !busy_ || result_.has_value(); });
    }
#ifdef NVN_COMMAND_CACHE_TESTING
    // Pause pumping only in the standalone fixture to force deterministic races
    // and reproduce the former recorder-dependent scheduling gap.
    void test_continuation(Continuation next) { std::lock_guard lock(lock_); continuation_ = next; }
#endif
};
CommandPackWorker& command_pack_worker() {
    // Constructed on first cache maintenance, before its byte budget is hit;
    // joined before the global handle caches are destroyed at process exit.
    static CommandPackWorker worker(continue_command_packing);
    return worker;
}
// Compression, allocation, shrinking and detached-buffer frees run on a single
// worker. The recording thread does bounded selection and O(1) byte accounting.
// The budget remains advisory for hot, referenced or incompressible data.
void trim_kept_arrays(bool from_worker = false) {
    const uint64_t started = command_now_ns();
    struct Timing { uint64_t start; bool worker; ~Timing() { if (!worker) g_command_maintenance_peak_ns = std::max(g_command_maintenance_peak_ns, command_now_ns() - start); } } timing{started, from_worker};
    const uint64_t budget = kept_byte_budget();
    if (!budget) return;
    auto& worker = command_pack_worker();
    if (auto completed = worker.take()) {
        auto& task = *completed;
        g_command_pack_peak_ns = std::max(g_command_pack_peak_ns, task.elapsed_ns);
        auto found = g_kept_lists.find(task.handle);
        if (found != g_kept_lists.end()) {
            auto& entry = found->second;
            // The worker owns the second reference. A replay/submit, renewed
            // call, replacement or finalized pool cancels this commit safely.
            const bool same = entry.list == task.list && entry.used == task.serial;
            if (same && task.packed && entry.list.use_count() == 2 && g_kept_array_bytes > budget) {
                task.retired.cmds.swap(entry.list->cmds);
                task.retired.blobs.swap(entry.list->blobs);
                entry.packed = std::move(task.packed);
                update_kept_bytes(entry); ++g_command_packs;
            } else if (same && !task.packed) entry.incompressible = true;
            else ++g_command_pack_rejected;
        } else ++g_command_pack_rejected;
        task.cleanup = true;
        // All producers hold g_handles_lock. A rejected cleanup submit means
        // process shutdown has begun; the task can release its owners here.
        worker.submit(std::move(task));
        return;
    }
    if (worker.busy() || g_kept_array_bytes <= budget) return;
    static uint64_t cursor = 0;
    // Scan stable live handles, not indices into the LRU event queue. Repeated
    // calls append stale events and count eviction pops its front: a positional
    // cursor can chase those changes forever while eligible arrays are skipped.
    auto candidate = g_kept_lists.upper_bound(cursor);
    if (candidate == g_kept_lists.end()) candidate = g_kept_lists.begin();
    const size_t scans = std::min(g_kept_lists.size(), size_t(64));
    for (size_t scan = 0; scan < scans; ++scan) {
        const uint64_t handle = candidate->first; cursor = handle;
        auto& entry = candidate->second;
        if (++candidate == g_kept_lists.end()) candidate = g_kept_lists.begin();
        if (!entry.list || entry.packed || entry.incompressible || entry.list.use_count() != 1) continue;
        // A recently called list is likely part of the next frame too. Keeping
        // two seconds of hot data avoids repeated pack/restore churn. A hot set
        // larger than the target is valid and reported as an advisory overage.
        if (entry.last_call_ns && started - entry.last_call_ns < 2000000000ull) continue;
        // One outstanding job bounds temporary source+encoded storage. Large
        // outliers remain valid rather than expanding an unbounded work queue.
        if (entry.array_bytes > (16ull << 20)) continue;
        CommandPackTask task; task.handle = handle; task.serial = entry.used; task.list = entry.list;
        worker.submit(std::move(task));
        break;
    }
}
void continue_command_packing() {
    // Finish commits and schedule the next bounded job even when the recorder
    // slows or becomes idle. Codec work and buffer destruction stay outside
    // this lock; a paused/long frame must not strand completed cold storage.
    std::lock_guard lock(g_handles_lock);
    ++g_command_autonomous_passes;
    trim_kept_arrays(true);
}
void touch_kept(uint64_t h, KeptList& k) {
    k.used = ++g_handle_clock;
    g_kept_order.push_back({h, k.used});
}
void keep_list(uint64_t h, const HandleEntry& source) {
    auto& k = g_kept_lists[h];
    k.packed.reset(); k.incompressible = false;
    k.last_call_ns = source.calls ? command_now_ns() : 0;
    k.list = source.list;
    update_kept_bytes(k);
    k.storage = source.start;
    touch_kept(h, k);
    const size_t cap = kept_list_cap();
    if (g_kept_order.size() > 2 * g_kept_lists.size() + 4096) {
        std::deque<std::pair<uint64_t, uint64_t>> live;
        for (auto& e : g_kept_order)
            if (auto it = g_kept_lists.find(e.first); it != g_kept_lists.end() && it->second.used == e.second)
                live.push_back(e);
        g_kept_order.swap(live);
    }
    while (g_kept_lists.size() > cap && !g_kept_order.empty()) {
        auto [old, used] = g_kept_order.front();
        g_kept_order.pop_front();
        auto it = g_kept_lists.find(old);
        if (it == g_kept_lists.end() || it->second.used != used) continue;
        erase_kept_list(it);
    }
    // O(1) accounting and asynchronous polling keep up with cache turnover;
    // the codec and its cleanup never run on this thread.
    trim_kept_arrays();
}
std::atomic<uint64_t> g_next_handle{1};

// The safety net counted g_handle_order, which keeps an entry for every list recorded, also those already dropped by
// the overlap rule: past 2^18 lists ever recorded (2-3 minutes of play) it ran on every EndRecording and dropped any
// live list not called in the last 2^18 recordings. The world map's lists, recorded at its first visit and not called
// while Mario was in a course for 3 minutes, were gone on the way back: the map lavender with black wedges for good
// (DEBUG-2 #77, #91). Now it counts live lists (g_handles) and stale queue entries are compacted away.
// NX_HANDLES_OLD=1: the old count. NX_KEEP_HANDLES=<n>: the limit (to reproduce it quickly).
bool handles_old() {
    static const bool on = std::getenv("NX_HANDLES_OLD") != nullptr;
    return on;
}
size_t keep_handles() {
    static const size_t n = [] {
        const char* e = std::getenv("NX_KEEP_HANDLES");
        return e ? size_t(std::strtoull(e, nullptr, 0)) : kKeepHandles;
    }();
    return n;
}
double seconds_now() {
    static const auto t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// NX_CMD_DROPS=1: what dropped each list (a ring by handle), told when a dropped handle is called (explain_handle).
struct Dropped {
    uint64_t handle = 0, by = 0;  // by: the list recorded over it; 0: the safety net
    uint64_t start = 0, end = 0, pool = 0, cb = 0, calls = 0;
    uint64_t by_start = 0, by_end = 0, by_pool = 0, by_cb = 0;
    float t = 0, t_drop = 0;
};
constexpr size_t kDropRing = 1 << 19;
std::vector<Dropped> g_dropped;
std::map<uint64_t, Dropped> g_aged_lists;  // the safety net's drops, by handle
uint64_t g_aged = 0, g_aged_called = 0, g_overlap_drops = 0, g_pool_drops = 0;
bool drops_on() {
    static const bool on = std::getenv("NX_CMD_DROPS") != nullptr;
    return on;
}
void note_drop(uint64_t h, const HandleEntry& e, uint64_t by, uint64_t by_start, uint64_t by_end, uint64_t by_pool,
               uint64_t by_cb) {
    static const bool life = std::getenv("NX_TRACE_CMDLIFE") != nullptr;
    static int life_n = 0;
    if (life && life_n++ < 4000)
        log("life: drop %llx by %llx cb %llx region [%llx,%llx) calls %llu", (unsigned long long)h,
            (unsigned long long)by, (unsigned long long)e.cb, (unsigned long long)e.start,
            (unsigned long long)e.end, (unsigned long long)e.calls);
    if (by == ~0ull) g_pool_drops++;
    else if (by) g_overlap_drops++;
    else g_aged++, g_aged_called += e.calls != 0;
    Dropped d{h,     by,       e.start, e.end,   e.pool, e.cb, e.calls, by_start, by_end, by_pool,
              by_cb, float(e.t), float(seconds_now())};
    if (!by) {  // few: kept by handle (the ring below is overwritten by later handles' overlap drops)
        if (g_aged_lists.size() > 100000) g_aged_lists.clear();
        g_aged_lists[h] = d;
    }
    if (!drops_on()) return;
    if (g_dropped.empty()) g_dropped.resize(kDropRing);
    g_dropped[h % kDropRing] = d;
}


void CommandBufferInitialize(CPU& c) {  // NVNboolean (NVNcommandBuffer*, NVNdevice*)
    make<CommandBuffer>(c.x[0]);
    c.x[0] = 1;
}

void CommandBufferFinalize(CPU& c) { destroy(c.x[0]); }

void CommandBufferBeginRecording(CPU& c) {
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        std::lock_guard lk(cb->lock);
        cb->recording = std::make_shared<CmdList>();
    }
}

void AddCommandMemory(CPU& c) {  // (cmd, const NVNmemoryPool*, ptrdiff_t offset, size_t size)
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        std::lock_guard lk(cb->lock);
        cb->command_size = c.x[3];
        cb->command_base = 0;
        cb->command_memory = command_memory_address(c.x[1], c.x[2]);
        cb->command_pool = c.x[1];
        static const bool trace = std::getenv("NX_TRACE_CMDMEM") != nullptr;
        static int n = 0;
        if (trace && n++ < 4000)
            log("nvn: AddCommandMemory cb %llx pool %llx offset %llx size %llx -> memory %llx (pool gpu %llx) lr %s",
                (unsigned long long)c.x[0], (unsigned long long)c.x[1], (unsigned long long)c.x[2],
                (unsigned long long)c.x[3], (unsigned long long)cb->command_memory,
                (unsigned long long)(get<MemoryPool>(c.x[1]) ? get<MemoryPool>(c.x[1])->gpu : 0),
                describe(c.x[30]).c_str());
        if (trace && ++n == 4001)
            log("nvn: AddCommandMemory: over 4000 calls");
    }
}

void AddControlMemory(CPU& c) {  // (cmd, void* memory, size_t size)
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        std::lock_guard lk(cb->lock);
        cb->control_size = c.x[2];
        cb->control_base = 0;
    }
}

template <bool Command, int What>  // What: 0 used, 1 size, 2 free
void memory_query(CPU& c) {
    auto* cb = get<CommandBuffer>(c.x[0]);
    if (!cb) {
        c.x[0] = 0;
        return;
    }
    std::lock_guard lk(cb->lock);
    uint64_t size = Command ? cb->command_size : cb->control_size;
    uint64_t u = used(size, Command ? cb->command_base : cb->control_base, cb->recording->cmds.size(),
                      Command ? kCommandBytes : kControlBytes);
    c.x[0] = What == 0 ? u : What == 1 ? size : size - u;
}

std::atomic<uint64_t> g_ends{0}, g_end_cmds{0}, g_calls{0}, g_no_cb{0};
std::atomic<uint64_t> g_command_compact_saved{0};
std::atomic<uint64_t> g_skin_lists{0}, g_skin_calls{0}, g_skin_replays{0};

bool skinned_program(uint64_t program) {
    if (const auto sh = program_shaders(program))
        for (const ShaderInfo* s : *sh)
            if (s->stage == ShaderStage::Vertex)
                for (const ShaderIo& in : s->refl.inputs)
                    if (in.location == 6) return true;
    return false;
}

void CommandBufferEndRecording(CPU& c) {  // NVNcommandHandle
    std::shared_ptr<CmdList> list = std::make_shared<CmdList>();
    uint64_t start = 0, end = 0, pool = 0;
    const uint64_t cb_guest = c.x[0];
    if (auto* cb = get<CommandBuffer>(c.x[0])) {
        std::lock_guard lk(cb->lock);
        size_t n = cb->recording->cmds.size() + 1;  // + the end of the list, so even an empty one used something
        start = cb->command_memory + cb->command_base;
        pool = cb->command_pool;
        cb->command_base = used(cb->command_size, cb->command_base, n, kCommandBytes);
        end = std::max(cb->command_memory + cb->command_base, start + 1);
        cb->control_base = used(cb->control_size, cb->control_base, n, kControlBytes);
        list.swap(cb->recording);
    }
    // The swapped recording has not been published in either handle cache or
    // any submit. Compact here only: moving arrays in keep_list would race an
    // existing replay reader of that same shared CmdList.
    static const bool compact = [] {
        const char* value = std::getenv("NX_COMPACT_CMD_LISTS");
        return !value || value[0] != '0';
    }();
    if (compact) g_command_compact_saved.fetch_add(compact_recorded_list(*list), std::memory_order_relaxed);
    list->epoch = current_epoch();
    g_ends++;
    g_end_cmds += list->cmds.size();
    uint64_t h = g_next_handle++;
    list->handle = h;
    if (skin_lists_on()) {
        size_t draws = 0, calls = 0;
        for (const Cmd& k : list->cmds) {
            list->skinned += k.op == Cmd::BindProgram && skinned_program(k.a[0]);
            draws += k.op == Cmd::DrawArrays || k.op == Cmd::DrawElements;
            calls += k.op == Cmd::CallList;
        }
        if (list->skinned && g_skin_lists++ < 40)
            log("skinlists: recorded handle %llx in cmd %llx: %u skinned binds, %zu draws, %zu calls, %zu cmds",
                (unsigned long long)h, (unsigned long long)c.x[0], list->skinned, draws, calls, list->cmds.size());
    }
    if ((g_ends & 4095) == 0)
        log("nvn: %llu lists ended (%llu commands), %llu CallCommands, %llu records into unknown command buffers%s",
            (unsigned long long)g_ends.load(), (unsigned long long)g_end_cmds.load(), (unsigned long long)g_calls.load(),
            (unsigned long long)g_no_cb.load(),
            skin_lists_on() ? (" ; skinned lists " + std::to_string(g_skin_lists.load()) + " recorded, " +
                               std::to_string(g_skin_calls.load()) + " calls to them recorded, " +
                               std::to_string(g_skin_replays.load()) + " replays")
                                  .c_str()
                            : "");
    static const bool trace_lists = std::getenv("NX_NVN_LISTS") != nullptr;
    if (trace_lists && g_ends > 20000 && g_ends < 20200) {
        size_t draws = 0, calls = 0;
        for (auto& k : list->cmds) {
            draws += k.op == Cmd::DrawArrays || k.op == Cmd::DrawElements;
            calls += k.op == Cmd::CallList;
        }
        log("nvn list: end %llx -> handle %llu: %zu cmds, %zu draws, %zu calls, lr %s", (unsigned long long)c.x[0],
            (unsigned long long)h, list->cmds.size(), draws, calls, describe(c.x[30]).c_str());
    }
    {
        std::lock_guard lk(g_handles_lock);
        uint64_t now = ++g_handle_clock;
        // Older lists recorded over these bytes are gone.
        auto r = g_regions.lower_bound(start);
        if (r != g_regions.begin()) --r;
        while (r != g_regions.end() && r->first < end) {
            if (r->second.first > start) {
                if (auto old = g_handles.find(r->second.second); old != g_handles.end()) {
                    if (old->second.pool != pool && ++g_cross_pool_drops <= 5)
                        log("nvn: list %llx (pool %llx) dropped by list %llx recorded in pool %llx",
                            (unsigned long long)old->first, (unsigned long long)old->second.pool, (unsigned long long)h,
                            (unsigned long long)pool);
                    if (old->second.cb != cb_guest && ++g_cross_cb_drops <= 40)
                        log("nvn: list %llx (cb %llx) dropped by list %llx (cb %llx): [%llx,%llx) vs [%llx,%llx)",
                            (unsigned long long)old->first, (unsigned long long)old->second.cb, (unsigned long long)h,
                            (unsigned long long)cb_guest, (unsigned long long)old->second.start,
                            (unsigned long long)old->second.end, (unsigned long long)start, (unsigned long long)end);
                    note_drop(old->first, old->second, h, start, end, pool, cb_guest);
                    // Splatoon 2 records its per-frame lists once and submits them for the whole session. The drop
                    // above only says the usage estimate says the bytes were reused (it saturates: used() clamps at
                    // size-64, after which every recording looks like it starts at the same byte and drops the one
                    // before it). Dropped handles it still submits replayed nothing, so every frame was missing its
                    // content (black). Keep the recorded list and serve later submits and calls from it; the safety net
                    // and the cap below bound the memory. NX_NO_KEEP_LISTS=1: the old behaviour (Wonder's engines
                    // re-record constantly and rely on the drop).
                    static const bool keep = std::getenv("NX_NO_KEEP_LISTS") == nullptr;
                        if (keep && old->second.list) keep_list(old->first, old->second);
                    g_handles.erase(old);
                }
                r = g_regions.erase(r);
            } else {
                ++r;
            }
        }
        g_regions[start] = {end, h};
        g_handles[h] = {list, now, 0, start, end, pool, cb_guest, seconds_now(), 0};
        static const bool life = std::getenv("NX_TRACE_CMDLIFE") != nullptr;
        static int life_n = 0;
        if (life && life_n++ < 4000)
            log("life: record %llx cb %llx [%llx,%llx) pool %llx cmds %zu", (unsigned long long)h,
                (unsigned long long)cb_guest, (unsigned long long)start, (unsigned long long)end,
                (unsigned long long)pool, list->cmds.size());
        g_handle_order.push_back({h, now});
        // The safety net (see handles_old): over the limit of live lists, the oldest not called since they were
        // queued go. The queue's entries of lists already dropped are compacted away when they outnumber the live.
        const bool old_rule = handles_old();
        if (!old_rule && g_handle_order.size() > 2 * g_handles.size() + 4096) {
            std::deque<std::pair<uint64_t, uint64_t>> live;
            for (auto& e : g_handle_order)
                if (auto it = g_handles.find(e.first); it != g_handles.end() && it->second.queued == e.second)
                    live.push_back(e);
            g_handle_order.swap(live);
        }
        const size_t keep = keep_handles();
        for (size_t turns = g_handle_order.size();
             (old_rule ? g_handle_order.size() : g_handles.size()) > keep && turns && !g_handle_order.empty(); turns--) {
            auto [old, queued] = g_handle_order.front();
            g_handle_order.pop_front();
            auto it = g_handles.find(old);
            if (it == g_handles.end() || it->second.queued != queued) continue;  // dropped, or queued again later
            if (it->second.used > queued || !it->second.used) {  // in use, or not called yet: queue it again
                it->second.queued = ++g_handle_clock;
                g_handle_order.push_back({old, it->second.queued});
            } else {
                auto reg = g_regions.find(it->second.start);
                if (reg != g_regions.end() && reg->second.second == old) g_regions.erase(reg);
                note_drop(old, it->second, 0, 0, 0, 0, 0);
                g_handles.erase(it);
            }
        }
        // One compact owner census per 4096 recordings, enabled only by the
        // manual memory test helper. No command contents or replay input changes.
        static const bool memory_stats = std::getenv("NX_CMD_MEMORY_STATS") != nullptr;
        if (memory_stats && (g_ends & 4095) == 0) {
            uint64_t active_bytes = 0, kept_bytes = 0;
            for (const auto& [handle, entry] : g_handles)
                if (entry.list) active_bytes += recorded_list_bytes(*entry.list);
            for (const auto& [handle, entry] : g_kept_lists)
                kept_bytes += kept_array_bytes(entry);
            log("nvn: command arrays retained: active %zu (%llu MiB), kept %zu (%llu MiB); excludes shared texture metadata",
                g_handles.size(), (unsigned long long)(active_bytes >> 20), g_kept_lists.size(),
                (unsigned long long)(kept_bytes >> 20));
            log("nvn: command compaction: %llu MiB cumulative allocation capacity removed before publication",
                (unsigned long long)(g_command_compact_saved.load(std::memory_order_relaxed) >> 20));
            size_t packed_count = 0; uint64_t packed_bytes = 0;
            uint64_t ready_bytes = 0, held_bytes = 0, recent_bytes = 0, unpackable_bytes = 0, oversized_bytes = 0;
            const uint64_t census_now = command_now_ns();
            for (const auto& [handle, entry] : g_kept_lists) {
                if (entry.packed) { ++packed_count; packed_bytes += entry.packed->resident_bytes(); }
                else if (entry.incompressible) unpackable_bytes += entry.array_bytes;
                else if (entry.array_bytes > (16ull << 20)) oversized_bytes += entry.array_bytes;
                else if (entry.list.use_count() != 1) held_bytes += entry.array_bytes;
                else if (entry.last_call_ns && census_now - entry.last_call_ns < 2000000000ull) recent_bytes += entry.array_bytes;
                else ready_bytes += entry.array_bytes;
            }
            log("nvn: command cold storage: %zu packed (%llu MiB), budget %llu MiB, %llu packs, %llu restores; referenced/incompressible arrays may exceed budget",
                packed_count, (unsigned long long)(packed_bytes >> 20), (unsigned long long)(kept_byte_budget() >> 20),
                (unsigned long long)g_command_packs, (unsigned long long)g_command_restores);
            log("nvn: command cold storage peak codec time: pack %.3f ms, restore %.3f ms",
                double(g_command_pack_peak_ns) / 1e6, double(g_command_restore_peak_ns) / 1e6);
            log("nvn: command background packing: recorder maintenance peak %.3f ms, %llu stale/pinned jobs rejected; byte ledger %llu MiB",
                double(g_command_maintenance_peak_ns) / 1e6, (unsigned long long)g_command_pack_rejected,
                (unsigned long long)(g_kept_array_bytes >> 20));
            log("nvn: command unpacked arrays: ready %llu MiB, held %llu MiB, recent %llu MiB, unpackable %llu MiB, oversized %llu MiB; autonomous passes %llu",
                (unsigned long long)(ready_bytes >> 20), (unsigned long long)(held_bytes >> 20),
                (unsigned long long)(recent_bytes >> 20), (unsigned long long)(unpackable_bytes >> 20),
                (unsigned long long)(oversized_bytes >> 20), (unsigned long long)g_command_autonomous_passes);
        }
        if ((g_ends & 4095) == 0)
            log("nvn: handles: %zu live, %zu queued, %llu dropped by overlap, %llu with their pool, %llu by the safety "
                "net (%llu of them called before)",
                g_handles.size(), g_handle_order.size(), (unsigned long long)g_overlap_drops,
                (unsigned long long)g_pool_drops, (unsigned long long)g_aged, (unsigned long long)g_aged_called);
    }
    c.x[0] = h;
}

void SetRenderTargets(CPU& c) {
    Cmd cmd{Cmd::SetRenderTargets};
    uint32_t n = std::min<uint32_t>(uint32_t(c.x[1]), 8);
    cmd.n = n;
    // PATCH-RT-TRACE-WINDOW: the old cap was a hard 60 calls from process start, which lands in boot and never
    // reaches the news frames. NX_TRACE_RT_COUNT raises it (default 60) and NX_TRACE_RT_FROM_FRAME gates it by frame.
    // The frame test is evaluated per call on purpose - a static initialiser would latch on the first boot call.
    static const bool rt_trace = std::getenv("NX_TRACE_RT") != nullptr;
    static const long rt_cap = [] {
        const char* e = std::getenv("NX_TRACE_RT_COUNT");
        return e ? std::strtol(e, nullptr, 10) : 60L;
    }();
    static const char* rt_from_env = std::getenv("NX_TRACE_RT_FROM_FRAME");
    static const uint64_t rt_from = rt_from_env ? std::strtoull(rt_from_env, nullptr, 10) : 0ull;
    static long rt_n = 0;
    const bool rt_want = rt_trace && (!rt_from || g_frame.load() >= rt_from);
    if (rt_want && rt_n++ < rt_cap) {
        log("nvn: RT cmd %llx n %llu colors %llx views %llx depth %llx depthView %llx lr %s",
            (unsigned long long)c.x[0], (unsigned long long)c.x[1], (unsigned long long)c.x[2],
            (unsigned long long)c.x[3], (unsigned long long)c.x[4], (unsigned long long)c.x[5],
            describe(c.x[30]).c_str());
        for (uint32_t k = 0; k < n && c.x[2]; k++) {
            uint64_t tp = ld<uint64_t>(c.x[2] + 8 * k);
            log("nvn: RT   color[%u] %llx -> %llx %llx %llx %llx", k, (unsigned long long)tp,
                (unsigned long long)(tp ? ld<uint64_t>(tp) : 0), (unsigned long long)(tp ? ld<uint64_t>(tp + 8) : 0),
                (unsigned long long)(tp ? ld<uint64_t>(tp + 16) : 0), (unsigned long long)(tp ? ld<uint64_t>(tp + 24) : 0));
        }
        for (uint32_t k = 0; k < n && c.x[3]; k++) {
            uint64_t vp = ld<uint64_t>(c.x[3] + 8 * k);
            log("nvn: RT   view[%u]  %llx -> %llx %llx", k, (unsigned long long)vp,
                (unsigned long long)(vp ? ld<uint64_t>(vp) : 0), (unsigned long long)(vp ? ld<uint64_t>(vp + 8) : 0));
        }
        if (c.x[2]) {
            log("nvn: RT   colors-array %llx holds %llx %llx %llx %llx", (unsigned long long)c.x[2],
                (unsigned long long)ld<uint64_t>(c.x[2]), (unsigned long long)ld<uint64_t>(c.x[2] + 8),
                (unsigned long long)ld<uint64_t>(c.x[2] + 16), (unsigned long long)ld<uint64_t>(c.x[2] + 24));
            log("nvn: RT   cmd mem    %llx: %llx %llx %llx %llx", (unsigned long long)c.x[0],
                (unsigned long long)ld<uint64_t>(c.x[0]), (unsigned long long)ld<uint64_t>(c.x[0] + 8),
                (unsigned long long)ld<uint64_t>(c.x[0] + 16), (unsigned long long)ld<uint64_t>(c.x[0] + 24));
        }
    }
    // PATCH-RT-BAD-TARGET-BEGIN: a colour target outside the guest address space (seen: -8).
    for (uint32_t k = 0; k < n && c.x[2]; k++) {
        uint64_t tp = ld<uint64_t>(c.x[2] + 8 * k);
        if (tp < 0x100000000ull || tp >= 0x8000000000ull) {
            static int bad_n = 0;
            if (bad_n++ < 8)
                log("nvn: RT color[%u] out-of-range %llx (n=%u) lr %s", k, (unsigned long long)tp, n,
                    describe(c.x[30]).c_str());
        }
    }
    // PATCH-RT-BAD-TARGET-END
    // PATCH-RT-RESOLVE-AT-RECORD: freeze each colour target's identity now, at record time, not at replay.
    //
    // agl hands nvnCommandBufferSetRenderTargets an array of NVNtexture pointers, and for its own render targets
    // those entries are DESCRIPTOR COPIES: one scratch member of the DrawContext, rewritten for every target it
    // binds. The same address therefore means different textures at different moments - in the news window
    // 6a00fff368 alone names 12 of them (6a00ffe910, 6a00ffe940, 6a00ffe9f0, 6a00ffeb30, ...) inside ONE command
    // buffer. Recording the address and resolving it while replaying reads whatever the guest wrote LAST, so
    // every pass that named that copy replayed into one image instead of the target it asked for. Keeping just the
    // named object's address is insufficient too: the object may already have been reinitialized while an older
    // descriptor copy still names its previous storage. Keep the copy's own fields for the lifetime of the list.
    // NX_NO_RT_RESOLVE_AT_RECORD=1: the old behaviour (bisecting).
    static const bool rt_resolve_at_record = std::getenv("NX_NO_RT_RESOLVE_AT_RECORD") == nullptr;
    std::vector<std::shared_ptr<RecordedTexture>> textures;
    for (uint32_t k = 0; k < n && c.x[2]; k++) {
        uint64_t tp = ld<uint64_t>(c.x[2] + 8 * k);
        if (rt_resolve_at_record && tp) {
            if (auto texture = record_texture_descriptor(tp)) {
                tp = texture->key;
                textures.push_back(std::move(texture));
            }
        }
        cmd.a[k] = tp;
    }
    cmd.a[8] = c.x[4];  // depth/stencil
    if (rt_resolve_at_record && c.x[4]) {
        if (auto texture = record_texture_descriptor(c.x[4])) {
            cmd.a[8] = texture->key;
            textures.push_back(std::move(texture));
        }
    }
    // The views pick the level and layer rendered to (a bloom chain renders each mip of one texture in turn).
    TargetViews tv;
    for (uint32_t k = 0; k < n && c.x[3]; k++) {
        ViewInfo v = read_view(c, ld<uint64_t>(c.x[3] + 8 * k));
        tv.level[k] = uint8_t(v.base_level), tv.layer[k] = uint16_t(v.min_layer), tv.format[k] = uint16_t(v.format);
    }
    ViewInfo dv = read_view(c, c.x[5]);
    tv.level[8] = uint8_t(dv.base_level), tv.layer[8] = uint16_t(dv.min_layer), tv.format[8] = uint16_t(dv.format);
    // NX_ATLAS_RT_TRACE=<hex>: is that texture bound as a colour target, and what did the port resolve it to? A
    // target the game binds but this port resolves to nothing (or to another object) is a pass it is not running.
    {
        static const bool rt_on = std::getenv("NX_ATLAS_RT_TRACE") != nullptr;
        static const bool shape_on = atlas_rt_shape_on();
        static const uint32_t sw = uint32_t(atlas_probe_create_want("NX_ATLAS_RT_SHAPE_W", 0));
        static const uint32_t sh = uint32_t(atlas_probe_create_want("NX_ATLAS_RT_SHAPE_H", 0));
        static const uint32_t sf = uint32_t(atlas_probe_create_want("NX_ATLAS_RT_SHAPE_FMT", 0));
        if (rt_on || shape_on)
            for (uint32_t k = 0; k < n && c.x[2]; k++) {
                uint64_t named = ld<uint64_t>(c.x[2] + 8 * k);
                uint64_t direct = named ? texture_descriptor_ref(named) : 0;
                const uint64_t h = direct ? direct : named;
                bool hit = rt_on && (atlas_rt_trace_on(named) || (direct && atlas_rt_trace_on(direct)));
                if (shape_on && h) {
                    const Texture* tx = get<Texture>(h);
                    if (tx && tx->width == sw && tx->height == sh && (!sf || tx->format == sf)) hit = true;
                }
                if (hit) {
                    atlas_rt_trace_note(h, k, cmd.a[k], n, k < 9 ? tv.level[k] : 0, k < 9 ? tv.layer[k] : 0);
                    // NX_ATLAS_RT_CALLER=1: the guest function that asked for this render target. Comparing it for the
                    // drawn-into atlas and the never-drawn one is the point: same shape, same creator, one request.
                    static const bool caller_on = std::getenv("NX_ATLAS_RT_CALLER") != nullptr;
                    if (caller_on) {
                        static std::set<std::string> seen;
                        std::string who = describe(c.x[30]);
                        char key[256];
                        std::snprintf(key, sizeof key, "%llx|%s", (unsigned long long)h, who.c_str());
                        if (seen.insert(key).second && seen.size() <= 120)
                            log("atlas caller: target %llx asked for by %s", (unsigned long long)h, who.c_str());
                    }
                }
            }
    }
    record(c.x[0], cmd, &tv, sizeof tv, std::move(textures));
}

void ClearColor(CPU& c) {
    Cmd cmd{Cmd::ClearColor};
    cmd.n = uint32_t(c.x[1]);
    if (c.x[2]) std::memcpy(cmd.f, reinterpret_cast<const void*>(c.x[2]), 16);
    cmd.mask = uint32_t(c.x[3]);
    record(c.x[0], cmd);
}

void ClearDepthStencil(CPU& c) {
    Cmd cmd{Cmd::ClearDepthStencil};
    cmd.f[0] = c.v[0].f32[0];
    cmd.mask = (c.x[1] & 1) | ((uint32_t(c.x[3]) & 0xFF) << 8);  // depth mask, stencil mask
    cmd.i[0] = int32_t(c.x[2]);
    record(c.x[0], cmd);
}

void SetViewport(CPU& c) {
    Cmd cmd{Cmd::SetViewport};
    for (int k = 0; k < 4; k++) cmd.i[k] = int32_t(c.x[1 + k]);
    record(c.x[0], cmd);
    static std::atomic<int> logged{0};
    if ((cmd.i[3] < 0 || cmd.i[2] < 0) && logged++ < 10)
        log("nvn: SetViewport with a negative size: %d %d %d %d", cmd.i[0], cmd.i[1], cmd.i[2], cmd.i[3]);
}

void SetScissor(CPU& c) {
    Cmd cmd{Cmd::SetScissor};
    for (int k = 0; k < 4; k++) cmd.i[k] = int32_t(c.x[1 + k]);
    record(c.x[0], cmd);
}

void CallCommands(CPU& c) {
    uint32_t n = uint32_t(c.x[1]);
    g_calls += n;
    for (uint32_t k = 0; k < n; k++) {
        Cmd cmd{Cmd::CallList};
        cmd.a[0] = ld<uint64_t>(c.x[2] + 8 * k);
        record(c.x[0], cmd);
        if (skin_lists_on())
            if (auto l = peek_list(cmd.a[0]); l && l->skinned && g_skin_calls++ < 40)
                log("skinlists: handle %llx called from cmd %llx", (unsigned long long)cmd.a[0],
                    (unsigned long long)c.x[0]);
    }
}

}  // namespace

void record(uint64_t guest, Cmd cmd, const void* blob, size_t size,
            std::vector<std::shared_ptr<RecordedTexture>> textures) {
    auto* cb = get<CommandBuffer>(guest);
    if (!cb) {
        g_no_cb++;
        return;
    }
    std::lock_guard lk(cb->lock);
    if (blob) {
        cmd.blob = uint32_t(cb->recording->blobs.size());
        auto* p = static_cast<const uint8_t*>(blob);
        cb->recording->blobs.emplace_back(p, p + size);
    }
    cb->recording->cmds.push_back(cmd);
    for (auto& texture : textures) cb->recording->textures.push_back(std::move(texture));
}

// A handle's list for the traces, without marking it used (which would keep it from being dropped).
std::shared_ptr<CmdList> peek_list(uint64_t handle) {
    std::lock_guard lk(g_handles_lock);
    auto it = g_handles.find(handle);
    return it == g_handles.end() ? nullptr : it->second.list;
}

bool skin_lists_on() {
    static const bool on = std::getenv("NX_TRACE_SKINLISTS") != nullptr;
    return on;
}

void skin_list_replayed(const CmdList& list, int depth) {
    if (list.skinned && g_skin_replays++ < 40)
        log("skinlists: handle %llx replayed at depth %d", (unsigned long long)list.handle, depth);
    // The first skinned lists' commands: P<vs> program binds (* skinned), D draws, C<handle> calls, op numbers else.
    static int dumped = 0;
    if (!list.skinned || dumped >= 3) return;
    dumped++;
    std::string s;
    for (const Cmd& k : list.cmds) {
        char b[64];
        if (k.op == Cmd::BindProgram) {
            const auto sh = program_shaders(k.a[0]);
            const ShaderInfo* vs = nullptr;
            for (const ShaderInfo* x : sh ? *sh : std::vector<const ShaderInfo*>{})
                if (x->stage == ShaderStage::Vertex) vs = x;
            std::snprintf(b, sizeof b, " P%s%.8s/%x", skinned_program(k.a[0]) ? "*" : "", vs ? vs->hash.c_str() : "-",
                          k.mask);
        } else if (k.op == Cmd::DrawArrays || k.op == Cmd::DrawElements) {
            std::snprintf(b, sizeof b, " D%u", uint32_t(k.op == Cmd::DrawElements ? k.i[0] : k.i[1]));
        } else if (k.op == Cmd::CallList) {
            auto l = peek_list(k.a[0]);
            size_t draws = 0, progs = 0;
            for (const Cmd& j : l ? l->cmds : std::vector<Cmd>{})
                draws += j.op == Cmd::DrawArrays || j.op == Cmd::DrawElements, progs += j.op == Cmd::BindProgram;
            if (l)
                std::snprintf(b, sizeof b, " C%llx(%zuc%zud%zup)", (unsigned long long)k.a[0], l->cmds.size(),
                              draws, progs);
            else
                std::snprintf(b, sizeof b, " C%llx(GONE)", (unsigned long long)k.a[0]);
        } else {
            std::snprintf(b, sizeof b, " %u", unsigned(k.op));
        }
        s += b;
        if (s.size() > 3000) {
            log("skinlists: %llx:%s", (unsigned long long)list.handle, s.c_str());
            s.clear();
        }
    }
    log("skinlists: %llx:%s", (unsigned long long)list.handle, s.c_str());
}

std::shared_ptr<CmdList> command_list(uint64_t handle) {
    std::lock_guard lk(g_handles_lock);
    auto it = g_handles.find(handle);
    if (it == g_handles.end()) {
        auto k = g_kept_lists.find(handle);
        if (k == g_kept_lists.end()) return nullptr;
        if (k->second.packed) {
            // Restore transactionally before publishing a reader. Never turn a
            // failed restore into a missing draw or return an empty command list.
            const uint64_t restore_started = command_now_ns();
            if (!k->second.packed->restore(*k->second.list)) {
                log("nvn: command list %llx cold restore failed (allocation/checksum); stopping to preserve rendering correctness", (unsigned long long)handle);
                std::abort();
            }
            g_command_restore_peak_ns = std::max(g_command_restore_peak_ns, command_now_ns() - restore_started);
            k->second.packed.reset(); ++g_command_restores;
            update_kept_bytes(k->second);
        }
        touch_kept(handle, k->second);
        k->second.last_call_ns = command_now_ns();
        static uint64_t kept_calls = 0;
        if (++kept_calls % 20000 == 1)
            log("nvn: %llu calls served from kept (dropped) lists, %zu kept (cap %zu)", (unsigned long long)kept_calls,
                g_kept_lists.size(), kept_list_cap());
        return k->second.list;
    }
    it->second.used = ++g_handle_clock;
    it->second.calls++;
    return it->second.list;
}

// A memory pool finalized: the lists recorded in its memory are gone with it (on the GPU they are invalid). GPU
// addresses are never reused (gpu_alloc), so without this nothing records over them again and every course load's
// lists stayed live for the session (+3,000-7,000 per course entry), until the safety net had to run again
// (DEBUG-2 #91). NX_CMD_POOL_DROP=0: they stay.
void command_memory_released(uint64_t gpu, uint64_t size) {
    static const bool off = [] {
        const char* e = std::getenv("NX_CMD_POOL_DROP");
        return e && e[0] == '0';
    }();
    if (off || !gpu || !size) return;
    std::lock_guard lk(g_handles_lock);
    const uint64_t end = size > UINT64_MAX - gpu ? UINT64_MAX : gpu + size;
    size_t n = 0, kept = 0;
    uint64_t kept_bytes = 0;
    for (auto r = g_regions.lower_bound(gpu); r != g_regions.end() && r->first - gpu < size;) {
        if (auto it = g_handles.find(r->second.second); it != g_handles.end()) {
            note_drop(it->first, it->second, ~0ull, gpu, end, 0, 0);
            g_handles.erase(it), n++;
        }
        r = g_regions.erase(r);
    }
    // Overlap-kept lists are still command-memory contents. Once that pool
    // ends they cannot be submitted again; the fallback cache must release its
    // ownership too. Other in-flight/shared owners keep their lists alive.
    for (auto it = g_kept_lists.begin(); it != g_kept_lists.end();) {
        const uint64_t address = it->second.storage;
        if (address >= gpu && address - gpu < size) {
            kept_bytes += kept_array_bytes(it->second);
            it = erase_kept_list(it);
            ++kept;
        } else ++it;
    }
    if (kept) {
        std::deque<std::pair<uint64_t, uint64_t>> live;
        for (auto& e : g_kept_order)
            if (auto it = g_kept_lists.find(e.first); it != g_kept_lists.end() && it->second.used == e.second)
                live.push_back(e);
        g_kept_order.swap(live);
    }
    static uint64_t released_kept = 0;
    released_kept += kept;
    if (n || kept)
        log("nvn: memory pool at gpu %llx (%llu KB) finalized: %zu active and %zu kept command lists dropped; "
            "%zu kept remain, %llu kept released total; dropped kept array references %llu KiB", (unsigned long long)gpu,
            (unsigned long long)(size >> 10), n, kept, g_kept_lists.size(), (unsigned long long)released_kept, (unsigned long long)(kept_bytes >> 10));
}

// For the "handle ... is unknown" lines: what dropped it (NX_CMD_DROPS=1), or why that is not known.
std::string explain_handle(uint64_t handle) {
    std::lock_guard lk(g_handles_lock);
    char b[400];
    if (handle >= g_next_handle.load()) return "never recorded";
    auto aged = g_aged_lists.find(handle);
    if (aged == g_aged_lists.end() &&
        (!drops_on() || g_dropped.empty() || g_dropped[handle % kDropRing].handle != handle))
        return drops_on() ? "dropped by overlap (not in the ring any more)" : "dropped (NX_CMD_DROPS=1 tells by what)";
    const Dropped& d = aged != g_aged_lists.end() ? aged->second : g_dropped[handle % kDropRing];
    if (d.by == ~0ull)
        std::snprintf(b, sizeof b, "its memory pool (gpu %llx-%llx) was finalized at %.1f s (recorded at %.1f s in cmd "
                      "%llx, %llu calls)", (unsigned long long)d.by_start, (unsigned long long)d.by_end, d.t_drop, d.t,
                      (unsigned long long)d.cb, (unsigned long long)d.calls);
    else if (!d.by)
        std::snprintf(b, sizeof b,
                      "aged out by the safety net at %.1f s (recorded at %.1f s in cmd %llx, %llu calls, memory %llx-%llx "
                      "pool %llx)",
                      d.t_drop, d.t, (unsigned long long)d.cb, (unsigned long long)d.calls, (unsigned long long)d.start,
                      (unsigned long long)d.end, (unsigned long long)d.pool);
    else
        std::snprintf(b, sizeof b,
                      "dropped at %.1f s by list %llx (cmd %llx, memory %llx-%llx pool %llx); it was recorded at %.1f s "
                      "in cmd %llx, %llu calls, memory %llx-%llx pool %llx",
                      d.t_drop, (unsigned long long)d.by, (unsigned long long)d.by_cb, (unsigned long long)d.by_start,
                      (unsigned long long)d.by_end, (unsigned long long)d.by_pool, d.t, (unsigned long long)d.cb,
                      (unsigned long long)d.calls, (unsigned long long)d.start, (unsigned long long)d.end,
                      (unsigned long long)d.pool);
    return b;
}

NX_HLE("nvnCommandBufferInitialize", CommandBufferInitialize);
NX_HLE("nvnCommandBufferFinalize", CommandBufferFinalize);
NX_HLE("nvnCommandBufferBeginRecording", CommandBufferBeginRecording);
NX_HLE("nvnCommandBufferEndRecording", CommandBufferEndRecording);
NX_HLE("nvnCommandBufferSetRenderTargets", SetRenderTargets);
NX_HLE("nvnCommandBufferClearColor", ClearColor);
NX_HLE("nvnCommandBufferClearDepthStencil", ClearDepthStencil);
NX_HLE("nvnCommandBufferSetViewport", SetViewport);
NX_HLE("nvnCommandBufferSetScissor", SetScissor);
NX_HLE("nvnCommandBufferCallCommands", CallCommands);
NX_HLE("nvnCommandBufferAddCommandMemory", AddCommandMemory);
NX_HLE("nvnCommandBufferAddControlMemory", AddControlMemory);
NX_HLE("nvnCommandBufferGetCommandMemoryUsed", (memory_query<true, 0>));
NX_HLE("nvnCommandBufferGetCommandMemorySize", (memory_query<true, 1>));
NX_HLE("nvnCommandBufferGetCommandMemoryFree", (memory_query<true, 2>));
NX_HLE("nvnCommandBufferGetControlMemoryUsed", (memory_query<false, 0>));
NX_HLE("nvnCommandBufferGetControlMemorySize", (memory_query<false, 1>));
NX_HLE("nvnCommandBufferGetControlMemoryFree", (memory_query<false, 2>));

}  // namespace nx::nvn
