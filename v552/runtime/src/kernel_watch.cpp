// Kernel diagnostics: the hang report (no frame for 5 s, or a dump_threads file in the data folder), the host
// profiler request (a profile file), the stall sampler (NX_THREAD_DUMP_AT, stalls over 100 ms) and guest backtraces.
// Split from kernel.cpp (700-line rule); the state it reads is kernel_state.h.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "kernel_state.h"
#include "platform.h"

namespace nx {

using namespace kstate;

static uint32_t load32(uint64_t a) { return __atomic_load_n(reinterpret_cast<uint32_t*>(a), __ATOMIC_SEQ_CST); }
// Guest call stack from the AArch64 frame records (x29 -> [prev x29, lr]).
void backtrace(CPU& c) {
    log("  at lr %s", describe(c.x[30]).c_str());
    uint64_t fp = c.x[29];
    for (int k = 0; k < 24 && fp && (fp & 7) == 0; k++) {
        const VmInfo v = vm_query(fp);
        if (v.state == kMemFree) break;
        uint64_t lr = ld<uint64_t>(fp + 8);
        if (!lr) break;
        log("  #%-2d %s  (fp %llx)", k, describe(lr).c_str(), (unsigned long long)fp);
        fp = ld<uint64_t>(fp);
    }
}


// ---- hang report: when frames stop for a while, log what every guest thread is doing --------------------------

// A thread blocked on a sead::Event uses the nn::os LightEvent layout: state byte at +1, critical-section
// word at +4, condition variable at +8. The event of a sead::FixedSizeJQ sits at queue+0x28, so a CV wait
// with key == mutex+4 maps back to the queue at key-0x50. [queue+0x70] accumulates the jobs run by
// WorkerMgr::run and Worker::proc_; [queue+0xc0] is getNumJobs() (jobs enqueued for this batch).
static void dump_queue_state(uint64_t key, uint64_t mutex) {
    if (key != mutex + 4 || (key & 0xfff) < 0x60) return;  // LightEvent wait; queue stays in the same page
    const uint64_t q = key - 0x50;
    const VmInfo v = vm_query(q);
    if (v.state == kMemFree || v.state == kMemInaccessible) return;
    const uint64_t vptr = ld<uint64_t>(q);
    if (vptr < 0x7100000000ull || vptr >= 0x7280000000ull) return;
    const uint32_t state = load32(q + 0x18);
    const uint32_t cap = load32(q + 0xb0);
    const uint32_t done = load32(q + 0x70);
    const uint32_t jobs = load32(q + 0xc0);
    if (state > 2 || cap == 0 || cap > 0x10000 || jobs > cap || done > 0x100000) return;
    log("  jobqueue %llx: state %u event %02x cs %x done %u / jobs %u, read %u, cap %u, gran %u, masks %x, vptr %llx",
        (unsigned long long)q, state, uint32_t(ld<uint8_t>(q + 0x49)), load32(q + 0x4c), done, jobs,
        load32(q + 0xc4), cap, load32(q + 0x58), load32(q + 0x64), (unsigned long long)vptr);
}

// PATCH-HANG-OWNER: the mutex a thread waits for names its owner (handle in the low 30 bits of the guest word);
// print that thread, and any thread the kernel already moved to the mutex queue or has a pending wake for. A waiter
// whose owner is running *and* already has a pending wake is a lost handoff, not a busy owner.
static void dump_mutex_owner(uint64_t addr, const std::vector<std::shared_ptr<KThread>>& all) {
    const uint32_t word = load32(addr);
    const uint32_t owner = word & ~kHandleWaitMask;
    log("  mutex %llx word %08x: owner handle %x, %llu queued waiter(s), flag %s",
        (unsigned long long)addr, word, owner,
        (unsigned long long)std::count_if(g_mutex_waiters.begin(), g_mutex_waiters.end(),
                                         [&](KThread* t) { return t->wait_mutex == addr; }),
        (word & kHandleWaitMask) ? "more waiters" : "none");
    for (auto& t : all) {
        if (!t->started || t->exited) continue;
        if (t->handle == owner)
            log("    owner is thread %llx%s: %s", (unsigned long long)t->id, t->wake ? " (has a pending wake)" : "",
                t->cancel ? "cancelled" : "live");
        if (t->wait_mutex == addr && std::find(g_mutex_waiters.begin(), g_mutex_waiters.end(), t.get()) != g_mutex_waiters.end())
            log("    queued: thread %llx%s", (unsigned long long)t->id, t->wake ? " (has a pending wake)" : "");
    }
}

static void report_threads() {
    std::vector<std::shared_ptr<KThread>> all;
    {
        std::lock_guard al(g_all_lock);
        for (auto& w : g_all)
            if (auto t = w.lock()) all.push_back(t);
    }
    // The wait lists are read under the kernel lock when it can be had; a thread stuck holding it is itself news.
    std::unique_lock lk(g_k, std::defer_lock);
    for (int k = 0; k < 100 && !lk.try_lock(); k++) plat::sleep_ns(10'000'000);
    if (!lk.owns_lock()) log("hang: kernel lock held by someone, reading without it");
    auto in = [](const std::vector<KThread*>& v, KThread* t) { return std::find(v.begin(), v.end(), t) != v.end(); };
    std::vector<uint64_t> cv_keys;
    for (auto& t : all) {
        if (!t->started || t->exited) continue;
        const char* state = "running (guest code or a host call)";
        uint64_t on = 0;
        if (lk.owns_lock() && in(g_mutex_waiters, t.get())) {
            state = "waits for mutex";
            on = t->wait_mutex;
            if (std::find(cv_keys.begin(), cv_keys.end(), on) == cv_keys.end()) cv_keys.push_back(on);
        } else if (lk.owns_lock() && in(g_cv_waiters, t.get())) {
            state = "waits on condvar";
            on = t->wait_key;
            if (std::find(cv_keys.begin(), cv_keys.end(), on) == cv_keys.end()) cv_keys.push_back(on);
            const uint64_t m = t->wait_mutex;
            if (m && std::find(cv_keys.begin(), cv_keys.end(), m) == cv_keys.end()) cv_keys.push_back(m);
        } else if (lk.owns_lock() && in(g_addr_waiters, t.get())) {
            state = "waits on address";
            on = t->wait_addr;
        }
        log("hang: thread %llx (handle %x, entry %s): %s %llx", (unsigned long long)t->id, t->handle,
            describe(t->entry).c_str(), state, (unsigned long long)on);
        if (on && std::strcmp(state, "waits for mutex") == 0)
            log("  mutex word %08x (owner handle %x)", load32(on), load32(on) & ~kHandleWaitMask), dump_mutex_owner(on, all);
        if (on && std::strcmp(state, "waits on condvar") == 0) {
            log("  cv word %08x, mutex %llx word %08x", load32(on), (unsigned long long)t->wait_mutex,
                load32(t->wait_mutex));
            dump_queue_state(on, t->wait_mutex);
        }
        backtrace(t->ctx);
    }
    for (size_t i = 0; i < cv_keys.size() && i < 32; i++) dump_cv_history(cv_keys[i]);
    if (lk.owns_lock()) dump_waiters();
    dump_cv_tail();
}

static void watchdog(void*) {
    plat::set_thread_name("watchdog");
    uint64_t last = 0, since = plat::monotonic_ns();
    bool reported = false;
    for (;;) {
        plat::sleep_ns(1'000'000'000);
        // On request: a file named dump_threads in the data folder (e.g. adb shell touch .../dump_threads). Frames
        // can keep coming while the game's logic is stuck (the render thread is separate).
        std::string req = plat::data_root() + "/dump_threads";
        if (FILE* f = plat::fopen_utf8(req, "rb")) {
            std::fclose(f);
            std::remove(req.c_str());
            log("hang: thread dump requested");
            report_threads();
        }
        // A file named profile (optionally holding a number of seconds): sample every guest thread's host pc into
        // profile.txt next to it.
        req = plat::data_root() + "/profile";
        if (FILE* f = plat::fopen_utf8(req, "rb")) {
            int seconds = 10;
            if (std::fscanf(f, "%d", &seconds) != 1 || seconds <= 0) seconds = 10;
            std::fclose(f);
            std::remove(req.c_str());
            std::vector<int64_t> tids;
            std::vector<const uint64_t*> lrs;
            std::vector<std::shared_ptr<KThread>> keep;  // alive while sampled
            {
                std::lock_guard al(g_all_lock);
                for (auto& w : g_all)
                    if (auto t = w.lock(); t && t->host_tid && !t->exited) {
                        tids.push_back(t->host_tid);
                        lrs.push_back(&t->ctx.x[30]);
                        keep.push_back(t);
                        log("profile: thread %llx is host tid %lld (entry %s)", (unsigned long long)t->id,
                            (long long)t->host_tid, describe(t->entry).c_str());
                    }
            }
            log("profile: sampling %zu threads for %d s", tids.size(), seconds);
            bool ok = plat::profile(tids.data(), lrs.data(), tids.size(), seconds, plat::data_root() + "/profile.txt");
            log("profile: %s", ok ? "written to profile.txt" : "not available on this platform");
        }
        uint64_t f = g_frame, now = plat::monotonic_ns();
        if (f != last || plat::window_minimized()) {
            last = f;
            since = now;
            reported = false;
            continue;
        }
        if (f && !reported && now - since > 5'000'000'000ull) {
            reported = true;
            log("hang: no frame for 5 s after frame %llu; threads (two samples, 1 s apart):", (unsigned long long)f);
            report_threads();
            plat::sleep_ns(1'000'000'000);
            log("hang: second sample");
            report_threads();
        }
        // NX_HANG_EXIT_MS: a frame that never arrives cannot recover; end the process so a runner can retry.
        static const uint64_t hang_exit_ms = [] {
            const char* e = std::getenv("NX_HANG_EXIT_MS");
            return e ? std::strtoull(e, nullptr, 10) : 0ull;
        }();
        if (f && hang_exit_ms && now - since > hang_exit_ms * 1'000'000ull) {
            log("hang: no frame for %llu ms after frame %llu; exiting for a retry (NX_HANG_EXIT_MS)",
                (unsigned long long)((now - since) / 1'000'000), (unsigned long long)f);
            std::_Exit(3);
        }
    }
}


// Stalls: while no frame comes for more than 60 ms, sample where every guest thread is (its lr, every 5 ms); a
// stall over 100 ms is logged with each thread's most frequent place, to tell what the frame waited for.
// NX_THREAD_DUMP_AT=<seconds>: once, every guest thread's call chain (frame-pointer walk), to see what a stuck game
// waits for.
static void dump_threads() {
    std::lock_guard al(g_all_lock);
    for (auto& w : g_all) {
        auto t = w.lock();
        if (!t || !t->started || t->exited) continue;
        std::string chain = describe(t->ctx.x[30]);
        uint64_t fp = t->ctx.x[29];
        for (int k = 0; k < 12 && fp && (fp & 7) == 0 && fp >= kModuleBase; k++) {
            uint64_t lr = ld<uint64_t>(fp + 8);
            if (!lr) break;
            chain += " < " + describe(lr);
            uint64_t next = ld<uint64_t>(fp);
            if (next <= fp) break;
            fp = next;
        }
        log("threads: %llx %s", (unsigned long long)t->id, chain.c_str());
    }
}

static void stall_sampler(void*) {
    plat::set_thread_name("stall sampler");
    static const char* dump_env = std::getenv("NX_THREAD_DUMP_AT");
    uint64_t dump_at = dump_env ? plat::monotonic_ns() + uint64_t(std::atof(dump_env) * 1e9) : 0;
    uint64_t last_frame = 0, since = plat::monotonic_ns();
    // PATCH-CPU-ACCOUNTING: per-second process CPU time and thread count, so a frame that takes seconds is told apart
    // from one the machine is too busy (or too wedged) to run. NX_CPU_LOG=1.
    static const bool cpu_log = std::getenv("NX_CPU_LOG") != nullptr;
    uint64_t cpu_wall = plat::monotonic_ns(), cpu_mark = 0;
    plat::process_cpu_100ns(cpu_mark);
    uint64_t cpu_seen = cpu_mark;
    // PATCH-NATIVE-CENSUS: NX_NATIVE_LOG=<ms> asks for a host-thread census that often, whatever the guest is doing
    // (the stall path below only fires once a frame is already late). 0 = never.
    static const char* native_env = std::getenv("NX_NATIVE_LOG");
    static const int native_every = native_env ? std::atoi(native_env) : 0;
    uint64_t native_at = plat::monotonic_ns() + uint64_t(native_every) * 1'000'000ull;
    std::map<std::pair<uint64_t, uint64_t>, uint32_t> hits;  // (thread id, guest lr) -> samples
    for (;;) {
        plat::sleep_ns(5'000'000);
        {
            const uint64_t now_ns = plat::monotonic_ns();
            if (native_every > 0 && now_ns >= native_at) {
                plat::native_threads_report(200);
                native_at = now_ns + uint64_t(native_every) * 1'000'000ull;
            }
        }
        if (cpu_log) {
            uint64_t now_cpu = 0, now_wall = plat::monotonic_ns();
            if (!plat::process_cpu_100ns(now_cpu)) now_cpu = cpu_seen;
            cpu_seen = now_cpu;
            if (now_wall - cpu_wall >= 1'000'000'000ull) {
                uint64_t threads = 0;
                {
                    std::lock_guard al(g_all_lock);
                    for (auto& w : g_all)
                        if (auto t = w.lock(); t && t->started && !t->exited) threads++;
                }
                const double used = double(now_cpu - cpu_mark) / 1e7, wall = double(now_wall - cpu_wall) / 1e9;
                log("cpu: %.2f s used over %.2f s (%.0f%% of one core), %llu guest threads, frame %llu", used, wall,
                    wall > 0 ? 100.0 * used / wall : 0.0, (unsigned long long)threads,
                    (unsigned long long)g_frame.load());
                cpu_wall = now_wall, cpu_mark = now_cpu;
            }
        }
        uint64_t f = g_frame, now = plat::monotonic_ns();
        if (dump_at && now >= dump_at) dump_threads(), dump_at = 0;
        if (f != last_frame || plat::window_minimized()) {
            uint64_t ms = (now - since) / 1'000'000;
            // PATCH-NATIVE-CENSUS: with NX_NATIVE_LOG=1 a stall also asks the OS which HOST threads used CPU: the
            // guest sampler cannot see the runtime's own threads, and a spin in one of them looks exactly like this.
            // PATCH-NATIVE-CENSUS: the periodic census (NX_NATIVE_LOG=<ms>) already covers a stall; this is only for a
            // run that asks for no period at all but has wedged, so the log still says which host thread is burning.
            static const bool native_on = native_every == 0 && std::getenv("NX_NATIVE_LOG") != nullptr;
            if (native_on && last_frame && ms > 3000) plat::native_threads_report(250);
            if (last_frame && ms > 100 && !hits.empty()) {
                log("stall: %llu ms without a frame after frame %llu; where the threads were:", (unsigned long long)ms,
                    (unsigned long long)last_frame);
                std::map<uint64_t, std::pair<uint64_t, uint32_t>> top;  // thread -> (lr, samples)
                std::map<uint64_t, uint32_t> total;
                for (auto& [k, n] : hits) {
                    total[k.first] += n;
                    if (n > top[k.first].second) top[k.first] = {k.second, n};
                }
                for (auto& [id, t] : top)
                    log("  thread %llx: %s (%u of %u samples)", (unsigned long long)id, describe(t.first).c_str(),
                        t.second, total[id]);
            }
            hits.clear();
            last_frame = f;
            since = now;
            continue;
        }
        if (!f || now - since < 60'000'000) continue;
        std::lock_guard al(g_all_lock);
        // PATCH-NATIVE-CENSUS: remember what each sampled thread is (its entry point), so a census line saying
        // "g52 used a core" is followed by "g52 is Describe(entry)" and the host pc it sat at.
        if (native_every > 0) {
            for (auto& w : g_all)
                if (auto t = w.lock(); t && t->started && !t->exited && t->host_tid)
                    plat::native_thread_note(int32_t(t->host_tid), describe(t->entry).c_str());
        }
        for (auto& w : g_all)
            if (auto t = w.lock(); t && t->started && !t->exited) hits[{t->id, t->ctx.x[30]}]++;
    }
}

static bool stall_sampler_requested() {
    // Sampling all guest threads every 5 ms is a diagnostic, especially costly during a real stall.
    // Normal play keeps the 1 Hz hang watchdog, without sampling locks or per-thread stall reports.
    if (const char* e=std::getenv("NX_STALL_SAMPLER")) return std::atoi(e)!=0;
    return std::getenv("NX_THREAD_DUMP_AT") || std::getenv("NX_CPU_LOG") || std::getenv("NX_NATIVE_LOG");
}
void kernel_init() {
    plat::start_thread(watchdog, nullptr, 1ull << 20);
    if (stall_sampler_requested()) plat::start_thread(stall_sampler, nullptr, 1ull << 20);
}

}  // namespace nx
