#include "cpu_replay_profile.h"
// The descriptor sets of a draw or dispatch (split from nvn_draw.cpp): the textures its bindings name, resolved once
// per draw (gather_textures), the sets built from the bound state (build_sets) and bound (bind_sets), and the draw's
// shared inputs. The replay's CPU shortcuts of docs/nvn/PERF-PLAN.md live here and in nvn_draw.cpp; NX_DRAW_SLOW
// turns them off (draw_slow, nvn_draw_state.h). Everything here runs under the GPU lock, one draw at a time.
#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>

#include <nx/runtime.h>  // NX_LIGHT_PROBE (nx::g_frame, log)
#include "nvn_draw_state.h"

namespace nx::nvn::replay {

using namespace nx::vk;

DrawTextures g_textures;

bool draw_slow(uint32_t what) {
    static const uint32_t mask = [] {
        const char* e = std::getenv("NX_DRAW_SLOW");
        if (!e) return 0u;
        uint32_t m = 0;
        for (; *e; e++) {  // only letters of "mehsu": those; anything else (1): all
            const char* letters = "mehsu";
            const char* at = std::strchr(letters, *e);
            if (!at) return ~0u;
            m |= 1u << (at - letters);
        }
        return m ? m : ~0u;
    }();
    return (mask & what) != 0;
}

uint32_t handle_texture(uint64_t handle, uint32_t* sampler) {
    if (sampler) *sampler = uint32_t(handle >> 20) & 0xFFF;
    return uint32_t(handle & 0xFFFFF);
}

namespace {

int api_stage(ShaderStage s) { return s == ShaderStage::Fragment ? 1 : s == ShaderStage::Compute ? 5 : 0; }

// The texture and sampler a handle names in the bound pools, looked up (texture_for without its cache).
// `has_sampler`: the sampler pool had the slot (`sampler` is left alone otherwise).
void lookup_handle(uint64_t handle, uint64_t& texture, SamplerInfo& sampler, ViewInfo* view,
                   bool* has_sampler = nullptr) {
    CpuReplayScope detail_scope(CpuReplayStage::HandleResolve);
    uint32_t sid = 0;
    uint32_t tid = handle_texture(handle, &sid);
    texture = 0;
    if (view) *view = {};
    // The pools' maps are read under the objects lock, and at the replay's mark (nvn_incarnation.cpp): the game's
    // recording thread registers the next frame's slots meanwhile (98% of the registrations, DEBUG.md #56).
    auto* tp = get<DescriptorPool>(g_state.texture_pool);
    auto* sp = get<DescriptorPool>(g_state.sampler_pool);
    PoolEntry e;
    {
        std::shared_lock lk(objects_lock());
        // A slot empty at the mark was registered after the lists were recorded but before the submit: the current
        // entry (NVN reads descriptors when the GPU runs; DEBUG.md #64). NX_MARK_EMPTY_OLD=1: the empty entry.
        if (tp && (!pool_entry_at(g_state.texture_pool, tid, t_replay_mark, e) || (!e.has && !mark_empty_old()))) {
            e = {};
            if (auto it = tp->textures.find(tid); it != tp->textures.end()) e.has = true, e.texture = it->second;
            if (auto it = tp->snapshots.find(tid); it != tp->snapshots.end()) e.snapshot = it->second;
            if (auto it = tp->views.find(tid); it != tp->views.end()) e.has_view = true, e.view = it->second;
        }
        SamplerSlot ss;
        // A slot empty at the mark was registered after the lists were recorded but before the submit (NVN reads
        // descriptors when the GPU runs): the current entry is the one.
        if (sp && sampler_entry_at(g_state.sampler_pool, sid, t_replay_mark, ss) && ss.has) {
            sampler = ss.info;
            if (has_sampler) *has_sampler = true;
        } else if (sp) {
            if (auto it = sp->samplers.find(sid); it != sp->samplers.end()) {
                sampler = it->second;
                if (has_sampler) *has_sampler = true;
            }
        }
    }
    if (tp) {
        texture = e.texture;
        // The slot's texture gone or re-initialized as another kind: the copy made at registration (nvn_objects.cpp).
        // NX_SNAPSHOT_SHAPE=1 also uses the copy when only the memory or size changed (the pool's descriptor copy):
        // it broke the course's foreground flowers (dynamic-resolution targets re-initialized every frame are meant
        // to be followed) and did not light the Goombas (docs/nvn/DEBUG.md #45).
        static const bool kind_only = std::getenv("NX_SNAPSHOT_SHAPE") == nullptr;
        // Re-initialized over other memory: the struct now holds another texture, while the pool's descriptor still
        // names the registered memory. Wonder registers its 64x36 aerial-haze texture in a new slot every frame and
        // reuses the struct for a dynamic-resolution target of the same format before the replay: 6.5% of course
        // frames sampled that target instead, and the background lost its haze for a frame (DEBUG-2 #92). A target
        // re-initialized in place (same memory, new size) is still followed (#45). NX_SNAPSHOT_MEMORY=0: as before.
        static const bool memory_rule = [] {
            const char* e = std::getenv("NX_SNAPSHOT_MEMORY");
            return !(e && e[0] == '0');
        }();
        // NX_NO_SNAPSHOT_SUB=1 (bisecting): never substitute the registration copy. Splatoon 2 re-registers its
        // dynamic-resolution targets into rotating slot blocks every frame, so a slot's copy can name a target from
        // an earlier block while the live slot names the one in use; the copy has no image unless a cube pass handed
        // it one (nvn_objects.cpp), and at Inkopolis Square the fullscreen blur then reads a cleared stand-in.
        static const bool no_snapshot_sub = std::getenv("NX_NO_SNAPSHOT_SUB") != nullptr;
        if (!no_snapshot_sub && texture && e.snapshot) {
            Texture* now = get<Texture>(texture);
            Texture* then = get<Texture>(e.snapshot);
            bool moved = now && then && !kind_only &&
                         (now->memory != then->memory || now->width != then->width || now->height != then->height ||
                          now->depth != then->depth || now->levels != then->levels);
            moved = moved || (now && then && memory_rule && now->memory != then->memory);
            bool differs = moved || (now && then && (now->target != then->target || now->format != then->format));
            // PATCH-SNAPSHOT-CONTENT: the copy exists to stand in for a texture the slot no longer has. When the live
            // texture already holds content, the copy is the stale one: at Inkopolis Square the fullscreen blur
            // (mask 6: G and B only) read a full-resolution f25 copy of storage that by then held a rendered smaller
            // f3f target, so the copy's upload stand-in (black) wiped G and B from everything drawn before it and
            // the plaza rendered pure red. Splatoon 2 re-registers dynamic-resolution targets into rotating slot
            // blocks, so the live texture's memory may differ from the copy's: the live image is still the current
            // content, and the nosub A/B fixed the plaza this way (Ronly 1.82% vs 17.14%).
            // Keep the live texture only when its image has content: GPU-rendered, uploaded from guest memory, or
            // given texels. A live texture that is still a cleared stand-in must not hide the registered copy: the
            // news screen's live target is not uploaded yet while its copy holds the last uploaded video frame.
            // The rendered-only guard fixed 09000 but not 08000; the unconditional keep-live guard fixed the plaza
            // but blacked the news screen (2026-11-09). This content guard is the middle ground.
            static const bool sub_stale = std::getenv("NX_SNAPSHOT_SUB_STALE") != nullptr;
            if (differs && !sub_stale && now && then && !then->descriptor_copy && now->image &&
                (now->image->rendered || now->image->texels ||
                 (now->image->uploaded && now->image->content))) {
                static const int keep_cap = std::getenv("NX_KEEP_LOG_ALL") ? 100000 : 40;
                static int keep_live = 0;
                if (keep_live++ < keep_cap)
                    log("nvn: slot keeps live texture %llx over its copy %llx (mem %llx: live f%x %ux%u, copy f%x "
                        "%ux%u)", (unsigned long long)texture, (unsigned long long)e.snapshot,
                        (unsigned long long)now->memory, now->format, now->width, now->height, then->format,
                        then->width, then->height);
                differs = false;
            }
            if (then && (then->descriptor_copy || !now || differs)) texture = e.snapshot;
        }
        if (view && e.has_view) *view = e.view;
    }
}

}  // namespace

// NX_FRAME_SIG's watched draws: how a handle's texture slot resolves (the mark's entry against the current one).
std::string explain_texture_slot(uint64_t handle) {
    uint32_t sid = 0, tid = handle_texture(handle, &sid);
    auto* tp = get<DescriptorPool>(g_state.texture_pool);
    if (!tp) return "no pool";
    std::shared_lock lk(objects_lock());
    PoolEntry e;
    bool at_mark = pool_entry_at(g_state.texture_pool, tid, t_replay_mark, e);
    auto cur = tp->textures.find(tid);
    auto cs = tp->snapshots.find(tid);
    auto desc = [](uint64_t key) {
        auto o = objects().find(key);
        auto* t = o == objects().end() ? nullptr : dynamic_cast<Texture*>(o->second.get());
        char b[96];
        std::snprintf(b, sizeof b, "%llx(%ux%u f%x m%llx)", (unsigned long long)(key & 0xFFFFF), t ? t->width : 0,
                      t ? t->height : 0, t ? t->format : 0, (unsigned long long)(t ? t->memory : 0));
        return std::string(b);
    };
    char b[160];
    std::snprintf(b, sizeof b, "{id %x mark %llu now %llu: ", tid, (unsigned long long)t_replay_mark,
                  (unsigned long long)current_epoch());
    std::string s = b;
    if (at_mark) s += "at mark " + (e.has ? desc(e.texture) : std::string("empty")) + " snap " + desc(e.snapshot) + "; ";
    s += "current " + (cur != tp->textures.end() ? desc(cur->second) : std::string("none")) + " snap " +
         (cs != tp->snapshots.end() ? desc(cs->second) : std::string("none")) + "}";
    return s;
}

namespace {

// What a handle resolves to, once per submit (docs/nvn/PERF-PLAN.md step 4). The replay's mark (nvn_incarnation.cpp,
// DEBUG.md #55-#57) makes (texture pool, sampler pool, handle) -> (texture, its object, view) constant within a
// submit: every lookup answers as of the mark, and what the mark resolves to is freed only by drain_objects, between
// replays. Sampler slots have no such history; one registered again during a replay keeps its first value here. The
// image's state is not cached (sampled_ready and sampled_view run for every draw). Open addressing, no removal;
// emptied by bumping the generation.
struct HandleSlot {
    uint64_t generation = 0;  // g_handle_generation when filled
    uint64_t handle = 0, texture_pool = 0, sampler_pool = 0;  // the key (handle: its 32 bits)
    uint64_t texture = 0;       // as lookup_handle gives it
    Texture* object = nullptr;  // get<Texture>(texture)
    bool has_sampler = false;
    SamplerInfo sampler;
    ViewInfo view;
    VkSampler vk_sampler[2] = {};  // sampler_for(sampler, shadow), once a binding asked
};
constexpr uint32_t kHandleSlots = 2048;  // a course frame names a few hundred handles
HandleSlot g_handle_slots[kHandleSlots];
uint64_t g_handle_generation = 1, g_handle_mark = 0;
uint32_t g_handle_used = 0;
uint64_t g_handle_hits = 0, g_handle_misses = 0, g_sets_skipped = 0;
uint64_t g_handle_uncached = 0; // misses past the fixed table fill limit, never a dropped binding

void handles_reset() { g_handle_generation++, g_handle_used = 0; }

// The slot of `handle` in the bound pools, filled on first use; null without a replay mark (NX_TEXTURE_RACE_OLD: a
// lookup then answers as of now) or with NX_DRAW_SLOW. Valid until the next call.
HandleSlot* handle_slot(uint64_t handle) {
    CpuReplayScope detail_scope(CpuReplayStage::HandleResolve);
    uint64_t mark = t_replay_mark;
    if (!mark || draw_slow(kSlowHandles)) return nullptr;
    // Keep the submit's already resolved snapshots when a busy frame names many
    // new handles. Clearing on saturation discarded hot answers repeatedly.
    if (mark != g_handle_mark) handles_reset(), g_handle_mark = mark;
    handle &= 0xFFFFFFFFull;  // 20 bits of texture id, 12 of sampler id
    uint64_t tp = g_state.texture_pool, sp = g_state.sampler_pool;
    uint64_t h = (handle + 1) * 0x9E3779B97F4A7C15ull ^ tp * 0xC2B2AE3D27D4EB4Full ^ sp * 0x165667B19E3779F9ull;
    for (uint32_t k = uint32_t(h >> 40);; k++) {
        HandleSlot& s = g_handle_slots[k & (kHandleSlots - 1)];
        if (s.generation == g_handle_generation) {
            if (s.handle != handle || s.texture_pool != tp || s.sampler_pool != sp) continue;
            g_handle_hits++;
            return &s;
        }
        // Retain at least one quarter of the existing table as empty probe
        // terminators. An uncached new key uses the caller's original live
        // resolution path; existing keys still keep their first snapshot.
        if (g_handle_used >= kHandleSlots * 3 / 4) {
            ++g_handle_uncached;
            return nullptr;
        }
        s = HandleSlot{};
        s.generation = g_handle_generation, s.handle = handle, s.texture_pool = tp, s.sampler_pool = sp;
        lookup_handle(handle, s.texture, s.sampler, &s.view, &s.has_sampler);
        s.object = s.texture ? get<Texture>(s.texture) : nullptr;
        g_handle_used++, g_handle_misses++;
        return &s;
    }
}

// Host data every draw binds (the support buffer, c[0]) is the same for most draws of a submit, and was built and
// copied for each stage of each draw (~11 KB per draw). DEBUG.md #30's rule stands: dedup shares bytes by address, so
// only bytes that do not change during the submit may go through it, and the stack copies these were built in did.
// Here each distinct content gets a block of its own for the submit, found by what it is made from, and dedup keeps
// one upload of it. The blocks are reused from sets_begin_submit on, where dedup starts over too.
struct SupportBlock {
    float width = 0, height = 0;  // the key: support_buffer_set_viewport's arguments
    SupportBuffer sb;
};
struct ConstantsBlock {
    int hw = 0;         // the key: the Maxwell stage (vertex 0, fragment 4) and the stage's storage bindings,
    Range storage[16];  // all driver_constants reads outside compute
    std::array<uint8_t, 0x1000> bytes;
};
constexpr size_t kBlocks = 32;  // more distinct ones in a submit: copied per draw, as before
std::vector<std::unique_ptr<SupportBlock>> g_support;
std::vector<std::unique_ptr<ConstantsBlock>> g_constants;
size_t g_support_used = 0, g_constants_used = 0;
size_t g_constants_last[2] = {kBlocks, kBlocks}; // one borrowed slot per graphics stage, reset per submit

const SupportBuffer* support_block(float width, float height) {
    for (size_t k = 0; k < g_support_used; k++)
        if (std::memcmp(&g_support[k]->width, &width, 4) == 0 && std::memcmp(&g_support[k]->height, &height, 4) == 0)
            return &g_support[k]->sb;
    if (g_support_used == kBlocks) return nullptr;
    if (g_support_used == g_support.size()) g_support.push_back(std::make_unique<SupportBlock>());
    SupportBlock& b = *g_support[g_support_used++];
    b.width = width, b.height = height;
    b.sb = support_buffer_defaults();
    support_buffer_set_viewport(b.sb, width, height);
    return &b.sb;
}

const uint8_t* constants_block(ShaderStage stage, int st) {
    CpuReplayScope detail_scope(CpuReplayStage::ConstantBlockLookup);
    if (stage == ShaderStage::Compute) return nullptr;  // its table also lists the uniform blocks; a few per frame
    int hw = stage == ShaderStage::Fragment ? 4 : 0;
    const Range* key = g_state.storage[st];
    size_t& last = g_constants_last[hw == 4];
    // Consecutive draws normally keep a stage's storage bindings. Check that
    // exact existing block first instead of rescanning all earlier blocks.
    if (last < g_constants_used &&
        std::memcmp(g_constants[last]->storage, key, sizeof g_constants[last]->storage) == 0)
        return g_constants[last]->bytes.data();
    for (size_t k = 0; k < g_constants_used; k++)
        if (k != last && g_constants[k]->hw == hw &&
            std::memcmp(g_constants[k]->storage, key, sizeof g_constants[k]->storage) == 0) {
            last = k;
            return g_constants[k]->bytes.data();
        }
    if (g_constants_used == kBlocks) return nullptr;
    if (g_constants_used == g_constants.size()) g_constants.push_back(std::make_unique<ConstantsBlock>());
    last = g_constants_used;
    ConstantsBlock& b = *g_constants[g_constants_used++];
    b.hw = hw;
    std::memcpy(b.storage, key, sizeof b.storage);
    b.bytes = driver_constants(stage, st);
    return b.bytes.data();
}

// The buffer a descriptor points to: `bytes` copied into the upload buffer (at least 16 bytes, zero padded).
// Storage buffers written by compute shaders go back to guest memory after the submit (the GPU's writes are what the
// game and later work read; WriteBack in nvn_vk.h). One copy per written range, shared by the later work of the
// submit (nvn_written.cpp); g_write_backs: NX_COMPUTE_SEPARATE=1, a copy per binding.
std::vector<WriteBack> g_write_backs;
bool all_write_backs() {  // NX_WRITE_BACK_ALL=1: every compute storage binding, written or not (bisecting)
    static const bool on = std::getenv("NX_WRITE_BACK_ALL") != nullptr;
    return on;
}

// guest: the bytes are guest memory (a copy is shared by later draws of the submit); host scratch data (the support
// buffer, c[0]: on the stack, at the same address for every draw) is copied every time (docs/nvn/DEBUG.md #30).
VkDescriptorBufferInfo buffer_of(VkCommandBuffer cb, const void* bytes, uint64_t size, uint64_t min_size = 16,
                                 bool write_back = false, bool guest = true) {
    CpuReplayScope detail_scope(CpuReplayStage::BufferPrepare);
    uint64_t n = std::max<uint64_t>((size + 15) & ~15ull, min_size);
    const auto* p = static_cast<const uint8_t*>(bytes);
    if (!write_back && guest) {
        Upload u = read_upload(cb, p, size, n, 256);
        return {u.buffer, u.offset, n};
    }
    if (write_back && p && size && !written_separate()) {
        Upload u = written_bind(cb, p, size, n);
        return {u.buffer, u.offset, n};
    }
    Upload u = upload_alloc(n, 256);
    std::memset(u.ptr, 0, n);
    if (bytes && size) std::memcpy(u.ptr, bytes, size);
    // Only what a compute shader may have written goes back. Host scratch data came here too and was "written back"
    // after the submit to the stack address it had been built at (the support buffer and c[0] of every stage of every
    // draw, into a dead frame; with NX_ASYNC_GPU from whichever thread retired the submit). NX_DRAW_SLOW keeps that.
    if (bytes && size && (write_back || draw_slow(kSlowUploads)))
        g_write_backs.push_back({u.ptr, const_cast<uint8_t*>(static_cast<const uint8_t*>(bytes)), size});
    return {u.buffer, u.offset, n};
}

// The sets being built: scratch kept from draw to draw (three vectors, one of them ~130 KB, were allocated per draw).
struct SetWrite {  // one write of a set, as the set cache compares it
    uint32_t binding = 0, type = 0;
    uint64_t a = 0, b = 0, c = 0;  // buffer, offset, range; or view, sampler, layout
};
struct Descriptors {
    VkDescriptorSet sets[4] = {};
    std::vector<VkWriteDescriptorSet> writes;
    std::vector<uint8_t> set_index;  // the set of each write (its dstSet is filled when the set is known)
    std::vector<VkDescriptorBufferInfo> buffers;
    std::vector<VkDescriptorImageInfo> images;
    // Set 2's image writes and the image each actually samples (null: the dummy): bind_sets rewrites the layout these
    // declare to the image's layout at bind time, because build_sets runs before begin_rendering and cannot know it
    // (VUID-vkCmdDrawIndexed-imageLayout-00344).
    struct TexWrite {
        VkDescriptorImageInfo* info = nullptr;
        GpuImage* image = nullptr;
    };
    std::vector<TexWrite> tex_writes;
    std::vector<SetWrite> key;  // scratch for the set cache
    uint64_t dynamic = 0;              // set 0 bindings given a dynamic offset (ProgramLayout::dynamic)
    uint32_t dynamic_offset[64] = {};  // their ring offsets, by binding
};
Descriptors g_sets;

// The set cache (docs/nvn/android-perf/PLAN.md R3): a set with the same layout and the same writes as one made earlier
// in this submit is that set. Every draw allocated and wrote up to four sets (~1,500 allocations and ~5,000 writes per
// course frame), most of it driver time on Adreno; texture sets repeat across the draws of a material, and buffer sets
// whenever dedup gave the same ring offsets. Sets come from the submit's pool and are reset with it, so entries live
// one submit (sets_begin_submit). The writes are compared in full, not by hash only. NX_SET_CACHE=0: off.
struct CachedSet {
    uint64_t generation = 0, hash = 0;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    uint32_t at = 0, n = 0;  // its writes in g_set_arena
    VkDescriptorSet set = VK_NULL_HANDLE;
};
constexpr uint32_t kSetSlots = 8192;
CachedSet g_set_cache[kSetSlots];
std::vector<SetWrite> g_set_arena;
uint64_t g_set_generation = 1, g_set_hits = 0, g_set_misses = 0;
uint32_t g_set_used = 0;

bool set_cache_on() {
    static const bool on = [] {
        const char* e = std::getenv("NX_SET_CACHE");
        return !(e && e[0] == '0') && !draw_slow(kSlowEmptySets);
    }();
    return on;
}

template <typename H>
uint64_t handle_bits(H h) {
    uint64_t v = 0;
    std::memcpy(&v, &h, sizeof h < sizeof v ? sizeof h : sizeof v);
    return v;
}

// d.sets from the cache or newly made, the writes of the cached ones dropped and the rest pointed at their new sets.
void resolve_sets(const ProgramLayout& layout) {
    CpuReplayScope detail_scope(CpuReplayStage::DescriptorResolve);
    Descriptors& d = g_sets;
    // Group keys in the existing scratch vector. Previously each set scanned
    // all writes, then every new set scanned them again to assign dstSet.
    // Keep each set's original write order and the exact same hash sequence.
    uint32_t count[4] = {}, begin[4] = {}, next[4] = {};
    uint64_t hash[4];
    bool fresh[4] = {};
    for (uint8_t k : d.set_index) ++count[k];
    for (uint32_t k = 0; k < 4; ++k) {
        if (k) begin[k] = begin[k - 1] + count[k - 1];
        next[k] = begin[k];
        hash[k] = handle_bits(layout.sets[k]) * 0x9E3779B97F4A7C15ull;
    }
    d.key.resize(d.writes.size());
    for (size_t i = 0; i < d.writes.size(); ++i) {
        const uint32_t k = d.set_index[i];
        const VkWriteDescriptorSet& w = d.writes[i];
        SetWrite e;
        e.binding = w.dstBinding, e.type = uint32_t(w.descriptorType);
        if (w.pBufferInfo)
            e.a = handle_bits(w.pBufferInfo->buffer), e.b = w.pBufferInfo->offset, e.c = w.pBufferInfo->range;
        else if (w.pImageInfo)
            e.a = handle_bits(w.pImageInfo->imageView), e.b = handle_bits(w.pImageInfo->sampler),
            e.c = uint64_t(w.pImageInfo->imageLayout);
        for (uint64_t v : {uint64_t(e.binding) << 32 | e.type, e.a, e.b, e.c})
            hash[k] = (hash[k] ^ v) * 0x100000001B3ull, hash[k] ^= hash[k] >> 31;
        d.key[next[k]++] = e;
    }
    for (uint32_t k = 0; k < 4; k++) {
        const uint64_t h = hash[k];
        d.sets[k] = VK_NULL_HANDLE;
        if (!count[k]) continue;
        CachedSet* slot = nullptr;
        for (uint32_t probe = uint32_t(h >> 32);; probe++) {
            CachedSet& c = g_set_cache[probe & (kSetSlots - 1)];
            if (c.generation != g_set_generation) {
                slot = &c;
                break;
            }
            if (c.hash == h && c.layout == layout.sets[k] && c.n == count[k] &&
                std::memcmp(&g_set_arena[c.at], d.key.data() + begin[k], count[k] * sizeof(SetWrite)) == 0) {
                d.sets[k] = c.set, g_set_hits++;
                break;
            }
        }
        if (d.sets[k]) continue;
        d.sets[k] = descriptor_set(layout.sets[k]), g_set_misses++;
        fresh[k] = d.sets[k] != VK_NULL_HANDLE;
        if (!d.sets[k] || g_set_used >= kSetSlots / 2) continue;
        *slot = {g_set_generation, h, layout.sets[k], uint32_t(g_set_arena.size()), count[k], d.sets[k]};
        g_set_arena.insert(g_set_arena.end(), d.key.begin() + begin[k], d.key.begin() + begin[k] + count[k]);
        g_set_used++;
    }
    size_t kept = 0;  // the writes of new sets only
    for (size_t i = 0; i < d.writes.size(); i++)
        if (fresh[d.set_index[i]]) {
            d.writes[i].dstSet = d.sets[d.set_index[i]];
            d.writes[kept++] = d.writes[i];
        }
    d.writes.resize(kept);
}

}  // namespace

std::vector<WriteBack>& separate_write_backs() { return g_write_backs; }

void texture_for(uint64_t handle, uint64_t& texture, SamplerInfo& sampler, ViewInfo* view) {
    HandleSlot* s = handle_slot(handle);
    if (!s) return lookup_handle(handle, texture, sampler, view);
    texture = s->texture;
    if (s->has_sampler) sampler = s->sampler;
    if (view) *view = s->view;
}

// Descriptor sets for a program's stages from the bound state: buffers (sets 0/1), textures (set 2, g_textures as
// gather_textures left them), storage images (set 3). Records uploads and layout changes, so it runs outside render
// passes when textures or images need them. A set is allocated when its first binding is written: the sets no stage
// declares anything in (usually two of the four) are neither allocated nor bound.
void build_sets(VkCommandBuffer cb, const std::vector<const ShaderInfo*>& shaders, const ProgramLayout& layout) {
    CpuReplayScope cpu_scope(CpuReplayStage::Descriptors);
    Descriptors& d = g_sets;
    if (draw_slow(kSlowScratch))
        d = Descriptors{};
    else
        d.writes.clear(), d.set_index.clear(), d.buffers.clear(), d.images.clear(), d.tex_writes.clear();
    d.dynamic = 0;
    const bool every_set = draw_slow(kSlowEmptySets), shared = !draw_slow(kSlowUploads), cached = set_cache_on();
    for (int k = 0; k < 4; k++) d.sets[k] = every_set ? descriptor_set(layout.sets[k]) : VK_NULL_HANDLE;
    auto set_of = [&](uint32_t k) {  // with the set cache, made (or found) in bind_sets
        d.set_index.push_back(uint8_t(k));
        if (cached) return VkDescriptorSet(VK_NULL_HANDLE);
        if (!d.sets[k]) d.sets[k] = descriptor_set(layout.sets[k]);
        return d.sets[k];
    };
    auto& writes = d.writes;
    auto& buffers = d.buffers;
    auto& images = d.images;
    buffers.reserve(1024), images.reserve(1024), writes.reserve(2048);  // pointers into them are kept
    d.tex_writes.reserve(256);
    float vw = g_state.has_viewport ? float(g_state.viewport[2]) : 1280.0f;
    float vh = g_state.has_viewport ? float(g_state.viewport[3]) : 720.0f;
    SupportBuffer sb;  // built when a binding gets a copy of its own
    bool sb_built = false;
    auto support = [&]() -> VkDescriptorBufferInfo {
        const SupportBuffer* block = shared ? support_block(vw, vh) : nullptr;
        if (block) {
            Upload u = dedup_upload(reinterpret_cast<const uint8_t*>(block), sizeof sb, sizeof sb, 256);
            return {u.buffer, u.offset, sizeof sb};
        }
        if (!sb_built) {
            sb = support_buffer_defaults();
            support_buffer_set_viewport(sb, vw, vh);
            sb_built = true;
        }
        return buffer_of(cb, &sb, sizeof sb, 16, false, false);
    };
    // A storage binding's bytes, and whether this compute stage writes them.
    auto storage = [](const ShaderInfo* s, const DescriptorBinding& b, int st, const uint8_t*& p, uint64_t& size) {
        const Range& r = b.nvn.index >= 0 && b.nvn.index < 16 ? g_state.storage[st][b.nvn.index] : Range{};
        p = r.address ? guest_bytes(r.address) : nullptr;
        size = p ? std::min<uint64_t>(r.size, 16ull << 20) : 0;
        return s->stage == ShaderStage::Compute &&
               (all_write_backs() || (b.binding < 64 && written_storage_bindings(s) >> b.binding & 1));
    };
    // The written ranges first (nvn_written.cpp): two bindings of one dispatch that meet get one copy, and bindings
    // that read what the dispatch writes see it, as on the GPU.
    for (auto [s, binding] : layout.bindings.storage_buffers) {
        const DescriptorBinding& b = *binding;
        const uint8_t* p;
        uint64_t size;
        if (storage(s, b, api_stage(s->stage), p, size) && p && size && !written_separate())
            written_bind(cb, p, size, std::max<uint64_t>((size + 15) & ~15ull, 0x10000));
    }
    for (auto [s, binding] : layout.bindings.buffers) {
        int st = api_stage(s->stage);
        const DescriptorBinding& b = *binding;
        VkDescriptorBufferInfo info{};
        switch (b.nvn.source) {
            case NvnSource::SupportBuffer: info = support(); break;
            case NvnSource::ConstantData: info = buffer_of(cb, s->constants.data(), s->constants.size()); break;
            case NvnSource::UniformBlock:
            case NvnSource::UniformAsStorage: {
                const Range& r = b.nvn.index >= 0 && b.nvn.index < 18 ? g_state.uniforms[st][b.nvn.index] : Range{};
                const uint8_t* p = r.address ? guest_bytes(r.address) : nullptr;
                // Reads past the bound size return 0 on Maxwell and garbage on Metal (a UI shader read c3[10]
                // of a 0x90-byte block and wrote Inf): the bound data goes in a zero-padded 4 KB at least.
                // Banks the shader indexes with a computed value (clamped to 64 KB, nvn_spirv_patch.cpp): all
                // 64 KB, so every read past the data returns 0 as on Maxwell.
                bool indexed = b.set == 0 && b.binding < 64 && (dynamic_uniform_bindings(s) >> b.binding & 1);
                // NX_UBO_DUMP=<dir> (+NX_UBO_DUMP_FROM/_TO): write every DISTINCT uniform block bound in the
                // frame window once, with an index, so a grey run and a red run can be diffed byte for byte.
                // Scanning every float of every binding on every draw stalls the run (the hang detector fires),
                // so this dedupes by (frame,address,size) and copies each block at most once.
                {
                    static const char* ud_dir = std::getenv("NX_UBO_DUMP");
                    if (ud_dir && p) {
                        static const uint64_t ud_lo = std::getenv("NX_UBO_DUMP_FROM")
                                                          ? std::strtoull(std::getenv("NX_UBO_DUMP_FROM"), nullptr, 10)
                                                          : 0;
                        static const uint64_t ud_hi = std::getenv("NX_UBO_DUMP_TO")
                                                          ? std::strtoull(std::getenv("NX_UBO_DUMP_TO"), nullptr, 10)
                                                          : ~0ull;
                        static std::set<std::pair<uint64_t, uint32_t>> ud_seen;
                        static FILE* ud_idx = nullptr;
                        static uint32_t ud_seq = 0;
                        static uint64_t ud_ok = 0, ud_fail = 0;
                        static uint32_t ud_idx_told = 0;
                        const uint64_t fr = nx::g_frame.load();
                        // UBODUMP-REPORT: one line proving the branch is reached at all, and with what.
                        {
                            static bool first = true;
                            if (first) {
                                first = false;
                                log("UBODUMP armed dir=%s window=%llu..%llu first f=%llu set=%d bind=%u idx=%d "
                                    "addr=%llx size=%llx", ud_dir, (unsigned long long)ud_lo,
                                    (unsigned long long)ud_hi, (unsigned long long)fr, b.set, b.binding,
                                    b.nvn.index, (unsigned long long)r.address, (unsigned long long)r.size);
                            }
                        }
                        if (fr >= ud_lo && fr <= ud_hi && ud_seq < 20000u) {
                            const uint32_t nb = uint32_t(std::min<uint64_t>(r.size, 0x10000));
                            if (nb && ud_seen.insert({uint64_t(p), nb}).second) {
                                char name[512];
                                std::snprintf(name, sizeof name, "%s/blk_%05u_%d_%u_%d_f%llu.bin", ud_dir,
                                              ud_seq, b.set, b.binding, b.nvn.index, (unsigned long long)fr);
                                FILE* f = std::fopen(name, "wb");
                                if (!f && ud_fail++ == 0)  // UBODUMP-REPORT
                                    log("UBODUMP open failed: %s errno=%d", name, errno);
                                if (f) {
                                    std::fwrite(p, 1, nb, f);
                                    std::fclose(f);
                                    ud_ok++;
                                }
                                if (!ud_idx) {
                                    ud_idx = std::fopen((std::string(ud_dir) + "/index.txt").c_str(), "w");
                                    if (!ud_idx && ud_idx_told++ == 0)  // UBODUMP-REPORT
                                        log("UBODUMP index open failed: %s errno=%d", ud_dir, errno);
                                }
                                if (ud_idx) {
                                    std::fprintf(ud_idx, "%05u %d %u %d %d %u %s\n", ud_seq, b.set, b.binding,
                                                 b.nvn.index, st, nb, s->hash.c_str());
                                    std::fflush(ud_idx);
                                }
                                ud_seq++;
                            }
                        }
                        if (fr > ud_hi) {
                            static bool told = false;
                            if (!told) {
                                told = true;
                                log("UBODUMP %s wrote %llu blocks (%llu failed), seq=%u",  // UBODUMP-REPORT
                                    ud_dir, (unsigned long long)ud_ok, (unsigned long long)ud_fail, ud_seq);
                            }
                        }
                    }
                }
                // NX_WPROBE=<frame>: for that presented frame only, one line per (stage,slot)
                // uniform block with the quads the world lighting formula reads. The UBO dump
                // dedupes globally by (address,size), so it can miss the block an individual
                // draw really saw; this reads the slots live at the draw. O(1) per slot.
                {
                    static const char* wp = std::getenv("NX_WPROBE");
                    static const uint64_t wp_frame = wp ? std::strtoull(wp, nullptr, 10) : ~0ull;
                    static uint32_t wp_n = 0;
                    if (wp && p && st == 1 && b.nvn.index >= 0 && b.nvn.index < 18 && wp_n < 400 &&
                        nx::g_frame.load() >= wp_frame) {
                        // Keyed by (shader, index): keying by index alone let the first draws of the
                        // run consume all 18 slots, so the world shader's lighting blocks were never
                        // printed. A handful of keys is all this needs; the cap bounds the work.
                        static std::set<std::pair<std::string, int>> seen;
                        if (seen.insert({s->hash, b.nvn.index}).second) {
                            const uint64_t n = std::min<uint64_t>(r.size / 16, 4096);
                            const float* f = reinterpret_cast<const float*>(p);
                            int offs[64];
                            int no = 0;
                            if (b.nvn.index == 3) {  // cb6: lighting quads plus the view/projection rows
                                for (int k : {5, 10, 11, 12, 13, 14, 15, 17, 18, 23}) offs[no++] = k;
                                for (int k = 28; k <= 43; k++) offs[no++] = k;
                            }
                            else if (b.nvn.index == 5)  // cb8
                                for (int k : {0, 5, 29, 30, 31, 32, 35, 38, 52, 53, 54}) offs[no++] = k;
                            else if (b.nvn.index == 7)  // cb10
                                for (int k : {0x190, 0x191, 0x192, 0x193, 0x194, 0x195, 0x196, 0x1ae,
                                              0x1cc, 0x1ea, 0x208, 0x226, 0x227, 0x228, 0x229, 0x22a,
                                              0x22b, 0x22d})
                                    offs[no++] = k;
                            else
                                for (uint64_t k = 0; k < 4; k++) offs[no++] = int(k);
                            std::string out;
                            char q[160];
                            for (int i = 0; i < no; i++) {
                                const int k = offs[i];
                                const bool ok = uint64_t(k) * 4 + 3 < n * 4;
                                std::snprintf(q, sizeof q, " [%x]=%g,%g,%g,%g", k,
                                              ok ? f[4 * k] : 0.0f, ok ? f[4 * k + 1] : 0.0f,
                                              ok ? f[4 * k + 2] : 0.0f, ok ? f[4 * k + 3] : 0.0f);
                                out += q;
                            }
                            wp_n++;
                            log("WPROBE f=%llu fs=%s idx=%d bind=%u addr=%llx size=%llu%s",
                                (unsigned long long)nx::g_frame.load(), s->hash.c_str(), b.nvn.index,
                                b.binding, (unsigned long long)r.address, (unsigned long long)r.size,
                                out.c_str());
                        }
                    }
                }
                info = buffer_of(cb, p, p ? std::min<uint64_t>(r.size, 0x10000) : 0, indexed ? 0x10000 : 0x1000);
                break;
            }
            case NvnSource::StorageBuffer: {
                const uint8_t* p;
                uint64_t size;
                bool written = storage(s, b, st, p, size);
                if (!written && s->stage != ShaderStage::Compute && written_overlaps(p, size)) written_count_bind();
                // At least 64 KB: Metal does not bound-check, and a shader writing past a small or missing
                // buffer overwrote the next data in the upload buffer (garbage everywhere after a compute).
                info = buffer_of(cb, p, size, 0x10000, written);
                break;
            }
            case NvnSource::DriverConstants: {
                if (const uint8_t* block = shared ? constants_block(s->stage, st) : nullptr) {
                    Upload u = dedup_upload(block, 0x1000, 0x1000, 256);
                    info = {u.buffer, u.offset, 0x1000};
                    break;
                }
                auto c0 = driver_constants(s->stage, st);
                info = buffer_of(cb, c0.data(), c0.size(), 16, false, false);
                break;
            }
            default: info = buffer_of(cb, nullptr, 0x1000, 16, false, false); break;
        }
        VkDescriptorType type = VkDescriptorType(b.type);
        if (b.set == 0 && b.binding < 64 && layout.dynamic >> b.binding & 1) {  // the offset goes with the bind
            d.dynamic |= 1ull << b.binding, d.dynamic_offset[b.binding] = uint32_t(info.offset);
            info.offset = 0, type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        }
        buffers.push_back(info);
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set_of(b.set);
        w.dstBinding = b.binding;
        w.descriptorCount = 1;
        w.descriptorType = type;
        w.pBufferInfo = &buffers.back();
        writes.push_back(w);
    }
    const DrawTextures& t = g_textures;
    for (size_t k = 0; k < t.bindings.size(); k++) {
        auto [s, b] = t.bindings[k];
        const ResolvedTexture r = k < t.resolved.size() ? t.resolved[k] : ResolvedTexture{};
        VkDescriptorImageInfo ii{};
        ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        // The image the view really belongs to (null: the 1x1 dummy, which lives in SHADER_READ_ONLY and stays
        // there). bind_sets corrects ii.imageLayout to this image's layout at bind time.
        GpuImage* sampled_image = nullptr;
        ii.imageView = r.texture ? sampled_view(cb, r.texture, b->image, &r.view, &ii.imageLayout, &sampled_image)
                                 : dummy_view(cb, b->image);
        ii.sampler = r.vk_sampler ? r.vk_sampler : sampler_for(r.sampler, r.shadow);
        // NX_TRACE_SHADOW=1: every set-2 write of a binding the shader declares as a DEPTH image, with the decision
        // that produced its sampler. This is the measurement VUID-vkCmdDrawIndexed-None-06479 needs: which binding,
        // what the guest's sampler asked for, what the resolved image was, and which view and sampler went out.
        static const bool trace_shadow = std::getenv("NX_TRACE_SHADOW") != nullptr;
        if (trace_shadow && b->image.depth) {
            static uint64_t n = 0;
            if (++n <= 40) {
                GpuImage* ti = r.texture ? image_of(r.texture) : nullptr;
                log("nvn: SET2 binding %u %s: decl depth 1, guest compare %u/%u -> shadow %d; texture %llx%s%s; "
                    "view %llx sampler %llx", b->binding, b->name.c_str(), r.sampler.compare_mode,
                    r.sampler.compare_func, int(r.shadow), (unsigned long long)r.texture,
                    ti ? " img " : " no image", ti ? (ti->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? "COLOUR" : "depth") : "",
                    (unsigned long long)ii.imageView, (unsigned long long)ii.sampler);
            }
        }
        images.push_back(ii);
        d.tex_writes.push_back({&images.back(), sampled_image});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set_of(2);
        w.dstBinding = b->binding;
        w.descriptorCount = 1;
        w.descriptorType = VkDescriptorType(b->type);
        w.pImageInfo = &images.back();
        writes.push_back(w);
    }
    for (auto [s, binding] : layout.bindings.images) {
        int st = api_stage(s->stage);
        const DescriptorBinding& b = *binding;
        uint64_t handle = b.nvn.source == NvnSource::ImageBinding && b.nvn.index >= 0 && b.nvn.index < 16
                              ? g_state.images[st][b.nvn.index]
                              : 0;
        uint64_t texture = 0;
        SamplerInfo si;
        ViewInfo view;
        if (handle) texture_for(handle & 0xFFFFF, texture, si, &view);
        VkDescriptorImageInfo ii{};
        ii.imageView = storage_view(cb, texture, b.image, texture ? &view : nullptr);
        ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        images.push_back(ii);
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set_of(3);
        w.dstBinding = b.binding;
        w.descriptorCount = 1;
        w.descriptorType = VkDescriptorType(b.type);
        w.pImageInfo = &images.back();
        writes.push_back(w);
    }
}

// A set with no binding in the layout is statically used by no shader, so nothing need be bound there: the runs of
// sets build_sets allocated are bound, in ascending order (each bind leaves the lower sets, bound with this same
// layout, undisturbed).
void bind_sets(VkCommandBuffer cb, VkPipelineBindPoint point, const ProgramLayout& layout) {
    CpuReplayScope cpu_scope(CpuReplayStage::DriverCommands);
    Descriptors& d = g_sets;
    // VUID-vkCmdDrawIndexed-imageLayout-00344. build_sets runs BEFORE begin_rendering (nvn_draw.cpp:595 then :633),
    // and sampled_view (nvn_pipeline.cpp:1109-1110) both transitions the image and decides what the descriptor will
    // declare. begin_rendering then moves the same image to GENERAL and latches rendered -- so a draw that BEGINS a
    // pass whose target it also samples left the descriptor declaring SHADER_READ_ONLY_OPTIMAL while the image was in
    // GENERAL. It fired exactly once, because every later draw of that pass already had rendered == true.
    // bind_sets is the first point that runs after begin_rendering (:792), so the true layout is knowable here: take
    // it from the image itself, and the descriptor and the tracker agree by construction. No transition is added and
    // nothing is silenced -- a genuinely wrong layout still reports, because this states what the image IS.
    // Before resolve_sets on purpose: the set cache keys on the declared layout (resolve_sets, :372-373), so a value
    // corrected afterwards would leave the cache keyed by the stale one.
    for (Descriptors::TexWrite& tw : d.tex_writes)
        if (tw.image && tw.info) tw.info->imageLayout = tw.image->layout;
    if (set_cache_on()) resolve_sets(layout);
    if (!d.writes.empty()) {
        CpuReplayScope detail_update(CpuReplayStage::DescriptorUpdate);
        p_vkUpdateDescriptorSets(vk_device(), uint32_t(d.writes.size()), d.writes.data(), 0, nullptr);
    }
    // Set 0's dynamic offsets, in binding order (every dynamic binding of the layout; one no stage wrote: 0).
    uint32_t offsets[64];
    uint32_t noff = 0;
    for (uint64_t m = layout.dynamic; m; m &= m - 1) {
        uint32_t b = uint32_t(__builtin_ctzll(m));
        offsets[noff++] = d.dynamic >> b & 1 ? d.dynamic_offset[b] : 0;
    }
    if (draw_slow(kSlowEmptySets)) {
        {
            CpuReplayScope detail_bind(CpuReplayStage::DescriptorBind);
            p_vkCmdBindDescriptorSets(cb, point, layout.layout, 0, 4, d.sets, noff, offsets);
        }
        return;
    }
    for (uint32_t k = 0; k < 4;) {
        if (!d.sets[k]) {
            k++, g_sets_skipped++;
            continue;
        }
        uint32_t n = 1;
        while (k + n < 4 && d.sets[k + n]) n++;
        {
            CpuReplayScope detail_bind(CpuReplayStage::DescriptorBind);
            p_vkCmdBindDescriptorSets(cb, point, layout.layout, k, n, d.sets + k, k == 0 ? noff : 0, offsets);
        }
        k += n;
    }
}

// Texture bindings of a program's stages and their handles, into g_textures. kNeedBreak: one needs a transfer or a
// layout change (so no render pass may be open while the sets are built); kSampledPending: one has a pending clear.
uint32_t gather_textures(const ProgramLayout& layout) {
    CpuReplayScope cpu_scope(CpuReplayStage::Resources);
    DrawTextures& t = g_textures;
    if (draw_slow(kSlowScratch))
        t = DrawTextures{};
    else
        t.bindings.clear();
    t.bindings = layout.bindings.textures;
    uint32_t out = layout.bindings.images.empty() ? 0 : kNeedBreak;  // storage images change layout
    t.handles.assign(t.bindings.size(), 0);
    t.resolved.assign(t.bindings.size(), ResolvedTexture{});
    const uint64_t submit_ns = submit_start_ns();
    for (size_t k = 0; k < t.bindings.size(); k++) {
        auto [s, b] = t.bindings[k];
        int st = api_stage(s->stage);
        uint64_t handle = 0;
        if (b->nvn.source == NvnSource::SamplerBinding && b->nvn.index >= 0 && b->nvn.index < 32)
            handle = g_state.textures[st][b->nvn.index];
        else if (b->nvn.source == NvnSource::HandleInUniform && b->nvn.bank >= 3) {
            const Range& r = g_state.uniforms[st][b->nvn.bank - 3];
            const uint8_t* p = r.address ? guest_bytes(r.address) : nullptr;
            if (p && uint64_t(b->nvn.word) * 4 + 4 <= r.size) handle = *reinterpret_cast<const uint32_t*>(p + b->nvn.word * 4);
        }
        t.handles[k] = handle;
        ResolvedTexture& r = t.resolved[k];
        uint64_t texture = 0;
        // A pool entry naming a texture that no longer exists samples the dummy, like no texture: it ended the
        // render pass at every draw (~1.4M times in a run, docs/nvn/DEBUG.md #34).
        HandleSlot* slot = handle_slot(handle);
        if (slot) {
            if (slot->object) texture = slot->texture, slot->object->last_sampled = submit_ns;
            r.sampler = slot->sampler, r.view = slot->view;
        } else {
            lookup_handle(handle, texture, r.sampler, &r.view);
            if (Texture* sampled = texture ? get<Texture>(texture) : nullptr)
                sampled->last_sampled = submit_ns;
            else
                texture = 0;
        }
        // A shader that declares a DEPTH image and issues OpImageSampleDref* needs a sampler with a compare op: the
        // texel the instruction returns IS the comparison's result, and Vulkan makes that a poison value without one.
        // So the flag stays what the shader declared, as it was before. Keying it on the guest sampler's
        // compare_mode instead (the Ryujinx rule) was measured and does NOT silence the layer: both flagged bindings
        // report compare mode 0, yet VUID-vkCmdDrawIndexed-None-06479 fires anyway, because the layer's rule is about
        // the VIEW the shader compares against -- the sampler never enters into it.
        r.shadow = b->image.depth;
        // What the layer actually requires: the image view being compared must be a format with
        // VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT. The guest leaves a colour texture in a slot its
        // shader declares as depth -- measured on the two flagged bindings, both resolve to a 4x4 R32_SFLOAT
        // (NVN format 0x0a) placeholder -- and no R32 format has that feature. Turning the comparison off is not an
        // option (it would make the Dref a poison value, above), so the binding takes the depth dummy instead:
        // D32_SFLOAT, cleared to 1, which is a legal comparison and a deterministic result. The decision is made from
        // the SHADER's declaration and the resolved image's aspect only, so it is the same on every draw.
        if (b->image.depth && texture) {
            GpuImage* img = image_of(texture);
            if (img && img->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                // NX_TRACE_SHADOW=1: the slots behind VUID-vkCmdDrawIndexed-None-06479, with what each decided. This
                // is the measurement v1's Q3 was missing: which handle, size, format and guest compare mode sit
                // behind the two flagged bindings.
                static const bool trace = std::getenv("NX_TRACE_SHADOW") != nullptr;
                if (trace) {
                    static uint64_t n = 0;
                    if (++n <= 32)
                        log("nvn: shadow binding %u %s: shader declares depth, colour image bound (handle %llx, "
                            "%ux%u format %d, NVN format %#x); guest sampler compare mode %u func %u; %s as the "
                            "R32 placeholder it is -> sampled as the depth dummy (D32_SFLOAT)",
                            b->binding, b->name.c_str(), (unsigned long long)handle, img->width, img->height,
                            int(img->format), img->nvn_format, r.sampler.compare_mode, r.sampler.compare_func,
                            img->rendered ? "rendered" : "uploaded");
                }
                texture = 0;
            }
        }
        if (slot) {  // the same for every draw: a cache key built per binding otherwise (nvn_sampler.cpp)
            VkSampler& vk = slot->vk_sampler[r.shadow ? 1 : 0];
            if (!vk) vk = sampler_for(slot->sampler, r.shadow);
            r.vk_sampler = vk;
        }
        r.texture = texture;
        GpuImage* img = nullptr; // PATCH-SAMPLED-IMAGE-REUSE: use the image checked just above.
        if (texture ? !sampled_ready_image(texture, img) : !dummy_ready(b->image)) out |= kNeedBreak;
        if (!texture) continue;
        // Sampling one of the open pass's targets (a depth buffer read back by the character lighting) needs what
        // was rendered stored first: a fresh pass. SetRenderTargets used to end every pass, which did this by chance
        // (docs/nvn/DEBUG.md #35). Only when a draw of this pass wrote it (pass_wrote, nvn_draw.cpp).
        if (pass_wrote(img)) out |= kNeedBreak;
        if (clears_pending_image(img)) out |= kNeedBreak | kSampledPending;
    }
    return out;
}

// Missing attributes use the constant (0,0,0,1), not an all-zero vec4. In particular,
// Octo's expression mesh uses the missing input's W for opacity. Keep the existing
// 64-byte footprint and stride-zero binding; dedup may share these immutable bytes.
Upload zero_stream() {
    static const float defaults[16] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (!draw_slow(kSlowUploads)) return dedup_upload(reinterpret_cast<const uint8_t*>(defaults), sizeof defaults, sizeof defaults, 16);
    Upload z = upload_alloc(sizeof defaults, 16);
    std::memcpy(z.ptr, defaults, sizeof defaults);
    return z;
}

// draw_inputs (nvn_written.cpp) with the indices shared: a mesh drawn in several passes of a submit (depth, shadows,
// colour) had its index buffer copied each time. Guest bytes, like the vertex streams, so dedup's rule holds; 8-bit
// indices are widened per draw as before.
bool draw_inputs_shared(VkCommandBuffer cb, const ShaderInfo* vs, bool indexed, const Cmd& c, DrawInputs& in) {
    CpuReplayScope cpu_scope(CpuReplayStage::VertexIndex);
    if (!indexed || draw_slow(kSlowUploads) || vk_index_type(c.mask) == VK_INDEX_TYPE_UINT8_EXT)
        return draw_inputs(cb, vs, indexed, c, in);
    draw_inputs(cb, vs, false, c, in);  // the vertex streams
    const uint8_t* p = guest_bytes(c.a[0]);
    if (!p) return false;
    in.index_type = vk_index_type(c.mask);
    uint64_t bytes = uint64_t(uint32_t(c.i[0])) * index_size(c.mask);
    if (!written_read(cb, p, bytes, bytes, index_size(c.mask), in.index)) in.index = dedup_upload(p, bytes, bytes, 16);
    return true;
}

void sets_begin_submit() {
    handles_reset();
    g_set_generation++, g_set_used = 0, g_set_arena.clear();
    g_support_used = g_constants_used = 0;
    g_constants_last[0] = g_constants_last[1] = kBlocks;
}

void sets_log() {
    if (g_handle_hits + g_handle_misses + g_sets_skipped)
        log("nvn: texture handles: %llu from the submit's cache, %llu looked up; %llu empty descriptor sets skipped",
            (unsigned long long)g_handle_hits, (unsigned long long)g_handle_misses, (unsigned long long)g_sets_skipped);
    if (g_set_hits + g_set_misses)
        log("nvn: descriptor sets: %llu reused from the submit's cache, %llu made", (unsigned long long)g_set_hits,
            (unsigned long long)g_set_misses);
    if (g_handle_uncached) log("nvn: texture handles: %llu new-key lookups used the uncached path at the fixed table limit",
        (unsigned long long)g_handle_uncached);
    g_handle_uncached = 0;
    g_handle_hits = g_handle_misses = g_sets_skipped = g_set_hits = g_set_misses = 0;
}

}  // namespace nx::nvn::replay
