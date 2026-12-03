// NX_ATLAS_PROBE: which GUEST textures are ever rendered into, and which are only ever sampled.
//
// The question this answers (the character body's skin): a material samples a 512x256 RGBA8 10-level atlas that is
// EMPTY, while a same-shaped sibling is filled by 26 draws that upsample mip chains into it (RenderDoc c18_capture,
// resource 2331 vs 2889). RenderDoc reports those as two ids but cannot say whether the guest named ONE texture twice
// or two different textures, because it never sees the guest handle. That distinction decides the fix:
//
//   * two guest handles -- the game renders into A and binds B, so the port resolves a binding to the wrong object
//     (a descriptor/snapshot question: nvn_image.cpp's synthetic_target / snapshot sharing);
//   * one guest handle -- the port made one texture produce two images (StorageKey in image_of), and the draws that
//     fill it are recorded against another incarnation.
//
// So this records, per guest handle, whether it was ever a colour target and whether it was ever sampled, and reports
// the handles that are sampled but never rendered. That list IS the missing-surface set.
//
//   NX_ATLAS_PROBE=1              enable
//   NX_ATLAS_PROBE_FROM=<frame>   ignore earlier frames (the log is line-flushed; a boot-spent budget sees nothing)
//   NX_ATLAS_PROBE_TO=<frame>     stop after this frame
//   NX_ATLAS_PROBE_MINLEVELS=<n>  only report sampled-only handles with at least n levels (default 2: a mip chain
//                                 means the game meant to draw into it and downsample it)
//   NX_ATLAS_PROBE_EVERY=<n>      write the report every n-th presented frame (default 60; counting stays exact)
//
// Read-only: it never creates an image, never changes a layout, and records no Vulkan work.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <map>
#include <string>
#include <vector>

#include "nvn_draw_state.h"
#include "nvn_vk.h"

