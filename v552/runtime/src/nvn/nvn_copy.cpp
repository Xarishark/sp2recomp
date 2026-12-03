#include "cpu_replay_profile.h"
// NVN copies between textures (docs/NVN.md, N6). nvnCommandBufferCopyTextureToTexture(cmd, const NVNtexture* src,
// const NVNtextureView* srcView, const NVNcopyRegion* srcRegion, const NVNtexture* dst, const NVNtextureView* dstView,
// const NVNcopyRegion* dstRegion, int copyFlags) (Wonder's call sites). NVNcopyRegion {int x, y, z, width, height,
// depth}; for array textures z/depth are layers. Flags: 1 linear filter, 4/8/16 mirror x/y/z (2 selects the 2D
// engine: no difference here). Replayed as a vkCmdCopyImage when formats and sizes match, else a vkCmdBlitImage.
// Wonder copies its frame into a texture for screen transitions (the opening's cloud wipe).
// Copies within one image (another level or layer, or another rectangle of the same one: blur chains, mips, atlases;
// textures over one storage share an image since #36) are replayed with the image in GENERAL, as Vulkan allows when
// the regions do not overlap; overlapping ones are dropped (G10). NX_COPY_NO_SAME_IMAGE=1: all dropped, the old way.
#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "nvn_pipeline.h"
#include "nvn_vk.h"

