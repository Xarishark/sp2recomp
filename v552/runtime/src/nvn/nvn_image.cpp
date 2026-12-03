#include "cpu_replay_profile.h"
#include "nvn_descriptor_trace.h"
// The VkImage behind an NVN texture, and its layout transitions (split from nvn_vk.cpp). Under the GPU lock.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>

#include "nvn_vk.h"
#include "image_memory_cache.h"

namespace nx::nvn {

using namespace nx::vk;


// PATCH-IMAGE-MEMORY-CACHE: empty memory only, never image contents.
static ImageMemoryCache& image_memory_cache() {
#ifdef _WIN32
    static ImageMemoryCache cache(std::getenv("NX_IMAGE_MEMORY_CACHE") &&
        std::getenv("NX_IMAGE_MEMORY_CACHE")[0] == '0' ? 0 : (128ull << 20), 128);
#else
    static ImageMemoryCache cache(0, 0);
#endif
    return cache;
}
void release_image_memory(VkDeviceMemory memory) { image_memory_cache().retire(memory); }
void discard_image_memory(VkDeviceMemory memory) { image_memory_cache().discard(memory); }
VkResult allocate_image_memory(const VkMemoryAllocateInfo& info, VkDeviceMemory* memory) {
    return image_memory_cache().allocate(info, memory);
}

// PATCH-IMGSTATS: live image bytes by host VkFormat, for the 60-frame memory report.
namespace {
std::mutex g_imgstats_mu;
std::map<uint32_t, std::pair<uint64_t, uint64_t>> g_imgstats;  // VkFormat -> (count, bytes)
}  // namespace
void image_stats_add(uint32_t fmt, uint64_t bytes) {
    std::lock_guard lk(g_imgstats_mu);
    auto& e = g_imgstats[fmt];
    e.first++, e.second += bytes;
}
void image_stats_sub(uint32_t fmt, uint64_t bytes) {
    std::lock_guard lk(g_imgstats_mu);
    auto it = g_imgstats.find(fmt);
    if (it == g_imgstats.end()) return;
    if (it->second.first) it->second.first--;
    it->second.second = it->second.second > bytes ? it->second.second - bytes : 0;
}
void image_stats_log() {
    std::lock_guard lk(g_imgstats_mu);
    std::string s;
    for (auto& [fmt, e] : g_imgstats) {
        if (!e.first) continue;
        char b[64];
        std::snprintf(b, sizeof b, " %u:%llu/%.1fMB", fmt, (unsigned long long)e.first,
                      double(e.second) / 1048576.0);
        s += b;
    }
    log("nvn/vk: image bytes by NVN format (count/MB):%s", s.c_str());
}

namespace {

bool check(VkResult r, const char* what) {  // as nvn_vk.cpp's
    if (r >= 0) return true;
    log("nvn/vk: %s failed (%d)", what, int(r));
    if (r == VK_ERROR_DEVICE_LOST) gpu_hung(what);
    return false;
}

// Whether the device can make this image. An unsupported format or usage is undefined behaviour in vkCreateImage:
// NVIDIA's driver divided by zero on one (WINDOWS-PLAN.md). Usages the device refuses (storage, attachment) are
// dropped first; a format it cannot make at all is logged once and the texture gets no image (the dummy).
bool image_supported(VkImageCreateInfo& ci, uint32_t nvn_format) {
    auto ok = [&] {
        VkImageFormatProperties p{};
        return p_vkGetPhysicalDeviceImageFormatProperties(vk_physical(), ci.format, ci.imageType, ci.tiling, ci.usage,
                                                          ci.flags, &p) == VK_SUCCESS &&
               ci.mipLevels <= p.maxMipLevels && ci.arrayLayers <= p.maxArrayLayers &&
               ci.extent.width <= p.maxExtent.width && ci.extent.height <= p.maxExtent.height &&
               ci.extent.depth <= p.maxExtent.depth;
    };
    if (ok()) return true;
    static std::map<std::pair<uint32_t, uint32_t>, bool> logged;
    const VkImageUsageFlags wanted = ci.usage;
    for (VkImageUsageFlags drop : {VkImageUsageFlags(VK_IMAGE_USAGE_STORAGE_BIT),
                                   VkImageUsageFlags(VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)}) {
        ci.usage = wanted & ~drop;
        if (ok()) {
            if (!logged[{nvn_format, ci.usage}]) {
                logged[{nvn_format, ci.usage}] = true;
                log("nvn/vk: format %#x (Vulkan %d): usage %#x not supported, made with %#x", nvn_format,
                    int(ci.format), wanted, ci.usage);
            }
            return true;
        }
    }
    ci.usage = wanted;
    if (!logged[{nvn_format, 0}]) {
        logged[{nvn_format, 0}] = true;
        log("nvn/vk: format %#x (Vulkan %d) %ux%ux%u, %u levels, %u layers, type %d, flags %#x: not supported by this "
            "GPU, texture left without an image",
            nvn_format, int(ci.format), ci.extent.width, ci.extent.height, ci.extent.depth, ci.mipLevels,
            ci.arrayLayers, int(ci.imageType), ci.flags);
    }
    return false;
}

}  // namespace

// A real block-compressed image (BC/ASTC/ETC2). Vulkan forbids one as a colour or depth attachment, and the real
// driver would not have accepted it either: the game passes a packaged probe cubemap (BC3) as a render target for its
// mip chain. llvmpipe, handed a DXT5 colour buffer, builds a colour store whose channels are 0 bits wide
// (<4 x i0> loads and stores), and LLVM's InstCombine divides by that width: SIGFPE in the JIT at the first draw.
// The port treats such a slot as image-less (a discarded dummy attachment), so the image keeps its uploaded contents.
bool compressed_image(const GpuImage& img) {
    uint32_t bw = 1, bh = 1, bytes = 4;
    format_block(img.nvn_format, bw, bh, bytes);
    return (bw > 1 || bh > 1) && !bc_host_decode(img.nvn_format);  // a host-decoded BC image is plain RGBA8
}

// The VkImage behind an NVN texture, made on first use. NVN texture targets (GL order): 0 1D, 1 2D, 2 3D, 3 1D array,
// 4 2D array, 5 2D multisample, 6 2D multisample array, 7 rectangle, 8 cube map, 9 cube map array, 10 buffer.
// Arrays and cube maps keep their layer count in the builder's depth.
// Live textures over the same storage share one image: the game renders through one NVNtexture and samples the same
// memory through another (UI capture and blur chains, agl filters). With an image per object the sampled one was a
// stale upload of guest memory: no blur behind the menus, missing UI masks (docs/nvn/DEBUG.md #36).
struct StorageKey {
    uint64_t memory = 0;
    uint32_t format = 0, width = 0, height = 0, depth = 0, levels = 0, target = 0, samples = 0, swizzle = 0;
    bool operator<(const StorageKey& o) const {
        return std::tie(memory, format, width, height, depth, levels, target, samples, swizzle) <
               std::tie(o.memory, o.format, o.width, o.height, o.depth, o.levels, o.target, o.samples, o.swizzle);
    }
};
std::map<StorageKey, std::weak_ptr<GpuImage>> g_live_images;

// PATCH-IMAGE-STORAGE-LOOKUP: StorageKey orders memory first. Avoid visiting every
// historical resolution and every expired weak entry for a single storage lookup.
static auto images_at_memory(uint64_t memory) {
    auto first = g_live_images.lower_bound(StorageKey{memory});
    auto last = memory == UINT64_MAX ? g_live_images.end() : g_live_images.lower_bound(StorageKey{memory + 1});
    return std::pair{first, last};
}
// PATCH-MEMORY-ACCOUNTING
std::atomic<uint64_t> g_image_live_bytes{0};
std::atomic<uint64_t> g_image_live_count{0};

namespace {

using TargetKey = std::tuple<uint64_t, uint32_t, uint32_t, uint32_t, uint32_t>;
struct Target {
    std::unique_ptr<Texture> texture;
    uint32_t width = 0, height = 0, depth = 0;
    uint64_t used = 0;
};
static auto& synthetic_targets() { static std::map<TargetKey, Target> seen; return seen; }
struct HeldImage { std::shared_ptr<GpuImage> image; uint64_t used = 0; };
static auto& descriptor_images() { static std::map<StorageKey, HeldImage> held; return held; }
static uint64_t g_image_residency_epoch = 0;
// Descriptor-copy fields are fixed after publication except the pool swizzle.
// Repeated calls for that descriptor need no reconstructed storage key. Entries
// borrow the same map nodes as before and are cleared before every erase.
struct HeldHit { StorageKey key{}; HeldImage* entry = nullptr; uint64_t guest = 0; const Texture* texture = nullptr; };
static auto& descriptor_hits() { static std::array<HeldHit, 512> hits{}; return hits; }
static void clear_descriptor_hits() {
    for (auto& hit : descriptor_hits()) hit.entry = nullptr;
    descriptor_cache_trace_reset(g_frame.load(std::memory_order_relaxed));
}

// PATCH-DEPTH-DESC-EMBEDDED: a copied descriptor of a depth/stencil target whose named texture is gone or has
// become a colour target (a depth buffer re-initialized as RGBA8 over the same memory).  The copy's own fields
// still say what the target was: at Inkopolis Square the depth slot 6a00fff968 is such a copy (NVN 0x34 = D32
// 1280x720, one level, one sample) naming a texture that now holds an 0x25 RGBA8 colour image, so the world
// pass ran with no depth attachment at all.  A synthetic texture per target the copies describe, kept like the
// dummy attachments (a dynamic-resolution target re-copies its descriptor every frame).
Texture* synthetic_target(uint64_t guest) {
    static const bool on = std::getenv("NX_NO_DEPTH_DESC_EMBEDDED") == nullptr;  // bisecting
    if (!on) return nullptr;
    DescriptorFields f;
    if (!texture_descriptor_fields(guest, f)) return nullptr;
    if (format_aspect(f.format) == 0) return nullptr;  // a colour copy: the texture it names is the answer
    if (uint64_t named = texture_descriptor_ref(guest))
        if (Texture* nt = get<Texture>(named))
            if (format_aspect(nt->format) != 0) return nullptr;  // it still is the depth target: no copy needed
    // One texture per storage the copies describe, not per copy address or per size: a dynamic-resolution target
    // re-copies its descriptor every frame, at whatever size this frame renders (640x360 to 1920x1080 over the
    // same memory).  The image is made at the largest size seen and a smaller pass area is just a smaller
    // renderArea, so the size is not part of the key: a texture per size would leak an image every frame.
    // The memory is the key image_of itself uses, so a real texture at the same storage joins the same image.
    // A bound, not a policy: the game names every storage it renders through, and the plaza's dynamic-resolution
    // buffers walk through a fresh backing per resolution step (54 memories for 6a00fff968 alone within 600 frames,
    // 960x540 to 1920x1080), so the lived-in set is dozens and the old fixed cap of 64 was reached within 600 frames.
    // A new storage past the bound drops the least recently used entry, remade when it is named again: refusing the
    // new one instead left the depth slot resolving to the colour texture it names, and the world pass ran with no
    // depth attachment at all from frame ~36000 (a frozen composite: HUD only, every draw still replayed).
    static const uint64_t cap = [] {
        const char* e = std::getenv("NX_DEPTH_DESC_CACHE");  // bisecting
        return e ? std::strtoull(e, nullptr, 10) : uint64_t(256);
    }();
    const TargetKey key{f.memory, f.format, f.target, f.levels, f.samples};
    auto& seen = synthetic_targets();  // identical ownership and LRU policy, also visible to diagnostics
    static uint64_t clock = 0;
    ++clock;
    auto make = [&] {
        auto t = std::make_unique<Texture>();
        t->memory = f.memory, t->format = f.format, t->target = f.target;
        t->width = f.width, t->height = f.height, t->depth = f.depth;
        t->levels = f.levels, t->samples = f.samples;
        for (int k = 0; k < 4; k++) t->swizzle[k] = uint8_t(std::min<uint32_t>((f.swizzle >> (8 * k)) & 0xFF, 5));
        log("nvn: copied target %llx names a texture that is no depth target: its own fields say memory %llx "
            "format %#x target %u %ux%u d%u levels %u samples %u",
            (unsigned long long)guest, (unsigned long long)f.memory, f.format, f.target, f.width, f.height, f.depth,
            f.levels, f.samples);
        Target& g = seen[key];
        g.texture = std::move(t);
        g.width = f.width, g.height = f.height, g.depth = f.depth;
        g.used = clock;
        const std::size_t now = seen.size();
        if (now >= 64 && (now & (now - 1)) == 0) log("nvn: copied-target cache: %zu entries", now);
        return &g;
    };
    auto it = seen.find(key);
    if (it == seen.end()) {
        if (uint64_t(seen.size()) >= cap) {
            auto oldest = seen.begin();
            for (auto i = seen.begin(); i != seen.end(); ++i)
                if (i->second.used < oldest->second.used) oldest = i;
            static uint64_t dropped = 0;
            if (++dropped % 1000 == 1)
                log("nvn: copied-target cache full (%llu), dropped the least recently used storage (this is the %llu "
                    "time)", (unsigned long long)cap, (unsigned long long)dropped);
            seen.erase(oldest);
        }
        return make()->texture.get();
    }
    Target& g = it->second;
    g.used = clock;
    if (f.width <= g.width && f.height <= g.height && f.depth <= std::max(1u, g.depth))
        return g.texture.get();
    // A larger frame of a dynamic-resolution target: the image is remade for it (the small one is stale storage).
    return make()->texture.get();
}

}  // namespace

static GpuImage* image_of_impl(uint64_t guest) {
    Texture* t = get<Texture>(guest);
    if (!t) t = synthetic_target(guest);  // PATCH-DEPTH-DESC-EMBEDDED
    if (!t) {
        // A copy of a texture's descriptor (agl::DrawContext holds its render targets that way): use the texture the
        // descriptor names. The real driver reads the descriptor's fields; this port wrote its own (nvn_objects.cpp).
        uint64_t named = texture_descriptor_ref(guest);
        if (named && named != guest) return image_of(named);
        return nullptr;
    }
    // A pool snapshot has the memory and shape of the texture as registered, but no image of its own. When sampled,
    // image_of made one: a fresh, never-rendered image that ensure_contents clears (the RT-flag rule) and that was
    // then kept for the rest of the session by the short-circuit below. At Inkopolis Square the blur (7996e5d2) reads
    // a full-resolution target through such a copy, so it sampled that black stand-in every frame while the live
    // texture of the same storage held the frame. A snapshot with no image, or with one the GPU never wrote, takes
    // the live image of its storage instead. NX_NO_SNAPSHOT_SHARE=1: the old behaviour (bisecting).
    static const bool share_snapshot = std::getenv("NX_NO_SNAPSHOT_SHARE") == nullptr;
    const bool snapshot = guest >= kSnapshot && !t->descriptor_copy;
    GpuImage* own = t->image.get();
    if (own && !(share_snapshot && snapshot && !own->rendered)) return own;
    uint32_t swizzle = uint32_t(t->swizzle[0]) | uint32_t(t->swizzle[1]) << 8 | uint32_t(t->swizzle[2]) << 16 |
                  uint32_t(t->swizzle[3]) << 24;
    // Swizzles apply when sampling (sampled_view, #44): neither the key's nor a pool view's keeps textures from sharing.
    // With them, the shadow map and the UI's text strips were sampled as stale uploads (#46). Env: bisecting.
    static const bool key_swizzle = std::getenv("NX_KEY_SWIZZLE") != nullptr;
    if (!key_swizzle) swizzle = 0;
    StorageKey key{t->memory, t->format, t->width, t->height, t->depth, t->levels, t->target, t->samples, swizzle};
    // NX_TRACE_SNAPIMG=1: whether a snapshot of the full-resolution colour target finds a live rendered image of
    // its storage. A copy that never finds one keeps the stand-in image made when it was first sampled, which the
    // RT-flag rule clears to black (the Inkopolis Square blur). Atomic and bounded: image_of runs on every replay.
    // NX_TRACE_SNAPIMG_FROM/TO: only in that presented-frame window (default: the whole run). A plain line budget
    // spends itself on the boot frames and shows nothing at the plaza.
    static const bool trace_snapimg = std::getenv("NX_TRACE_SNAPIMG") != nullptr;
    static const int64_t trace_from = std::getenv("NX_TRACE_SNAPIMG_FROM") ? std::atoll(std::getenv("NX_TRACE_SNAPIMG_FROM")) : -1;
    static const int64_t trace_to = std::getenv("NX_TRACE_SNAPIMG_TO") ? std::atoll(std::getenv("NX_TRACE_SNAPIMG_TO")) : -1;
    const int64_t frame_now = int64_t(nx::g_frame.load());
    const bool in_window = (trace_from < 0 || frame_now >= trace_from) && (trace_to < 0 || frame_now <= trace_to);
    static std::atomic<uint64_t> snap_events{0};
    if (trace_snapimg && in_window && snapshot && (!own || !own->rendered) && key.format == 0x25 && key.width == 1920 &&
        key.height == 1080 && snap_events.fetch_add(1, std::memory_order_relaxed) < 400) {
        auto it = g_live_images.find(key);
        std::shared_ptr<GpuImage> live = it == g_live_images.end() ? nullptr : it->second.lock();
        log("nvn: snap %llx key mem %llx f%x %ux%ux%u L%u t%u s%u own %d matched %d live %d rendered %d",
            (unsigned long long)guest, (unsigned long long)key.memory, key.format, key.width, key.height, key.depth,
            key.levels, key.target, key.samples, own ? 1 : 0, it != g_live_images.end() ? 1 : 0, live ? 1 : 0,
            live && live->rendered ? 1 : 0);
        // The same storage at ANY size: Splatoon 2 renders at a dynamic resolution (render_scale in the support
        // buffer), so the image actually rendered over this memory need not have the size the descriptor declares.
        int shown = 0;
        for (auto& e : g_live_images)
            if (e.first.memory == key.memory && shown < 8) {
                auto w = e.second.lock();
                log("nvn: snap %llx   same mem f%x %ux%u L%u t%u s%u swz %x rendered %d alive %d",
                    (unsigned long long)guest, e.first.format, e.first.width, e.first.height, e.first.levels,
                    e.first.target, e.first.samples, e.first.swizzle, w && w->rendered ? 1 : 0, w ? 1 : 0);
                shown++;
            }
        // Where the frame's full-resolution colour lives right now: any rendered image at full width, any format.
        // The blur declares f25 at 1920x1080 while the scene is drawn into f3d, so the source it can actually read
        // need not be f25; this says whether any rendered full-resolution image exists at that moment at all.
        int elsewhere = 0;
        for (auto& e : g_live_images)
            if (e.first.width >= 1280 && elsewhere < 10) {
                auto w = e.second.lock();
                if (!w || !w->rendered) continue;
                log("nvn: snap %llx   rendered full-width f%x at mem %llx %ux%u L%u t%u",
                    (unsigned long long)guest, e.first.format, (unsigned long long)e.first.memory, e.first.width,
                    e.first.height, e.first.levels, e.first.target);
                elsewhere++;
            }
    }
    // NX_TRACE_SNAP_HANDLE=<hex>: that one guest handle, every time it is resolved (no frame window, no shape filter,
    // 200 lines). The plaza blur's snapshot is the one thing no census has ever shown: a plain budget is spent on
    // other copies first, so it needs to be watched by name.
    static const uint64_t trace_handle = [] {
        const char* e = std::getenv("NX_TRACE_SNAP_HANDLE");
        return e ? std::strtoull(e, nullptr, 16) : 0ull;
    }();
    if (trace_handle && guest == trace_handle) {
        static std::atomic<uint64_t> handle_events{0};
        if (handle_events.fetch_add(1, std::memory_order_relaxed) < 200) {
            auto it = g_live_images.find(key);
            std::shared_ptr<GpuImage> live = it == g_live_images.end() ? nullptr : it->second.lock();
            int same_memory = 0, rendered_over_memory = 0;
            for (auto& e : g_live_images)
                if (e.first.memory == key.memory) {
                    same_memory++;
                    auto w = e.second.lock();
                    if (w && w->rendered) rendered_over_memory++;
                }
            log("nvn: hsnap f=%llu %llx mem %llx key f%x %ux%ux%u L%u t%u s%u swz %x | own %d rendered %d | matched %d "
                "live %d rendered %d | over memory: %d keys, %d rendered",
                (unsigned long long)frame_now, (unsigned long long)guest, (unsigned long long)key.memory, key.format,
                key.width, key.height, key.depth, key.levels, key.target, key.samples, key.swizzle, own ? 1 : 0,
                own && own->rendered ? 1 : 0, it != g_live_images.end() ? 1 : 0, live ? 1 : 0,
                live && live->rendered ? 1 : 0, same_memory, rendered_over_memory);
        }
    }
    static const bool share = std::getenv("NX_NO_IMAGE_SHARE") == nullptr;  // bisecting
    // An R8 image widened for alpha-from-red keeps its own.
    static const bool old_rule = std::getenv("NX_SHARE_NO_POOL_SWIZZLE") != nullptr;  // bisecting
    bool widened = t->format == 0x1 && t->pool_swizzle == 0x02010101u;
    if (share && t->memory && (old_rule ? t->pool_swizzle == 0 : !widened))
        if (auto it = g_live_images.find(key); it != g_live_images.end())
            if (auto shared = it->second.lock(); shared && (shared->image || shared->disk_backing) && !shared->alpha_from_r) {
                static uint64_t shares = 0;
                if (++shares % 1000 == 1) log("nvn/vk: %llu textures shared an image with another", (unsigned long long)shares);
                t->image = shared;
                return shared.get();
            }
    // NX_SNAPSHOT_ANY_FORMAT=1 (bisecting): a snapshot that names a format no live image has, over storage that IS
    // rendered under another format (Splatoon 2 renders A2B10G10R10 and samples the same memory as RGBA8: at
    // Inkopolis Square the blur reads the frame it was just drawn on). Adopting that image gives it real content
    // instead of the cleared stand-in. The declared format stays in the texture: views use it.
    static const bool any_format = std::getenv("NX_SNAPSHOT_ANY_FORMAT") != nullptr;
    if (any_format && snapshot && t->memory && (!own || !own->rendered)) {
        auto [first, last] = images_at_memory(t->memory); // PATCH-IMAGE-STORAGE-LOOKUP
        for (auto it = first; it != last; ++it) {
            auto& e = *it;
            const StorageKey& k = e.first;
            if (k.memory != t->memory || k.width != t->width || k.height != t->height || k.target != t->target) continue;
            std::shared_ptr<GpuImage> live = e.second.lock();
            if (!live || !live->rendered) continue;
            static std::atomic<uint64_t> adopted{0};
            if ((trace_from < 0 || frame_now >= trace_from) && (trace_to < 0 || frame_now <= trace_to) &&
                adopted.fetch_add(1) < 400)
                log("nvn: snap %llx takes the rendered image of its storage (declared f%x, stored f%x %ux%u)",
                    (unsigned long long)guest, t->format, k.format, k.width, k.height);
            t->image = live;
            return live.get();
        }
    }
    // PATCH-SNAPSHOT-SHARE-MEM: a pool snapshot whose storage the GPU renders under another shape. Splatoon 2's
    // dynamic resolution renders the frame 960x540 f3f into the storage the plaza blur's descriptor copy declares as
    // 1920x1080 f25: the exact-key share above misses on width/height/format, and the copy's own image is an upload
    // of guest memory the GPU wrote (rt 0, up 1: stale), so the mask-6 blur wiped G and B from the frame and the
    // plaza rendered pure red. A rendered image at the same memory is the content the descriptor names, whatever its
    // declared shape (views use the texture's format; sampling is normalized). The freshest rendered image wins: an
    // image the GPU never wrote must not stand in for storage it does not hold. NX_NO_SNAPSHOT_SHARE_MEM=1: as before.
    static const bool share_mem = std::getenv("NX_NO_SNAPSHOT_SHARE_MEM") == nullptr;
    if (share_mem && share && snapshot && t->memory && !widened && (!own || !own->rendered)) {
        std::shared_ptr<GpuImage> best;
        auto [first, last] = images_at_memory(t->memory); // PATCH-IMAGE-STORAGE-LOOKUP
        for (auto it = first; it != last; ++it) {
            auto& e = *it;
            if (e.first.memory != t->memory) continue;
            std::shared_ptr<GpuImage> live = e.second.lock();
            if (!live || (!live->image && !live->disk_backing) || !live->rendered) continue;
            if (!best || live->rendered_at > best->rendered_at) best = live;
        }
        if (best) {
            static const uint64_t adopt_cap = std::getenv("NX_KEEP_LOG_ALL") ? 100000 : 40;
            static std::atomic<uint64_t> adopted_mem{0};
            if (adopted_mem.fetch_add(1, std::memory_order_relaxed) < adopt_cap)
                log("nvn: snap %llx takes the rendered image of its storage (declared f%x %ux%u, stored f%x %ux%u "
                    "rendered at %llu)", (unsigned long long)guest, t->format, t->width, t->height, best->nvn_format,
                    best->width, best->height, (unsigned long long)best->rendered_at);
            t->image = best;
            return best.get();
        }
    }
    if (own) return own;  // the share missed: the copy keeps the image it already had
    if ((t->image = reuse_image(*t))) return t->image.get();
    auto img = std::make_shared<GpuImage>();
    img->format = bc_host_decode(t->format) ? bc_decoded_format(t->format) : vk_format(t->format);  // nvn_bc.cpp
    img->nvn_format = t->format;
    if (t->format == 0x1 && t->pool_swizzle == 0x02010101u) {
        img->format = VK_FORMAT_R8G8B8A8_UNORM;
        img->alpha_from_r = true;
    }
    uint32_t aspect = format_aspect(t->format);
    img->aspect = aspect == 0 ? VK_IMAGE_ASPECT_COLOR_BIT
                  : aspect == 1 ? VK_IMAGE_ASPECT_DEPTH_BIT
                  : aspect == 2 ? VK_IMAGE_ASPECT_STENCIL_BIT
                                : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    bool one_d = vk_1d_images() && (t->target == 0 || t->target == 3);  // else 2D images of height 1 (G8)
    img->width = std::max(1u, t->width);
    img->height = (t->target == 0 || t->target == 3) && !one_d ? 1u : std::max(1u, t->height);
    img->levels = std::max(1u, t->levels);
    uint32_t depth = std::max(1u, t->target == 3 && !one_d && t->depth <= 1 ? t->height : t->depth);  // GL-style layers
    bool is3d = t->target == 2, cube = t->target == 8 || t->target == 9;
    bool array = t->target == 3 || t->target == 4 || t->target == 6 || t->target == 9;
    img->layers = is3d ? 1 : (array || cube) ? depth : 1;
    img->depth = is3d ? depth : 1;
    if (cube && img->layers < 6) img->layers = 6;
    // NVN takes more levels than the size allows (a 1x1 texture with 5), Metal aborts on it (DEBUG.md #27).
    uint32_t largest = std::max({img->width, img->height, img->depth}), fit = 1;
    while (largest >>= 1) fit++;
    img->levels = std::min(img->levels, fit);
    img->view_type = is3d             ? VK_IMAGE_VIEW_TYPE_3D
                     : t->target == 9 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                     : cube           ? VK_IMAGE_VIEW_TYPE_CUBE
                     : one_d          ? (t->target == 0 ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_1D_ARRAY)
                     : array          ? VK_IMAGE_VIEW_TYPE_2D_ARRAY  // 1D array (G8), 2D array, 2D MS array
                                      : VK_IMAGE_VIEW_TYPE_2D;
    if (img->format == VK_FORMAT_UNDEFINED) {
        log("nvn/vk: texture %llx has format %#x with no Vulkan equivalent", (unsigned long long)guest, t->format);
        img->format = VK_FORMAT_R8G8B8A8_UNORM;
        img->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        aspect = 0;
    }
    bool compressed = false;
    {
        uint32_t bw = 1, bh = 1, bytes = 4;
        format_block(t->format, bw, bh, bytes);
        compressed = bw > 1 || bh > 1;
    }
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    // 3D textures are rendered one slice at a time (a colour-grading LUT): 2D views of a slice need this flag
    // (Metal otherwise refuses a 2D view of a 3D texture).
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : is3d ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0;
    // Colour images may be viewed in another format of the same size (an sRGB view of RGBA8, docs/nvn/DEBUG.md #29).
    // With ubwc_flags (Android): only where a view can differ, and with the list of those formats, as Adreno keeps
    // its framebuffer compression (UBWC) on an image whose views are listed; MUTABLE_FORMAT alone turns it off
    // (docs/nvn/android-perf/PHASE4.md G1a). In every run the only reinterpretation was RGBA8 viewed as sRGB.
    VkFormat listed[2] = {};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    img->mutable_format = aspect == 0 && !img->alpha_from_r;
    if (img->mutable_format && ubwc_flags()) {
        auto pair = [&](VkFormat a, VkFormat b) {
            if (img->format != a && img->format != b) return false;
            listed[0] = a, listed[1] = b;
            return true;
        };
        if (pair(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB) ||
            pair(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB)) {
            list.viewFormatCount = 2, list.pViewFormats = listed;
            ci.pNext = &list;
        } else {
            img->mutable_format = compressed;  // block formats: no UBWC to keep, views of the sRGB variant as before
        }
    }
    if (img->mutable_format) ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ci.imageType = is3d ? VK_IMAGE_TYPE_3D : one_d ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    ci.format = img->format;
    ci.extent = {img->width, ci.imageType == VK_IMAGE_TYPE_1D ? 1 : img->height, is3d ? depth : 1};
    ci.mipLevels = img->levels;
    ci.arrayLayers = img->layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!compressed) ci.usage |= aspect ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    {
        VkFormatProperties fp{};
        p_vkGetPhysicalDeviceFormatProperties(vk_physical(), ci.format, &fp);
        img->storage = !compressed && !aspect && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
        if (img->storage) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // The GPU BC encoder writes one integer texel per compressed block. Keep that attachment and the sampled
    // compressed texture in the same image; uploading the CPU pool instead would replace its GPU-written blocks.
    if (compressed_format(img->format) && ci.imageType == VK_IMAGE_TYPE_2D) {
        VkImageCreateInfo blocks = ci;
        blocks.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT |
                        VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        blocks.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageFormatProperties properties{};
        if (p_vkGetPhysicalDeviceImageFormatProperties(vk_physical(), blocks.format, blocks.imageType, blocks.tiling,
                                                       blocks.usage, blocks.flags, &properties) == VK_SUCCESS)
            ci = blocks;
    }
    if (!image_supported(ci, t->format)) return nullptr;
    img->block_renderable = (ci.flags & VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT) &&
                            (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (!ci.pNext && !ci.queueFamilyIndexCount) img->paging_create = ci;
    if (!check(p_vkCreateImage(vk_device(), &ci, nullptr, &img->image), "vkCreateImage")) return nullptr;
    VkMemoryRequirements req{};
    p_vkGetImageMemoryRequirements(vk_device(), img->image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    // PATCH-IMG-ALLOC-FAIL: a failed allocation used to leave the VkImage behind; the game retries the
    // same texture every frame, and those leaked images (5517 in one run) filled system memory.
    VkResult ar = allocate_image_memory(ai, &img->memory);
    if (ar != VK_SUCCESS && ar != VK_ERROR_DEVICE_LOST) {
        // PATCH-ALLOC-FREE-FIRST: the boot ramp of a scene load strands a few GB of images that are only waiting for
        // their submit to retire, and the allocation the game needs right now failed for want of them. Everything the
        // GPU is done with is reclaimed first, then the same allocation is tried once more. `image_of` already runs
        // under the GPU lock, and free_retired_images only takes the graveyard lock, so no order is inverted.
        free_retired_images(frame_completed());
        ar = allocate_image_memory(ai, &img->memory);
    }
    if (ar != VK_SUCCESS) {
        p_vkDestroyImage(vk_device(), img->image, nullptr);
        img->image = VK_NULL_HANDLE;
        static uint64_t fails = 0;
        if (++fails == 1 || fails % 1000 == 0)
            log("nvn/vk: vkAllocateMemory failed (%d) for %ux%u (%llu MB requested), %llu failures so far",
                int(ar), img->width, img->height, (unsigned long long)(req.size >> 20),
                (unsigned long long)fails);
        if (ar == VK_ERROR_DEVICE_LOST) gpu_hung("vkAllocateMemory");
        return nullptr;
    }
    p_vkBindImageMemory(vk_device(), img->image, img->memory, 0);
    img->bytes = req.size;  // PATCH-MEMORY-ACCOUNTING
    image_stats_add(t->format, req.size);  // PATCH-IMGSTATS
    g_image_live_bytes += req.size, g_image_live_count++;
    constexpr VkComponentSwizzle kSwizzle[] = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R,
                                               VK_COMPONENT_SWIZZLE_G,    VK_COMPONENT_SWIZZLE_B,   VK_COMPONENT_SWIZZLE_A};
    img->swizzle = {kSwizzle[t->swizzle[0]], kSwizzle[t->swizzle[1]], kSwizzle[t->swizzle[2]], kSwizzle[t->swizzle[3]]};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img->image;
    vi.viewType = img->view_type;
    vi.format = img->format;
    VkImageViewUsageCreateInfo sampled_usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    sampled_usage.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    if (img->block_renderable) vi.pNext = &sampled_usage;
    // A sampled depth/stencil view reads depth.
    vi.subresourceRange = {aspect == 3 ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : img->aspect, 0, img->levels, 0,
                           img->layers};
    check(p_vkCreateImageView(vk_device(), &vi, nullptr, &img->view), "vkCreateImageView");
    static uint64_t created = 0;
    if (g_trace || ++created % 1000 == 0)  // a sample of what keeps being created
        log("nvn/vk: image %llu for texture %llx (memory %llx): %ux%u x%u layers, %u levels, target %u format %#x -> %d",
            (unsigned long long)created, (unsigned long long)guest, (unsigned long long)t->memory,
            img->width, img->height, img->layers, img->levels, t->target, t->format, int(img->format));
    track_image_backing(t->memory, img);
    t->image = img;
    if (t->memory) {
        // One entry per storage key. A never-rendered image must not displace a rendered one: Splatoon 2 makes
        // several NVNtextures over the same memory and materializes them in an order that does not follow their
        // rendering, so the last maker used to win and the registry then handed out a blank image for storage the
        // GPU had in fact written (the Inkopolis Square blur). A rendered image is only replaced by another
        // rendered one. NX_NO_LIVE_KEEP=1: the old last-writer-wins (bisecting).
        static const bool keep = std::getenv("NX_NO_LIVE_KEEP") == nullptr;
        bool replace = !keep || img->rendered;
        if (!replace) {
            auto it = g_live_images.find(key);
            replace = it == g_live_images.end();  // no entry yet: the first maker registers it
            if (!replace)
                if (auto held = it->second.lock(); !held || !held->rendered) replace = true;
        }
        if (replace) g_live_images[key] = img;
    }
    return img.get();
}

static bool cached_image_expired(const GpuImage& image, uint64_t used, uint64_t frame, uint64_t latest_write) {
    if (frame <= used || frame - used <= 2) return false;
    // WriteTexels can be the sole copy of uploaded data too. It has no render
    // serial that proves replacement, so preserve it until its storage ends.
    if (image.texels && !image.rendered) return false;
    // GPU-only contents remain authoritative while idle. An unknown write order is
    // not evidence of replacement; only a later render to this storage supersedes it.
    return !image.rendered || (image.rendered_at && image.rendered_at < latest_write);
}

static GpuImage* cached_image_of(uint64_t guest) {
    Texture* t = get<Texture>(guest);
    if (!t || !t->descriptor_copy) return image_of_impl(guest);

    // Registrations and retained command lists own immutable metadata, not a native
    // allocation for every historical resolution. Keep current GPU contents across
    // idle frames; reloadable or superseded images retire through the fence-aware graveyard.
    auto& held = descriptor_images();
    // PATCH-IMAGE-HELD-FRONT: map nodes stay stable until frame retirement.
    // Clear these non-owning pointers before erasing any node below.
    auto& hits = descriptor_hits();
    static uint64_t last_frame = UINT64_MAX;
    uint64_t frame = g_frame.load();
    if (frame != last_frame) {
        clear_descriptor_hits();
        // PATCH-IMAGE-RETIREMENT-GROUPS: StorageKey orders memory first. Compute
        // each address's latest write before erasing that contiguous group; avoid
        // allocating a second map of every backing address once per frame.
        for (auto first = held.begin(); first != held.end();) {
            const uint64_t memory = first->first.memory;
            uint64_t latest_write = 0;
            auto last = first;
            while (last != held.end() && last->first.memory == memory) {
                latest_write = std::max(latest_write, last->second.image->rendered_at);
                ++last;
            }
            while (first != last) {
                if (cached_image_expired(*first->second.image, first->second.used, frame, latest_write)) {
                    retire_image(std::move(first->second.image));
                    first = held.erase(first);
                } else {
                    ++first;
                }
            }
        }
        last_frame = frame;
    }
    const uint64_t hash = guest ^ (guest >> 4) ^ (guest >> 14);
    HeldHit& hit = hits[hash & 511];
    auto trace = [&](const StorageKey& key, DescriptorTraceOutcome outcome,
                     DescriptorTraceKind kind = DescriptorTraceKind::Query) {
        if (descriptor_cache_trace_sample(frame)) descriptor_cache_trace().record({frame,
            {key.memory, key.format, key.width, key.height, key.depth, key.levels, key.target, key.samples, key.swizzle},
            kind, outcome});
    };
    // Include the resolved incarnation; an unrelated Texture at the same guest
    // handle cannot inherit this descriptor's image. R8's pool-swizzle key is an
    // atomic value and remains live even for otherwise immutable descriptors.
    if (hit.entry && hit.guest == guest && hit.texture == t &&
        (t->format != 1 || hit.key.swizzle == t->pool_swizzle.load())) {
        hit.entry->used = frame;
        trace(hit.key, DescriptorTraceOutcome::FrontHit);
        return hit.entry->image.get();
    }
    StorageKey key{t->memory, t->format, t->width, t->height, t->depth, t->levels, t->target, t->samples,
                   t->format == 1 ? t->pool_swizzle.load() : 0};
    if (auto it = held.find(key); it != held.end()) {
        hit = {key, &it->second, guest, t};
        it->second.used = frame;
        trace(key, DescriptorTraceOutcome::TreeHit);
        return it->second.image.get();
    }
    trace(key, DescriptorTraceOutcome::Uncached);  // record the miss before any nested image resolution
    GpuImage* image = image_of_impl(guest);
    if (image && t->image) {
        auto [it, inserted] = held.emplace(key, HeldImage{std::move(t->image), frame});
        hit = {key, &it->second, guest, t};
        trace(key, DescriptorTraceOutcome::ResolvedCached, DescriptorTraceKind::Fill);
    }
    return image;
}

static void note_image_access(GpuImage& image, bool restored) {
    image.last_access_submit = g_image_residency_epoch;
    if (restored) image.paging_protect_until = g_image_residency_epoch + 120;
}

GpuImage* image_of(uint64_t guest) {
    CpuReplayScope cpu_scope(CpuReplayStage::ImageLookup);
    GpuImage* image = cached_image_of(guest);
    const bool restored = image && !image->image && image->disk_backing;
    if (restored && !restore_image_from_disk(*image))
        nx::fatal("nvn/vk: cannot restore preserved image backing; refusing to substitute empty GPU contents");
    if (image) note_image_access(*image, restored);
    return image;
}

void maintain_image_residency() {
#if defined(_WIN32) || defined(NX_IMAGE_RESIDENCY_TEST)
    static const bool on = [] {const char* value=std::getenv("NX_IMAGE_BACKING");return !value || value[0]!='0';}();
#else
    static const bool on = false;
#endif
    if (!on || async_gpu()) return; // only the verified synchronous recording path
    const uint64_t epoch=++g_image_residency_epoch;
    poll_image_spill(epoch); // collect even if residency has since fallen below target
    if(image_spill_pending())return; // one bounded staging buffer; no repeated cache scans while IO runs
    static const uint64_t budget = [] {
        const char* value=std::getenv("NX_IMAGE_RESIDENT_MB");char* end=nullptr;
        const uint64_t mb=value?std::strtoull(value,&end,10):1536;
        return ((!value || (end && !*end)) && (!mb || (mb>=256 && mb<=8192)) ? mb : 1536) << 20;
    }();
    if (!budget || g_image_live_bytes.load() <= budget) return;
    const auto maintenance_start=std::chrono::steady_clock::now();
    struct Candidate {std::shared_ptr<GpuImage> image;uint64_t used=0;size_t owners=0;};
    std::map<GpuImage*,Candidate> candidates;
    for (const auto& [key,held] : descriptor_images()) {
        if (!held.image || !held.image->image) continue;
        auto& entry=candidates[held.image.get()];entry.image=held.image;
        entry.used=entry.image->last_access_submit;++entry.owners;
    }
    std::vector<Candidate*> order;
    uint64_t ready=0,recent=0,shared=0,upload_only=0,unsupported=0,retrying=0;
    for (auto& [identity,entry] : candidates) {
        auto& image=*entry.image;
        if (!image.rendered&&!image.texels) upload_only+=image.bytes;
        else if (!image_can_page(image) || image.layout==VK_IMAGE_LAYOUT_UNDEFINED) unsupported+=image.bytes;
        else if (entry.image.use_count()!=long(entry.owners+1)) shared+=image.bytes;
        else if (epoch<=entry.used||epoch-entry.used<=2||epoch<image.paging_protect_until) recent+=image.bytes;
        else if (epoch<image.paging_retry_after) retrying+=image.bytes;
        else {ready+=image.bytes;order.push_back(&entry);}
    }
    static uint64_t last_census=0;
    if(std::getenv("NX_CMD_MEMORY_STATS")&&epoch-last_census>=120){
        log("nvn/vk: descriptor image paging eligibility: ready %llu MiB, recent %llu MiB, shared %llu MiB, upload-only %llu MiB, unsupported %llu MiB, retrying %llu MiB (GPU allocations, not independent process RAM)",
            (unsigned long long)(ready>>20),(unsigned long long)(recent>>20),(unsigned long long)(shared>>20),
            (unsigned long long)(upload_only>>20),(unsigned long long)(unsupported>>20),(unsigned long long)(retrying>>20));
        last_census=epoch;
    }
    // Prefer substantial allocations once genuinely cold. Strict image-count
    // LRU left large scene targets behind thousands of tiny historical images.
    // Preserve LRU for the warmer set to avoid repeatedly evicting active targets.
    std::sort(order.begin(),order.end(),[epoch](auto* a,auto* b){
        const bool acold=epoch-a->used>=120,bcold=epoch-b->used>=120;
        if(acold!=bcold)return acold;
        if(acold&&a->image->bytes!=b->image->bytes)return a->image->bytes>b->image->bytes;
        return a->used<b->used;
    });
    const auto start=std::chrono::steady_clock::now();
    uint64_t moved=0;unsigned attempts=0,failed=0;
    for (auto* entry : order) {
        if (g_image_live_bytes.load()<=budget || moved>=(16ull<<20) || attempts>=64) break;
        // A single synchronous transfer cannot be interrupted. After it, yield
        // promptly to rendering instead of growing a long catch-up stall.
        if(attempts && std::chrono::steady_clock::now()-start>=std::chrono::milliseconds(2))break;
        const uint64_t bytes=entry->image->bytes;
        ++attempts;
        if (queue_image_spill(entry->image)) moved+=bytes;
        else {entry->image->paging_retry_after=epoch+120;++failed;}
        if(image_spill_pending())break;
    }
    static uint64_t passes=0,failures=0,total_ns=0,peak_ns=0,last_progress=0;
    const uint64_t elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-maintenance_start).count();
    ++passes;failures+=failed;total_ns+=elapsed;peak_ns=std::max(peak_ns,elapsed);
    if(std::getenv("NX_CMD_MEMORY_STATS")&&epoch-last_progress>=120){
        log("nvn/vk: image residency drain: %llu passes, %llu failed candidates, %.3f ms peak pass, %.1f ms cumulative maintenance; time slice 2 ms soft, 16 MiB or 64 attempts per submit",
            (unsigned long long)passes,(unsigned long long)failures,double(peak_ns)/1e6,double(total_ns)/1e6);
        last_progress=epoch;
    }
    if (moved) {static uint64_t total=0,reported=0;total+=moved;
        if(!reported||total-reported>=(128ull<<20)){image_paging_log();reported=total;}}
}

// Index every successful native allocation, including images shared by current
// and deferred textures. Weak entries never retain GPU resources. Removing an
// allocation or its last backing owner removes the entry, avoiding stale keys.
static auto& backing_images() {
    static std::map<uint64_t, std::map<const GpuImage*, std::weak_ptr<GpuImage>>> index;
    return index;
}
void track_image_backing(uint64_t memory, const std::shared_ptr<GpuImage>& image) {
    if (!memory || !image) return;
    image->backing_memory = memory;
    backing_images()[memory][image.get()] = image;
}
void forget_image_backing(const GpuImage& image) {
    auto& index = backing_images();
    auto it = index.find(image.backing_memory);
    if (it == index.end()) return;
    it->second.erase(&image);
    if (it->second.empty()) index.erase(it);
}

void image_pool_released(uint64_t memory, uint64_t size) {
    if (!memory || !size) return;  // virtual pools do not own physical storage
    auto released = [&](uint64_t address) {
        return address >= memory && address - memory < size && !pool_storage_live(address);
    };
    auto& index = backing_images();
    for (auto it = index.lower_bound(memory);
         it != index.end() && it->first - memory < size;) {
        if (!pool_storage_live(it->first)) {
            for (auto& [identity, weak] : it->second)
                if (auto image = weak.lock()) image->backing_released = true;
            it = index.erase(it);
        } else ++it;  // a surviving physical alias still owns the contents
    }
    // Map nodes can disappear between presents at a pool's explicit lifetime
    // boundary. Invalidate the non-owning front cache before erasing any node.
    clear_descriptor_hits();
    uint64_t descriptors = 0, synthetic = 0;
    auto& held = descriptor_images();
    for (auto it = held.lower_bound(StorageKey{memory});
         it != held.end() && it->first.memory - memory < size;) {
        if (released(it->first.memory)) {
            if (it->second.image) it->second.image->backing_released = true;
            retire_image(std::move(it->second.image));
            it = held.erase(it);
            ++descriptors;
        } else ++it;
    }
    auto& targets = synthetic_targets();
    for (auto it = targets.lower_bound(TargetKey{memory, 0, 0, 0, 0});
         it != targets.end() && std::get<0>(it->first) - memory < size;) {
        if (released(std::get<0>(it->first))) {
            // Bypass Texture's short-lived reuse cache: this storage has ended,
            // not merely a texture object over storage that is still live.
            if (it->second.texture->image) it->second.texture->image->backing_released = true;
            retire_image(std::move(it->second.texture->image));
            it = targets.erase(it);
            ++synthetic;
        } else ++it;
    }
    for (auto it = g_live_images.lower_bound(StorageKey{memory});
         it != g_live_images.end() && it->first.memory - memory < size;) {
        if (released(it->first.memory)) {
            if (auto image = it->second.lock()) image->backing_released = true;
            it = g_live_images.erase(it);
        }
        else ++it;
    }
    release_reusable_images(memory, size);
    static const bool trace = std::getenv("NX_HOLDER_STATS") != nullptr;
    if (trace && (descriptors || synthetic))
        nx::log("nvn/vk: finalized storage %llx +%llu: released %llu descriptor owners, %llu synthetic targets; images retire after GPU completion",
                (unsigned long long)memory, (unsigned long long)size,
                (unsigned long long)descriptors, (unsigned long long)synthetic);
}

std::vector<CachedImageOwner> cached_image_owners() {
    std::vector<CachedImageOwner> owners;
    for (const auto& [key, held] : descriptor_images())
        if (held.image && held.image->image) owners.push_back({held.image.get(), key.memory, held.used, true});
    for (const auto& [key, target] : synthetic_targets())
        if (target.texture && target.texture->image && target.texture->image->image)
            owners.push_back({target.texture->image.get(), target.texture->memory, 0, false});
    return owners;
}

void transition(VkCommandBuffer cb, GpuImage& img, VkImageLayout to) {
    if (img.layout == to) return;
    // A LOUD guard, not a silent one: a pipeline barrier with an image barrier is illegal inside a dynamic-rendering
    // instance (VUID-vkCmdPipelineBarrier-None-09553/09554), and both undefined behaviour and this project's history
    // say a swallowed check is worse than a loud one. Every layout change goes through here, so this is the choke
    // point; the placement fix in docs/IN_PASS_UPLOAD.md is what should keep it quiet. Logs on every occurrence.
    if (pass_open_any()) {
        static uint64_t mid_pass = 0;
        ++mid_pass;
        log("nvn/vk: MID-PASS TRANSITION #%llu: image %llx aspect %#x %d -> %d inside an open render pass "
            "(validation 09553/09554/01181 will fire; docs/IN_PASS_UPLOAD.md)",
            (unsigned long long)mid_pass, (unsigned long long)(uintptr_t)img.image, unsigned(img.aspect), int(img.layout),
            int(to));
    }
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = img.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
    img.layout = to;
}

}  // namespace nx::nvn