namespace nx::nvn {

namespace {

struct HandleInfo {
    uint32_t width = 0, height = 0, levels = 0, nvn_format = 0;
    uint32_t vk_format = 0;
    uint64_t image = 0;      // the VkImage this handle resolved to: a change means one handle, two images
    uint64_t memory = 0;     // the texture's guest pool storage: two handles with the same memory name ONE surface
    uint64_t pool = 0;       // its memory pool object
    uint64_t offset = 0;     // and the offset in that pool
    bool is_snapshot = false;  // a host-key snapshot (kSnapshot) rather than a live guest texture
    bool texels = false;       // nvnTextureWriteTexels gave it texels: those never reach guest memory
    uint64_t rendered = 0;   // times it was bound as a colour target
    uint64_t sampled = 0;    // times it was bound to a shader
    uint64_t first_frame = 0, last_frame = 0;
    std::string fs;          // one fragment shader that sampled it (the material to look up)
};

std::map<uint64_t, HandleInfo> g_handles;
uint64_t g_last_frame = ~0ull;
uint64_t g_reports = 0;

const char* env_str(const char* k) {
    const char* e = std::getenv(k);
    return e && *e ? e : nullptr;
}
uint64_t env_num(const char* k, uint64_t dflt) {
    const char* e = env_str(k);
    return e ? std::strtoull(e, nullptr, 10) : dflt;
}

}  // namespace

// Named for the header: the per-draw hook asks this before touching anything, so the probe costs one branch when off.
bool atlas_probe_on() {
    static const bool on = env_str("NX_ATLAS_PROBE") != nullptr;
    return on;
}

// NX_ATLAS_PROBE_CREATE=1 (nvn_objects.cpp): trace texture creation for one shape.
bool atlas_probe_create_on() {
    static const bool on = env_str("NX_ATLAS_PROBE_CREATE") != nullptr;
    return on;
}

uint64_t atlas_probe_create_want(const char* key, uint64_t dflt) {
    return env_num(key, dflt);
}

// NX_ATLAS_RT_TRACE=<hex>: does the game ever bind that texture as a colour target, and what did the port resolve it
// to? A target the game binds but the port resolves to something else (or to nothing) is a pass this port is not
// running, which is the shape the empty agl atlas suggests.
bool atlas_rt_trace_on(uint64_t handle) {
    static const bool on = env_str("NX_ATLAS_RT_TRACE") != nullptr;
    static const uint64_t want = [] {
        const char* e = env_str("NX_ATLAS_RT_TRACE");
        return e ? std::strtoull(e, nullptr, 16) : 0ull;
    }();
    return on && want && handle == want;
}

// NX_ATLAS_RT_SHAPE_W/H/FMT: trace every SetRenderTargets that names a texture of that shape, whatever its handle.
// Handles are guest addresses that move between runs; the shape is what the body's atlas is identified by.
bool atlas_rt_shape_on() {
    static const bool on = env_str("NX_ATLAS_RT_SHAPE_W") != nullptr;
    return on;
}

// Per handle, how often it was bound as a colour target and at which levels. A summary at the frame advance, not a
// line per binding: a mip chain binds the same texture 10 times a frame, which spent the line budget on one handle
// and hid whether the texture under investigation was ever a target at all.
struct RtCount {
    uint64_t binds = 0, first_frame = 0, last_frame = 0, levels = 0;
    uint32_t slot = 0, count = 0;
    uint64_t resolved = 0;
};
std::map<uint64_t, RtCount> g_rt;

// NX_ATLAS_XFER_TRACE=<hex>: a texture-to-texture copy or an image binding that names that handle. The render-target
// trace (atlas_rt_trace_*) rules out a render pass; this rules out the other two ways content reaches an image.
// Silence across a PlayerMake run means the surface is skipped upstream or filled through mapped memory, which the
// probe's guest-byte readout already showed to be zero.
// Totals, so a trace that names no handle is still evidence: it proves the routes exist and were counted.
std::atomic<uint64_t> g_xfer_copies{0}, g_xfer_binds{0};

void atlas_xfer_count(bool copy) {
    if (copy) g_xfer_copies.fetch_add(1, std::memory_order_relaxed);
    else g_xfer_binds.fetch_add(1, std::memory_order_relaxed);
}

uint64_t atlas_xfer_total_copies() { return g_xfer_copies.load(std::memory_order_relaxed); }
uint64_t atlas_xfer_total_binds() { return g_xfer_binds.load(std::memory_order_relaxed); }

bool atlas_xfer_trace_on(uint64_t handle) {
    static const uint64_t want = [] {
        const char* e = env_str("NX_ATLAS_XFER_TRACE");
        return e ? std::strtoull(e, nullptr, 16) : 0ull;
    }();
    return want && handle == want;
}

// NX_AGL_GATE_TRACE=1: the agl texture-update gate, observed where the game evaluates it.
//
// main_00ED8DA4 (gen/main/code_321.cpp) decides whether a texture gets its NVNtexture rebuilt:
//
//   ldrb w8, [x19, #0x1c4]
//   tbnz w8, #1, wrap        ; attribute bit 1 -> the other branch
//   tbz  w8, #6, skip        ; attribute bit 6 CLEAR -> updateNVNtexture is never called
//   bl   main_00ED6194       ; updateNVNtexture
//
// A texture sampled but never rendered and never copied is consistent with bit 6 being clear for it here, or with
// the gate not being reached at all. This logs the byte and the outcome per call so either can be read off directly.
// Counts by outcome. A per-call line spent its budget at boot and never saw PlayerMake (the trap in docs/nvn/DEBUG.md):
// aggregates cannot be spent that way, and they answer "how often is the update skipped" for a whole run.
std::atomic<uint64_t> g_gate_update{0}, g_gate_skip{0}, g_gate_wrap{0};
std::atomic<uint64_t> g_gate_flags_skip{0};  // the 0x1c4 byte on the skipped path, for the most recent skip

void atlas_gate_note(const char* what, uint64_t object, uint32_t flags) {
    (void)what;
    (void)object;
    if ((flags >> 1) & 1u)
        g_gate_wrap.fetch_add(1, std::memory_order_relaxed);
    else if ((flags >> 6) & 1u)
        g_gate_update.fetch_add(1, std::memory_order_relaxed);
    else {
        g_gate_skip.fetch_add(1, std::memory_order_relaxed);
        g_gate_flags_skip.store(flags, std::memory_order_relaxed);
    }
}

// NX_ATLAS_OBJ_TRACE=1: follow ONE agl TextureData object by identity, from the moment its NVNtexture is created.
//
// The route traces (atlas_rt_*, atlas_xfer_*) all came back empty, so the question moved from "which GPU command fills
// this" to "what does agl itself do with this object". From the recompiled updateNVNtexture (gen/main/code_320.cpp
// main_00ED6194) the NVNtexture it initializes lives at [object + 0xb0], so object = handle - 0xb0. That relation is
// checked rather than assumed: arming on a handle records the expected object, and the update entry confirms it.
//
// The trackers auto-arm: the first 512x256 f25 texture created is taken as the subject, because the handle moves
// between runs and hard-coding it made every previous trace a same-run lottery.
std::atomic<uint64_t> g_obj_armed_handle{0}, g_obj_armed_object{0};
std::atomic<uint64_t> g_obj_updates{0}, g_obj_confirmed{0};

// ---- G2 test: is the atlas SET partially populated? ----
//
// Two readings were left. G1: agl never asks for the fill, so a whole set is empty. G2: the request happens but
// resolves to nothing for some members, so the set is MIXED -- siblings allocated from the same pool carry data
// while one carries none. Telling them apart needs the whole created set, not the single sampled handle, so every
// atlas-shaped texture (levels >= 2) is recorded with its pool and offset and reported in offset order with its fill.
//
// Reading the fill needs the pool to still exist, so a member whose pool object is gone is reported as unknown
// rather than dereferenced: a freed pool would be a crash, not a measurement.
struct CreatedAtlas {
    uint64_t handle = 0, pool = 0, memory = 0, offset = 0, size = 0;
    uint32_t width = 0, height = 0, levels = 0, format = 0;
    uint64_t frame = 0;
};
std::map<uint64_t, CreatedAtlas> g_atlases;

bool atlas_set_on() {
    static const bool on = env_str("NX_ATLAS_SET") != nullptr;
    return on;
}

void atlas_created(uint64_t handle, uint64_t pool, uint64_t memory, uint64_t offset, uint64_t size, uint32_t width,
                   uint32_t height, uint32_t levels, uint32_t format) {
    if (!atlas_set_on() || levels < 2 || !memory || !size) return;
    CreatedAtlas a;
    a.handle = handle, a.pool = pool, a.memory = memory, a.offset = offset, a.size = size;
    a.width = width, a.height = height, a.levels = levels, a.format = format, a.frame = nx::g_frame.load();
    g_atlases[handle] = a;
}

// Report each pool that holds atlas-shaped textures, its members in offset order, and whether the pool is MIXED (some
// members with data, some all zero) -- the G2 signature -- or uniformly empty / uniformly populated.
void atlas_set_report(uint64_t frame) {
    struct Row {
        uint64_t handle = 0, offset = 0, size = 0, nz = 0, scanned = 0, nvn_format = 0;
        uint32_t w = 0, h = 0, levels = 0;
        bool known = false;
    };
    std::map<uint64_t, std::vector<Row>> pools;
    for (auto& [h, a] : g_atlases) {
        Row r;
        r.handle = h, r.offset = a.offset, r.size = a.size, r.nvn_format = a.format;
        r.w = a.width, r.h = a.height, r.levels = a.levels;
        Texture* t = get<Texture>(h);
        if (t && t->memory == a.memory && get<MemoryPool>(t->pool)) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(t->memory);
            if (p) {
                const uint64_t step = a.size <= (1ull << 20) ? 1 : std::max<uint64_t>(1, a.size >> 20);
                for (uint64_t o = 0; o < a.size; o += step) {
                    if (p[o]) r.nz++;
                    r.scanned++;
                }
                r.known = true;
            }
        }
        pools[a.pool].push_back(r);
    }
    uint64_t mixed = 0, empty = 0, full = 0, unknown_members = 0;
    for (auto& [pool, rows] : pools) {
        bool any_empty = false, any_full = false;
        for (const Row& r : rows) {
            if (!r.known) unknown_members++;
            else if (r.nz) any_full = true;
            else any_empty = true;
        }
        if (any_empty && any_full) mixed++;
        else if (any_empty) empty++;
        else full++;
    }
    // Every all-zero member of a real size, listed independently of its pool: this is the list that answers whether a
    // substantive surface is ever created with no data at all.
    {
        uint32_t k = 0;
        for (auto& [h, a] : g_atlases) {
            Texture* t = get<Texture>(h);
            if (!t || t->memory != a.memory || !get<MemoryPool>(t->pool)) continue;
            const auto* p = reinterpret_cast<const uint8_t*>(t->memory);
            if (!p || a.width < 128 || a.height < 128) continue;
            const uint64_t step = a.size <= (1ull << 20) ? 1 : std::max<uint64_t>(1, a.size >> 20);
            uint64_t nz = 0, scanned = 0;
            for (uint64_t o = 0; o < a.size; o += step) {
                if (p[o]) nz++;
                scanned++;
            }
            if (nz || k++ >= 12) continue;
            log("atlas set f=%llu: EMPTY REAL SURFACE %llx f%x %ux%u L%u %llu B (0/%llu nonzero), pool %llx +%llx",
                (unsigned long long)frame, (unsigned long long)h, a.format, a.width, a.height, a.levels,
                (unsigned long long)a.size, (unsigned long long)scanned, (unsigned long long)a.pool,
                (unsigned long long)a.offset);
        }
    }
    log("atlas set f=%llu: %zu atlas-shaped textures in %zu pools -- %llu pools MIXED, %llu all-empty, %llu all-full, "
        "%llu unreadable members", (unsigned long long)frame, g_atlases.size(), pools.size(),
        (unsigned long long)mixed, (unsigned long long)empty, (unsigned long long)full,
        (unsigned long long)unknown_members);
    uint32_t shown_pools = 0;
    for (auto& [pool, rows] : pools) {
        bool any_empty = false, any_full = false;
        for (const Row& r : rows) {
            if (!r.known) continue;
            if (r.nz) any_full = true; else any_empty = true;
        }
        // Print a MIXED pool only when its empty member is big enough to be a real surface: every MIXED pool found so
        // far was mixed solely because of an 8x8 or 64x64 placeholder, which says nothing about asset loading.
        bool real_empty = false;
        for (const Row& r : rows)
            if (r.known && !r.nz && (r.w >= 128 || r.h >= 128)) real_empty = true;
        if (!real_empty || shown_pools++ >= 8) continue;
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.offset < b.offset; });
        log("atlas set f=%llu: pool %llx is MIXED, %zu members:", (unsigned long long)frame, (unsigned long long)pool,
            rows.size());
        uint32_t k = 0;
        for (const Row& r : rows) {
            if (k++ >= 14) break;
            log("atlas set f=%llu:   +%-8llx %-16llx f%-3llx %ux%u L%u %8llu B  %s (%llu/%llu nonzero)",
                (unsigned long long)frame, (unsigned long long)r.offset, (unsigned long long)r.handle,
                (unsigned long long)r.nvn_format, r.w, r.h, r.levels, (unsigned long long)r.size,
                !r.known ? "UNKNOWN" : (r.nz ? "HAS DATA" : "ALL ZERO"), (unsigned long long)r.nz,
                (unsigned long long)r.scanned);
        }
        if (rows.size() > 14) log("atlas set f=%llu:   ... %zu more", (unsigned long long)frame, rows.size() - 14);
    }
}