namespace nx::nvn {

using namespace vk;

namespace {

struct CopyInfo {
    ViewInfo src_view, dst_view;
    int32_t src[6] = {}, dst[6] = {};
    uint32_t flags = 0;
};

void CopyTextureToTexture(CPU& c) {
    CopyInfo info;
    info.src_view = read_view(c, c.x[2]);
    info.dst_view = read_view(c, c.x[5]);
    for (int k = 0; k < 6; k++) {
        info.src[k] = c.x[3] ? ld<int32_t>(c.x[3] + 4ull * k) : 0;
        info.dst[k] = c.x[6] ? ld<int32_t>(c.x[6] + 4ull * k) : 0;
    }
    info.flags = uint32_t(c.x[7]);
    Cmd cmd{Cmd::CopyTextureToTexture};
    cmd.a[0] = c.x[1], cmd.a[1] = c.x[4];
    // NX_ATLAS_XFER_TRACE: does a copy ever name the sampled-but-empty atlas on either side? This is the first of the
    // two non-render routes content could reach it by.
    // Both sides resolved through texture_descriptor_ref: agl passes render targets as DESCRIPTOR COPIES, and replay
    // resolves those (image_of does the same), so a raw-handle comparison here was blind to exactly the case that
    // matters. Counting moved to the replay (nvn_replay.cpp) so the denominator means "commands that actually ran".
    {
        uint64_t src = cmd.a[0], dst = cmd.a[1];
        if (uint64_t n = src ? texture_descriptor_ref(src) : 0) src = n;
        if (uint64_t n = dst ? texture_descriptor_ref(dst) : 0) dst = n;
        if (src && atlas_xfer_trace_on(src))
            atlas_xfer_trace_note("copy-from", src, dst, info.src_view.base_level, info.src_view.min_layer);
        if (dst && atlas_xfer_trace_on(dst))
            atlas_xfer_trace_note("copy-to", src, dst, info.dst_view.base_level, info.dst_view.min_layer);
    }
    // Copied NVN descriptors name immutable storage, even after their scratch
    // address or the original texture is reused before command-list replay.
    std::vector<std::shared_ptr<RecordedTexture>> textures;
    for (unsigned side = 0; side < 2; ++side) {
        if (auto texture = record_texture_descriptor(cmd.a[side])) {
            cmd.a[side] = texture->key;
            textures.push_back(std::move(texture));
        }
    }
    record(c.x[0], cmd, &info, sizeof info, std::move(textures));
}

bool compressed(VkFormat f) {
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

// A copy within one image keeps it GENERAL, where transition() records nothing: the writes before it (a pass,
// another copy) and the reads after it need a barrier of their own.
void general_barrier(VkCommandBuffer cb, const GpuImage& img) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
}

// Half-open ranges [a0, a0 + an) and [b0, b0 + bn) intersect.
bool ranges_meet(int64_t a0, int64_t an, int64_t b0, int64_t bn) { return a0 < b0 + bn && b0 < a0 + an; }

uint64_t g_same_image = 0, g_same_overlap = 0;

}  // namespace

void replay_copy(VkCommandBuffer cb, const Cmd& c, const CmdList& list) {
    CpuReplayScope cpu_scope(CpuReplayStage::Transfers);
    static const bool off = std::getenv("NX_NO_COPY") != nullptr;  // debug: skip texture copies
    if (off) return;
    if (c.blob >= list.blobs.size() || list.blobs[c.blob].size() != sizeof(CopyInfo)) return;
    CopyInfo info;
    std::memcpy(&info, list.blobs[c.blob].data(), sizeof info);
    GpuImage* src = ensure_contents(cb, c.a[0]);
    GpuImage* dst = ensure_contents(cb, c.a[1]);
    // NX_TRACE_COPY_MISS=1: a copy that cannot resolve one side is dropped here without a trace, which is
    // indistinguishable from the guest never issuing it. At Inkopolis Square the scene colour is A2B10G10R10 at one
    // address while the mask-6 blur samples RGBA8 at another, so the resolve between them is a real copy; if either
    // side fails to resolve the blur keeps sampling whatever ensure_contents left there.
    static const bool trace_miss = std::getenv("NX_TRACE_COPY_MISS") != nullptr;
    static int miss_logs = 0;
    // The 64x64 and 256x256 glyph-atlas copies miss for the whole session and used to spend the 400-line budget long
    // before the plaza, which hid every full-resolution miss behind them. Only full-size copies take a line now.
    auto big_enough = [](uint64_t g, int w, int h) -> bool {
        if (w >= 512 || h >= 512) return true;
        DescriptorFields df;
        if (texture_descriptor_fields(g, df)) return df.width >= 512 || df.height >= 512;
        return false;
    };
    if (trace_miss && (!src || !dst) &&
        (big_enough(c.a[0], info.src[3], info.src[4]) || big_enough(c.a[1], info.dst[3], info.dst[4])) &&
        miss_logs++ < 400) {
        auto mem_of = [](uint64_t g) -> uint64_t {
            if (Texture* t = get<Texture>(g)) return t->memory;
            DescriptorFields df;
            return texture_descriptor_fields(g, df) ? df.memory : 0ull;
        };
        auto fmt_of = [](uint64_t g) -> unsigned {
            if (Texture* t = get<Texture>(g)) return t->format;
            DescriptorFields df;
            return texture_descriptor_fields(g, df) ? df.format : 0u;
        };
        auto dim_of = [](uint64_t g) -> std::string {
            if (Texture* t = get<Texture>(g))
                return std::to_string(t->width) + "x" + std::to_string(t->height);
            DescriptorFields df;
            if (texture_descriptor_fields(g, df))
                return std::to_string(df.width) + "x" + std::to_string(df.height);
            return std::string("?");
        };
        log("nvn: copymiss %llx(%s) -> %llx(%s) mem %llx -> %llx f%x -> f%x src %s dst %s region %dx%d -> %dx%d",
            (unsigned long long)c.a[0], dim_of(c.a[0]).c_str(),
            (unsigned long long)c.a[1], dim_of(c.a[1]).c_str(),
            (unsigned long long)mem_of(c.a[0]), (unsigned long long)mem_of(c.a[1]),
            fmt_of(c.a[0]), fmt_of(c.a[1]),
            src ? "ok" : "NULL", dst ? "ok" : "NULL",
            info.src[3], info.src[4], info.dst[3], info.dst[4]);
    }
    if (!src || !dst) return;
    bool same = src == dst;
    static const bool no_same = std::getenv("NX_COPY_NO_SAME_IMAGE") != nullptr;  // bisecting: the old way
    if (same && no_same) return;
    uint32_t sl = std::min(info.src_view.base_level, src->levels - 1), dl = std::min(info.dst_view.base_level, dst->levels - 1);
    bool s3d = src->view_type == VK_IMAGE_VIEW_TYPE_3D, d3d = dst->view_type == VK_IMAGE_VIEW_TYPE_3D;
    auto sub = [](const GpuImage& img, uint32_t level, int32_t z, int32_t depth, uint32_t view_layer, bool is3d) {
        VkImageAspectFlags aspect = img.aspect;
        uint32_t layer = is3d ? 0 : std::min<uint32_t>(uint32_t(std::max(z, 0)) + view_layer, img.layers - 1);
        uint32_t count = is3d ? 1 : std::clamp<uint32_t>(uint32_t(std::max(depth, 1)), 1, img.layers - layer);
        return VkImageSubresourceLayers{aspect, level, layer, count};
    };
    VkImageSubresourceLayers ss = sub(*src, sl, info.src[2], info.src[5], info.src_view.min_layer, s3d);
    VkImageSubresourceLayers ds = sub(*dst, dl, info.dst[2], info.dst[5], info.dst_view.min_layer, d3d);
    int32_t sw = std::max(info.src[3], 1), sh = std::max(info.src[4], 1);
    int32_t dw = std::max(info.dst[3], 1), dh = std::max(info.dst[4], 1);
    static const bool trace_copies = std::getenv("NX_TRACE_COPIES") != nullptr;
    // NX_TRACE_COPY_MEM=<hex>: every copy whose source or destination texture is that guest storage, whatever image
    // it resolved to. NX_TRACE_COPIES only matches the scene image, which a descriptor copy or a format-punned
    // NVNtexture never equals; the plaza blur's source storage (501162c000) is such a case.
    static const uint64_t trace_mem = [] {
        const char* e = std::getenv("NX_TRACE_COPY_MEM");
        return e ? std::strtoull(e, nullptr, 16) : 0ull;
    }();
    static int copy_logs = 0;
    if (trace_mem) {
        auto mem_of = [](uint64_t g) -> uint64_t {
            if (Texture* t = get<Texture>(g)) return t->memory;
            DescriptorFields df;
            return texture_descriptor_fields(g, df) ? df.memory : 0ull;
        };
        const uint64_t sm = mem_of(c.a[0]), dm = mem_of(c.a[1]);
        if ((sm == trace_mem || dm == trace_mem) && copy_logs++ < 400)
            log("nvn: copymem %llx -> %llx mem %llx -> %llx img %llx -> %llx f%d -> %d %dx%d -> %dx%d L%u -> %u",
                (unsigned long long)c.a[0], (unsigned long long)c.a[1], (unsigned long long)sm,
                (unsigned long long)dm, (unsigned long long)src->image, (unsigned long long)dst->image,
                int(src->format), int(dst->format), sw, sh, dw, dh, ss.mipLevel, ds.mipLevel);
    }
    // NX_TRACE_COPY_BIG=1: every copy with a 1920x1080 side, whatever its guest storage. The plaza's scene colour is
    // A2B10G10R10 (f3d) rendered at one address and the mask-6 blur samples an RGBA8 (f25) snapshot at another, so the
    // resolve that is meant to move one to the other is invisible to NX_TRACE_COPIES (scene image) and to a fixed
    // NX_TRACE_COPY_MEM (the addresses move between runs). This logs the whole chain by size alone.
    // NX_TRACE_COPY_BIG=<n>: the same with a minimum side of n pixels. Dynamic resolution makes the scene target
    // 1518x854 or 1086x610 rather than 1920x1080, so an exact 1920 test found nothing at all in a windowed run.
    static const uint32_t trace_big_min = [] {
        const char* e = std::getenv("NX_TRACE_COPY_BIG");
        if (!e) return 0u;
        long n = std::strtol(e, nullptr, 10);
        return n > 1 ? uint32_t(n) : 1920u;
    }();
    static const bool trace_big = trace_big_min != 0;
    static int big_logs = 0;
    if (trace_big && (src->width >= trace_big_min || dst->width >= trace_big_min) && big_logs++ < 400) {
        auto mem_of = [](uint64_t g) -> uint64_t {
            if (Texture* t = get<Texture>(g)) return t->memory;
            DescriptorFields df;
            return texture_descriptor_fields(g, df) ? df.memory : 0ull;
        };
        log("nvn: copybig %llx -> %llx mem %llx -> %llx img %llx -> %llx f%x(%ux%u) -> f%x(%ux%u) %dx%d -> %dx%d "
            "L%u -> %u srcrt %d dstrt %d",
            (unsigned long long)c.a[0], (unsigned long long)c.a[1], (unsigned long long)mem_of(c.a[0]),
            (unsigned long long)mem_of(c.a[1]), (unsigned long long)src->image, (unsigned long long)dst->image,
            src->nvn_format, src->width, src->height, dst->nvn_format, dst->width, dst->height, sw, sh, dw, dh,
            ss.mipLevel, ds.mipLevel, src->rendered ? 1 : 0, dst->rendered ? 1 : 0);
    }
    GpuImage* scene = trace_copies ? image_of(0x6a00fff368ull) : nullptr;
    if (trace_copies && scene && (src == scene || dst == scene) && copy_logs++ < 400) {
        log("copy %llx -> %llx fmt %d -> %d %dx%d -> %dx%d level %u -> %u layer %u -> %u scene %s",
            (unsigned long long)c.a[0], (unsigned long long)c.a[1], int(src->format), int(dst->format),
            sw, sh, dw, dh, ss.mipLevel, ds.mipLevel, ss.baseArrayLayer, ds.baseArrayLayer,
            src == scene ? "src" : "dst");
    }
    if (same) {
        // One subresource and layer range, and the rectangles (and 3D slices) meet: Vulkan forbids it, dropped.
        bool overlap = ss.mipLevel == ds.mipLevel &&
                       ranges_meet(ss.baseArrayLayer, ss.layerCount, ds.baseArrayLayer, ds.layerCount) &&
                       ranges_meet(info.src[0], sw, info.dst[0], dw) && ranges_meet(info.src[1], sh, info.dst[1], dh) &&
                       (!s3d || ranges_meet(info.src[2], std::max(info.src[5], 1), info.dst[2],
                                            std::max(info.dst[5], 1)));
        g_same_image++, g_same_overlap += overlap;
        if (g_same_image == 1 || g_same_image % 1000 == 0 || (overlap && g_same_overlap <= 5))
            log("nvn: %llu copies within one image (%llu overlapping, dropped); this one %llx level %u -> %u, "
                "layer %u -> %u%s",
                (unsigned long long)g_same_image, (unsigned long long)g_same_overlap, (unsigned long long)c.a[0],
                ss.mipLevel, ds.mipLevel, ss.baseArrayLayer, ds.baseArrayLayer, overlap ? " (overlapping)" : "");
        if (overlap) return;
    }
    static const bool trace_cubes = std::getenv("NX_TRACE_CUBES") != nullptr;
    static int cube_logs = 0;
    if (trace_cubes && (dst->view_type == VK_IMAGE_VIEW_TYPE_CUBE || dst->view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) &&
        cube_logs++ < 400)
        log("cubes: copy %llx -> %llx level %u layer %u+%u (z %d depth %d view layer %u) %dx%d", (unsigned long long)c.a[0],
            (unsigned long long)c.a[1], ds.mipLevel, ds.baseArrayLayer, ds.layerCount, info.dst[2], info.dst[5],
            info.dst_view.min_layer, info.dst[3], info.dst[4]);
    VkImageLayout sly = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageLayout dly = same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    transition(cb, *src, sly);
    transition(cb, *dst, dly);
    if (same) general_barrier(cb, *src);
    bool mirror = info.flags & (4 | 8 | 16);
    if (src->format == dst->format && sw == dw && sh == dh && !mirror && ss.layerCount == ds.layerCount) {
        VkImageCopy r{};
        r.srcSubresource = ss, r.dstSubresource = ds;
        r.srcOffset = {info.src[0], info.src[1], s3d ? info.src[2] : 0};
        r.dstOffset = {info.dst[0], info.dst[1], d3d ? info.dst[2] : 0};
        r.extent = {uint32_t(sw), uint32_t(sh), s3d ? uint32_t(std::max(info.src[5], 1)) : 1u};
        p_vkCmdCopyImage(cb, src->image, sly, dst->image, dly, 1, &r);
    } else if (!compressed(src->format) && !compressed(dst->format) && src->aspect == dst->aspect) {
        VkImageBlit b{};
        b.srcSubresource = ss, b.dstSubresource = ds;
        ds.layerCount = ss.layerCount = std::min(ss.layerCount, ds.layerCount);
        b.srcSubresource.layerCount = b.dstSubresource.layerCount = ss.layerCount;
        b.srcOffsets[0] = {info.src[0], info.src[1], 0};
        b.srcOffsets[1] = {info.src[0] + sw, info.src[1] + sh, 1};
        b.dstOffsets[0] = {info.dst[0], info.dst[1], 0};
        b.dstOffsets[1] = {info.dst[0] + dw, info.dst[1] + dh, 1};
        if (info.flags & 4) std::swap(b.dstOffsets[0].x, b.dstOffsets[1].x);
        if (info.flags & 8) std::swap(b.dstOffsets[0].y, b.dstOffsets[1].y);
        bool linear = (info.flags & 1) && src->aspect == VK_IMAGE_ASPECT_COLOR_BIT;
        p_vkCmdBlitImage(cb, src->image, sly, dst->image, dly, 1, &b, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    } else {
        static int logged = 0;
        if (logged++ < 5)
            log("nvn: copy %llx -> %llx not replayed (formats %d -> %d, %dx%d -> %dx%d)", (unsigned long long)c.a[0],
                (unsigned long long)c.a[1], int(src->format), int(dst->format), sw, sh, dw, dh);
        return;
    }
    if (same) general_barrier(cb, *dst);
    dst->rendered = true;  // GPU-written from now on
}

NX_HLE("nvnCommandBufferCopyTextureToTexture", CopyTextureToTexture);

}  // namespace nx::nvn