// ---- NX_ATLAS_FILL: the one-shot fill path, measured directly ----
//
// Everything measured so far observed the GPU side, and every route into an image came back clean. The remaining CPU
// side possibility is that agl copies the texture's content in through
// agl::TextureDataInitializerRAW::copyTileImage(TextureData*, ConstGPUMemVoidAddr, u32) (gen/main/code_320.cpp,
// main_00ED78B0), whose source is a guest GPU address. If that address is null or points at zeros, the surface is
// created once, declared, and never receives content -- which is exactly the shape the measurements show.
//
// This classifies every call: total, null source, zero source, nonzero source; separately for the armed atlas. It also
// polls the atlas's own memory for the first nonzero byte, which detects ANY writer, including one nobody hooked.
std::atomic<uint64_t> g_fill_total{0}, g_fill_null{0}, g_fill_zero{0}, g_fill_nonzero{0};
std::atomic<uint64_t> g_fill_atlas_calls{0}, g_fill_atlas_null{0}, g_fill_atlas_zero{0}, g_fill_atlas_nonzero{0};
std::atomic<uint64_t> g_fill_object{0};       // the armed atlas's TextureData object
std::atomic<bool> g_fill_first_logged{false};
std::atomic<uint64_t> g_fill_nz_frame{~0ull}; // the first frame the atlas's storage reads nonzero

bool atlas_fill_on() {
    static const bool on = env_str("NX_ATLAS_FILL") != nullptr;
    return on;
}

// Arms the fill probe on the atlas object (nvn_objects.cpp arms from the creation trace: object = handle - 0xb0).
void atlas_fill_arm(uint64_t object) {
    uint64_t expected = 0;
    if (g_fill_object.compare_exchange_strong(expected, object))
        log("atlas fill: armed on object %llx", (unsigned long long)object);
}

// Called at the entry of copyTileImage. `src_struct` is the ConstGPUMemVoidAddr by value: its pointer is at +0 and its
// size at +8 (logged raw, so a different layout shows up instead of being silently misread).
void atlas_fill_note(uint64_t object, uint64_t src_struct, uint64_t size_arg, uint64_t lr) {
    if (!atlas_fill_on()) return;
    g_fill_total.fetch_add(1, std::memory_order_relaxed);

    // guest_bytes returns null for an unmapped address: never dereference without it.
    uint64_t ptr = 0, size = 0;
    if (src_struct) {
        // guest_bytes returns null for an unmapped address, so it is the guard for the struct itself too.
        if (const uint8_t* sp = replay::guest_bytes(src_struct)) {
            ptr = uint64_t(nx::ld<uint64_t>(src_struct));
            (void)sp;
            size = uint64_t(nx::ld<uint32_t>(src_struct + 8));
        }
    }
    // Does the source actually hold data? A bounded scan, and only through guest_bytes.
    int kind = 0;  // 0 null, 1 zero, 2 nonzero
    if (!ptr) {
        kind = 0;
        g_fill_null.fetch_add(1, std::memory_order_relaxed);
    } else {
        bool any = false;
        if (const uint8_t* p = replay::guest_bytes(ptr)) {
            const uint64_t n = size < 4096 ? size : 4096;
            for (uint64_t k = 0; k < n && !any; k++)
                if (p[k]) any = true;
        }
        kind = any ? 2 : 1;
        if (any) g_fill_nonzero.fetch_add(1, std::memory_order_relaxed);
        else g_fill_zero.fetch_add(1, std::memory_order_relaxed);
    }

    const uint64_t armed = g_fill_object.load(std::memory_order_relaxed);
    const bool is_atlas = armed && object == armed;
    if (is_atlas) {
        g_fill_atlas_calls.fetch_add(1, std::memory_order_relaxed);
        if (kind == 0) g_fill_atlas_null.fetch_add(1, std::memory_order_relaxed);
        else if (kind == 1) g_fill_atlas_zero.fetch_add(1, std::memory_order_relaxed);
        else g_fill_atlas_nonzero.fetch_add(1, std::memory_order_relaxed);
    }
    // Diagnose what `ptr` actually was. totk-recomp makes the GPU address identical to the host address
    // (pool->storage + offset); this port invents one (gpu_alloc from 0x100000000) and translates it back through
    // pool_at_gpu. So a legitimate GPU address our pool map cannot resolve looks exactly like "the game passed null".
    // This separates the two. Budgeted, because there are only ever a handful of calls a run.
    {
        static std::atomic<uint64_t> diag_budget{24};
        if (diag_budget.load(std::memory_order_relaxed)) {
            diag_budget.fetch_sub(1, std::memory_order_relaxed);
            uint64_t off = 0;
            MemoryPool* mp = ptr ? pool_at_gpu(ptr, &off) : nullptr;
            uint64_t host = mp ? pool_host(*mp, off) : 0;
            uint64_t near_start = 0, near_size = 0, near_gap = 0;
            const bool have_near = ptr ? pool_nearest(ptr, &near_start, &near_size) : false;
            if (have_near && ptr >= near_start) near_gap = ptr - near_start;
            const char* what;
            if (!ptr) what = "LITERAL NULL (the game passed 0)";
            else if (host) what = "GPU address, resolves to a pool";
            else if (ptr >= 0x500000000ull && ptr < 0x8000000000ull) what = "A GUEST HOST ADDRESS (address-model mismatch)";
            else if (have_near && near_gap < near_size + 0x10000) what = "NEAR A POOL BUT OUTSIDE IT (range mismatch)";
            else what = "unresolvable, no pool below it";
            log("atlas fill diag: struct %llx -> ptr %llx size %llu | %s | nearest pool %llx+%llx gap %llx%s",
                (unsigned long long)src_struct, (unsigned long long)ptr, (unsigned long long)size, what,
                (unsigned long long)near_start, (unsigned long long)near_size, (unsigned long long)near_gap,
                have_near ? "" : " [none below]");
        }
    }
    // One line for the first atlas call only: per-call logging is what held earlier runs below PlayerMake.
    if (is_atlas && !g_fill_first_logged.exchange(true, std::memory_order_relaxed))
        log("atlas fill: FIRST call for the atlas: object %llx src ptr %llx size %llu -> %s, size_arg %llu, from %s",
            (unsigned long long)object, (unsigned long long)ptr, (unsigned long long)size,
            kind == 0 ? "NULL SOURCE" : kind == 1 ? "source is all zero" : "source HAS DATA",
            (unsigned long long)size_arg, describe(lr).c_str());
}

// Does the atlas's own storage hold anything yet? Detects any writer, hooked or not.
void atlas_fill_poll(uint64_t frame) {
    if (!atlas_fill_on()) return;
    if (g_fill_nz_frame.load(std::memory_order_relaxed) != ~0ull) return;  // already found data
    const uint64_t handle = g_obj_armed_handle.load(std::memory_order_relaxed);
    if (!handle) return;
    Texture* t = get<Texture>(handle);
    if (!t || !t->memory || !t->storage_size) return;
    const auto* p = reinterpret_cast<const uint8_t*>(t->memory);
    const uint64_t step = t->storage_size <= (1u << 20) ? 1 : std::max<uint64_t>(1, t->storage_size >> 20);
    for (uint64_t o = 0; o < t->storage_size; o += step)
        if (p[o]) {
            if (g_fill_nz_frame.exchange(frame, std::memory_order_relaxed) == ~0ull)
                log("atlas fill: the atlas storage became NONZERO at frame %llu (offset %llu)",
                    (unsigned long long)frame, (unsigned long long)o);
            return;
        }
}

void atlas_fill_report(uint64_t frame) {
    if (!atlas_fill_on()) return;
    static uint64_t last = ~0ull;
    if (last != ~0ull && frame - last < 300) return;
    last = frame;
    const uint64_t nz = g_fill_nz_frame.load(std::memory_order_relaxed);
    log("atlas fill f=%llu: copyTileImage %llu calls (null %llu, zero %llu, nonzero %llu); atlas calls %llu "
        "(null %llu, zero %llu, nonzero %llu); atlas memory %s",
        (unsigned long long)frame, (unsigned long long)g_fill_total.load(), (unsigned long long)g_fill_null.load(),
        (unsigned long long)g_fill_zero.load(), (unsigned long long)g_fill_nonzero.load(),
        (unsigned long long)g_fill_atlas_calls.load(), (unsigned long long)g_fill_atlas_null.load(),
        (unsigned long long)g_fill_atlas_zero.load(), (unsigned long long)g_fill_atlas_nonzero.load(),
        nz == ~0ull ? "ZERO all run so far" : "nonzero");
}

bool atlas_obj_on() {
    static const bool on = env_str("NX_ATLAS_OBJ_TRACE") != nullptr;
    return on;
}

// Called from the creation trace: arm on a texture of the subject shape.
void atlas_obj_arm(uint64_t handle, uint32_t width, uint32_t height, uint32_t format) {
    if (!atlas_obj_on()) return;
    if (width != 512 || height != 256 || format != 0x25) return;
    uint64_t expected = 0;
    if (!g_obj_armed_handle.compare_exchange_strong(expected, handle)) return;  // first one wins
    log("atlas obj: armed on handle %llx, %ux%u f%x (the object is found by that handle, [object+0])",
        (unsigned long long)handle, width, height, format);
}

// Called from updateNVNtexture's entry (code_320.cpp): is this the armed object, and what does its state look like?
// Every updateNVNtexture caller, counted, so the two atlases' provenance can be compared by symbol. Independent of
// NX_ATLAS_OBJ_TRACE: NX_ATLAS_UPD_CALLERS=1.
std::map<std::string, uint64_t> g_upd_callers;
std::map<uint64_t, std::pair<std::string, uint64_t>> g_upd_lr_counts;  // by return address: (name, calls)
std::map<uint64_t, const std::string*> g_upd_by_object;  // object -> cached caller name (no per-call copy)

bool atlas_upd_callers_on() {
    static const bool on = env_str("NX_ATLAS_UPD_CALLERS") != nullptr;
    return on;
}

// The recompiled units cannot see nx::describe (nvn_runtime.h is not in their include path), so they pass the return
// address and this describes it.
void atlas_upd_caller_addr(uint64_t lr, uint64_t object) {
    if (!atlas_upd_callers_on()) return;
    // describe() scans the module's whole symbol table; at ~27k calls a frame that took the run from 17 fps to 5 and
    // it never reached PlayerMake. Cache per return address.
    // Keyed by return address, not by name: a std::map keyed on std::string did a full string comparison on every
    // call (~30k a frame) and held the run at 13 fps, short of PlayerMake.
    auto& by_lr = g_upd_lr_counts;
    auto it = by_lr.find(lr);
    if (it == by_lr.end()) it = by_lr.emplace(lr, std::make_pair(describe(lr), uint64_t(0))).first;
    const std::string& who = it->second.first;
    uint64_t& n = it->second.second;
    if (n++ == 0) {
        // The label beside the caller: together they say what the surface is and who authored it.
        std::string label;
        if (uint64_t lp = object ? uint64_t(nx::ld<uint64_t>(object + 0x178)) : 0) {
            const char* c = reinterpret_cast<const char*>(lp);
            for (int k = 0; k < 64; k++) {
                char ch = c[k];
                if (!ch) break;
                label.push_back(ch >= 32 && ch < 127 ? ch : '.');
            }
        }
        log("atlas upd: first updateNVNtexture from %s (object %llx, label \"%s\")", who.c_str(),
            (unsigned long long)object, label.c_str());
    }
    // Per object: the last caller that rebuilt it. The NVNtexture of a TextureData sits at [object + 0xb0], so the two
    // atlases can be compared by the symbol that fed each one.
    g_upd_by_object[object] = &who;
}

void atlas_upd_object_report(uint64_t handle) {
    if (!atlas_upd_callers_on()) return;
    auto it = g_upd_by_object.find(handle - 0xb0);
    log("atlas upd: texture %llx (object %llx) last rebuilt by %s", (unsigned long long)handle,
        (unsigned long long)(handle - 0xb0),
        it == g_upd_by_object.end() ? "(never updated by an observed caller)" : it->second->c_str());
}

void atlas_upd_caller_note(const char* caller, uint64_t object) {
    if (!atlas_upd_callers_on()) return;
    uint64_t& n = g_upd_callers[caller ? caller : "?"];
    if (n++ == 0)
        log("atlas upd: first updateNVNtexture from %s (object %llx)", caller ? caller : "?",
            (unsigned long long)object);
}

void atlas_upd_caller_report(uint64_t frame) {
    if (!atlas_upd_callers_on() || g_upd_callers.empty()) return;
    // Once per 300 frames: the counters change on almost every call, so keying on change wrote 15k lines in one run
    // and, with per-line flushing, held it at 5.9 fps.
    static uint64_t last_frame = ~0ull;
    if (last_frame != ~0ull && frame - last_frame < 300) return;
    last_frame = frame;
    uint64_t total = 0;
    g_upd_callers.clear();
    for (auto& [lr, nv] : g_upd_lr_counts) g_upd_callers[nv.first] = nv.second;
    for (auto& [k, v] : g_upd_callers) total += v;
    log("atlas upd f=%llu: %zu distinct callers of updateNVNtexture, %llu calls", (unsigned long long)frame,
        g_upd_callers.size(), (unsigned long long)total);
    // The comparison this trace exists for: the atlas that IS rendered into against the one that is not.
    if (uint64_t armed = g_obj_armed_handle.load(std::memory_order_relaxed)) atlas_upd_object_report(armed);
    {
        // any 512x256 f25 texture that has been a colour target, for contrast
        for (auto& [h, r] : g_rt)
            if (g_handles.count(h) && g_handles[h].width == 512 && g_handles[h].height == 256) {
                atlas_upd_object_report(h);
                break;
            }
    }
    uint32_t shown = 0;
    for (auto& [k, v] : g_upd_callers) {
        if (shown++ >= 12) break;
        log("atlas upd f=%llu:   %6llu  %s", (unsigned long long)frame, (unsigned long long)v, k.c_str());
    }
}

// object -> the handle it filled, from every updateNVNtexture entry. Cumulative on purpose: the arm happens inside the
// creation call, so the entry hook runs BEFORE the arm for the very texture we care about. A history makes that
// call visible to the later report instead of losing it.
std::map<uint64_t, uint64_t> g_upd_history;

void atlas_obj_note(const char* what, uint64_t object, uint64_t nvn_texture) {
    if (!atlas_obj_on()) return;
    g_upd_history[object] = nvn_texture;
    const uint64_t armed_handle = g_obj_armed_handle.load(std::memory_order_relaxed);
    if (!armed_handle || nvn_texture != armed_handle) return;
    g_obj_updates.fetch_add(1, std::memory_order_relaxed);
    g_obj_armed_object.store(object, std::memory_order_relaxed);
    g_obj_confirmed.fetch_add(1, std::memory_order_relaxed);
    auto u8 = [](uint64_t a) { return a ? uint32_t(nx::ld<uint8_t>(a)) : 0u; };
    auto u32 = [](uint64_t a) { return a ? uint32_t(nx::ld<uint32_t>(a)) : 0u; };
    auto u64 = [](uint64_t a) { return a ? uint64_t(nx::ld<uint64_t>(a)) : 0ull; };
    // [object + 0x178] is agl::TextureData's debug label (main_00ED509C, getDebugLabel: ldr x9, [x0, #0x178]). It is
    // the name agl gave this surface, which identifies what it was meant to hold.
    uint64_t label_ptr = u64(object + 0x178);
    std::string label;
    if (label_ptr) {
        const char* c = reinterpret_cast<const char*>(label_ptr);
        for (int k = 0; k < 64; k++) {
            char ch = c[k];
            if (!ch) break;
            label.push_back(ch >= 32 && ch < 127 ? ch : '.');
        }
    }
    log("atlas obj: %s obj %llx f%llu: label \"%s\" [0]=%llx [0x170]=%#x gate %#x",
        what, (unsigned long long)object, (unsigned long long)nx::g_frame.load(), label.c_str(),
        (unsigned long long)u64(object), u32(object + 0x170), u8(object + 0x1c4));
}

bool atlas_gate_on() {
    static const bool on = env_str("NX_AGL_GATE_TRACE") != nullptr;
    return on;
}

void atlas_xfer_trace_note(const char* what, uint64_t src, uint64_t dst, uint64_t level, uint64_t layer) {
    static std::atomic<uint64_t> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) >= 200) return;
    log("atlas xfer: %s src %llx dst %llx (level %llu layer %llu), frame %llu", what, (unsigned long long)src,
        (unsigned long long)dst, (unsigned long long)level, (unsigned long long)layer,
        (unsigned long long)nx::g_frame.load());
}

void atlas_rt_trace_note(uint64_t handle, uint32_t slot, uint64_t resolved, uint32_t count, uint64_t level,
                         uint64_t layer) {
    (void)layer;
    RtCount& r = g_rt[handle];
    if (!r.binds) {
        r.first_frame = nx::g_frame.load();
        r.slot = slot, r.count = count, r.resolved = resolved;
    }
    r.binds++;
    r.last_frame = nx::g_frame.load();
    r.levels |= 1ull << (level < 64 ? level : 63);
}

namespace {

void note(uint64_t handle, uint64_t frame, bool rendered, const char* fs_hash) {
    GpuImage* img = image_of(handle);
    const Texture* tex = get<Texture>(handle);
    HandleInfo& i = g_handles[handle];
    if (i.width == 0) {
        if (img) {
            i.width = img->width, i.height = img->height, i.levels = img->levels;
            i.nvn_format = img->nvn_format, i.vk_format = uint32_t(img->format);
            i.image = reinterpret_cast<uint64_t>(img->image);
        }
        i.is_snapshot = handle >= kSnapshot;
        i.texels = img ? img->texels : false;
        if (tex) i.memory = tex->memory, i.pool = tex->pool, i.offset = tex->offset;
        i.first_frame = frame;
    } else if (img && i.image != reinterpret_cast<uint64_t>(img->image)) {
        // One guest handle, two VkImages: image_of's StorageKey split it (the reuse cache or a changed descriptor).
        static uint64_t split_logged = 0;
        if (split_logged++ < 200)
            log("atlas f=%llu: handle %llx resolved to a SECOND image (%llx -> %llx): one handle, two images",
                (unsigned long long)frame, (unsigned long long)handle, (unsigned long long)i.image,
                (unsigned long long)reinterpret_cast<uint64_t>(img->image));
        i.image = reinterpret_cast<uint64_t>(img->image);
    }
    if (rendered) {
        i.rendered++;
    } else {
        i.sampled++;
        if (i.fs.empty() && fs_hash && *fs_hash) i.fs = fs_hash;
    }
    i.last_frame = frame;
}

}  // namespace

// Once per draw, with the draw's colour targets and the textures it samples (both already resolved).
void atlas_probe_draw(uint64_t frame, const Targets& t,
                      const std::vector<replay::ResolvedTexture>& sampled, const char* fs_hash) {
    if (!atlas_probe_on()) return;
    static const uint64_t from = env_num("NX_ATLAS_PROBE_FROM", 0);
    static const uint64_t to = env_num("NX_ATLAS_PROBE_TO", ~0ull);
    if (frame < from || frame > to) return;
    for (uint32_t k = 0; k < t.color_count; k++)
        if (t.colors[k]) note(t.colors[k], frame, true, nullptr);
    for (const replay::ResolvedTexture& r : sampled)
        if (r.texture) note(r.texture, frame, false, fs_hash);
}

// The guest bytes behind a handle, as {size, nonzero}. All zero means the asset never reached guest memory (a loader
// or packaging path); non-zero means it arrived and the empty image is an upload/view problem instead.
struct GuestFill {
    uint64_t size = 0, nonzero = 0, sampled_bytes = 0;
};
GuestFill guest_fill(uint64_t handle, uint64_t memory) {
    GuestFill f;
    const Texture* t = get<Texture>(handle);
    f.size = t ? t->storage_size : 0;
    if (!memory || !f.size) return f;
    const auto* p = reinterpret_cast<const uint8_t*>(memory);
    // Sample O(1): the whole storage of a 512x256 atlas is 512 KB, which is cheap, but a big one is not.
    const uint64_t step = f.size <= (1u << 20) ? 1 : std::max<uint64_t>(1, f.size / (1u << 20));
    for (uint64_t off = 0; off < f.size; off += step) {
        if (p[off]) f.nonzero++;
        f.sampled_bytes++;
    }
    return f;
}

// The presented frame advanced (nvn_queue.cpp): the set report, which does NOT depend on NX_ATLAS_PROBE. Gating it on
// that env made NX_ATLAS_SET alone print nothing, which read like "no empty surfaces" when it was "no probe".
// The object report, in its own function so it is not gated behind NX_ATLAS_PROBE (the early return in
// atlas_probe_frame hid it for two runs).
void atlas_obj_report(uint64_t frame) {
    if (!atlas_obj_on()) return;
    const uint64_t armed = g_obj_armed_handle.load(std::memory_order_relaxed);
    if (!armed) return;
    static uint64_t last = ~0ull;
    if (last != ~0ull && frame - last < 300) return;
    last = frame;
    uint64_t object = 0, hits = 0;
    for (auto& [o, h] : g_upd_history)
        if (h == armed) object = o, hits++;
    log("atlas obj f=%llu: handle %llx -- %s; %zu objects updated in total", (unsigned long long)frame,
        (unsigned long long)armed,
        hits ? "updateNVNtexture DID fill it" : "no updateNVNtexture call ever filled it",
        g_upd_history.size());
    if (hits)
        log("atlas obj f=%llu:   filled by object %llx (%llu records)", (unsigned long long)frame,
            (unsigned long long)object, (unsigned long long)hits);
}

void atlas_set_frame(uint64_t frame) {
    atlas_upd_caller_report(frame);
    atlas_obj_report(frame);
    atlas_fill_poll(frame);
    atlas_fill_report(frame);
    if (!atlas_set_on()) return;
    static uint64_t last = ~0ull;
    static uint64_t n = 0;
    if (frame == last) return;
    last = frame;
    if ((n++ % 30) != 0) return;  // the scan walks every atlas's bytes; once per 30 frames is enough
    atlas_set_report(frame);
}

// The presented frame advanced: report the sampled-but-never-rendered handles, grouped by shape.
void atlas_probe_frame(uint64_t frame) {
    if (!atlas_probe_on() || frame == g_last_frame) return;
    g_last_frame = frame;
    static const uint64_t from = env_num("NX_ATLAS_PROBE_FROM", 0);
    static const uint64_t to = env_num("NX_ATLAS_PROBE_TO", ~0ull);
    static const uint64_t every = env_num("NX_ATLAS_PROBE_EVERY", 60);
    static const uint32_t min_levels = uint32_t(env_num("NX_ATLAS_PROBE_MINLEVELS", 2));
    if (frame < from || frame > to) return;
    const bool report = every <= 1 || (g_reports % every) == 0;
    g_reports++;
    if (!report) return;

    struct Shape {
        uint32_t n = 0, rendered = 0;
        std::vector<uint64_t> only_sampled;
    };
    std::map<std::string, Shape> shapes;
    uint64_t only_sampled_total = 0;
    for (auto& [h, i] : g_handles) {
        if (i.levels < min_levels) continue;
        char key[96];
        std::snprintf(key, sizeof key, "f%x %ux%u L%u", i.nvn_format, i.width, i.height, i.levels);
        Shape& s = shapes[key];
        s.n++;
        if (i.rendered) {
            s.rendered++;
        } else {
            s.only_sampled.push_back(h);
            only_sampled_total++;
        }
    }
    log("atlas f=%llu: %zu handles with >=%u levels, %llu sampled but NEVER rendered, in %zu shapes",
        (unsigned long long)frame, g_handles.size(), min_levels, (unsigned long long)only_sampled_total,
        shapes.size());
    // Whether a rendered image exists over the same guest storage as a sampled-only handle: the share in image_of
    // (g_live_images) is what should have handed the sampler that image instead of an empty stand-in, so a "same
    // storage, rendered" handle names the exact place the share missed.
    const auto rendered_over = [](uint64_t memory) -> uint64_t {
        if (!memory) return 0;
        uint64_t found = 0;
        for (auto& [h, i] : g_handles)
            if (i.memory == memory && i.rendered && h < kSnapshot) found = h;
        return found;
    };
    if (atlas_gate_on()) {
        static uint64_t lu = 0, ls = 0, lw = 0;
        const uint64_t u = g_gate_update.load(std::memory_order_relaxed);
        const uint64_t k = g_gate_skip.load(std::memory_order_relaxed);
        const uint64_t w = g_gate_wrap.load(std::memory_order_relaxed);
        if (u != lu || k != ls || w != lw) {
            log("agl gate f=%llu: %llu reached updateNVNtexture, %llu SKIPPED (bit 6 clear, last flags %#x), "
                "%llu wrap branch", (unsigned long long)frame, (unsigned long long)u, (unsigned long long)k,
                g_gate_flags_skip.load(std::memory_order_relaxed), (unsigned long long)w);
            lu = u, ls = k, lw = w;
        }
    }
    // How many copies and image bindings exist at all: the denominator a silent NX_ATLAS_XFER_TRACE needs.
    if (env_str("NX_ATLAS_XFER_TRACE")) {
        static uint64_t last_c = 0, last_b = 0;
        const uint64_t c = atlas_xfer_total_copies(), b = atlas_xfer_total_binds();
        if (c != last_c || b != last_b) {
            log("atlas xfer f=%llu: %llu texture copies and %llu image bindings seen so far", (unsigned long long)frame,
                (unsigned long long)c, (unsigned long long)b);
            last_c = c, last_b = b;
        }
    }
    // Every handle ever bound as a colour target, whatever the env filter let through: the decisive list for
    // "is the empty atlas ever rendered into".
    if (!g_rt.empty()) {
        log("atlas rt f=%llu: %zu distinct colour targets bound so far", (unsigned long long)frame, g_rt.size());
        for (auto& [h, r] : g_rt)
            log("atlas rt f=%llu:   %-16llx binds %llu, frames %llu..%llu, levels %llx, as slot %u of %u -> %llx",
                (unsigned long long)frame, (unsigned long long)h, (unsigned long long)r.binds,
                (unsigned long long)r.first_frame, (unsigned long long)r.last_frame,
                (unsigned long long)r.levels, r.slot, r.count, (unsigned long long)r.resolved);
    }
    uint32_t shown = 0;
    for (auto& [key, s] : shapes) {
        if (s.only_sampled.empty() || shown++ >= 24) continue;
        log("atlas f=%llu:   %-20s %u handles, %u rendered, %zu sampled-only", (unsigned long long)frame, key.c_str(),
            s.n, s.rendered, s.only_sampled.size());
        uint32_t k = 0;
        for (uint64_t h : s.only_sampled) {
            if (k++ >= 8) break;
            const HandleInfo& i = g_handles[h];
            const uint64_t live = rendered_over(i.memory);
            const GuestFill gf = guest_fill(h, i.memory);
            const Texture* t = get<Texture>(h);
            log("atlas f=%llu:     %-16llx%s sampled %llu, frames %llu..%llu, image %llx, mem %llx, "
                "guest %llu/%llu nonzero (%llu B), writes %zu dirty %d texels %d, fs %s%s",
                (unsigned long long)frame, (unsigned long long)h, i.is_snapshot ? " (snap)" : "",
                (unsigned long long)i.sampled, (unsigned long long)i.first_frame,
                (unsigned long long)i.last_frame, (unsigned long long)i.image, (unsigned long long)i.memory,
                (unsigned long long)gf.nonzero, (unsigned long long)gf.sampled_bytes, (unsigned long long)gf.size,
                t ? t->writes.size() : size_t(0), t ? int(t->dirty) : -1, i.texels ? 1 : 0,
                i.fs.empty() ? "-" : i.fs.c_str(),
                live ? " <- SAME STORAGE RENDERED" : "");
        }
        if (s.only_sampled.size() > 8)
            log("atlas f=%llu:     ... %zu more", (unsigned long long)frame, s.only_sampled.size() - 8);
        // The handles of this shape that WERE rendered: their kind decides whether the game really rendered this
        // shape or the port built the target from a descriptor copy (a synthetic key) while the real texture is the
        // sampled-only one.
        uint32_t rk = 0;
        for (auto& [h, i] : g_handles) {
            char hkey[96];
            std::snprintf(hkey, sizeof hkey, "f%x %ux%u L%u", i.nvn_format, i.width, i.height, i.levels);
            if (std::strcmp(hkey, key.c_str()) != 0 || !i.rendered || rk++ >= 6) continue;
            const char* kind = h >= 0xF000000000000000ull ? "kept" : h >= kSnapshot ? "SYNTHETIC" : "guest";
            log("atlas f=%llu:     RENDERED %-16llx %-9s rendered %llu, sampled %llu, image %llx, mem %llx",
                (unsigned long long)frame, (unsigned long long)h, kind, (unsigned long long)i.rendered,
                (unsigned long long)i.sampled, (unsigned long long)i.image, (unsigned long long)i.memory);
        }
    }
}

}  // namespace nx::nvn
