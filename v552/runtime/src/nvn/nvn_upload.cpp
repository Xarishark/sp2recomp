#include "cpu_replay_profile.h"
// Texture uploads (nvn_pipeline.h): guest pool memory into the host image, untiled, widened where the host stores a
// format wider than NVN does, and checked against what the copies read (docs/nvn/DEBUG.md #50).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <tuple>
#include <nx/runtime.h>  // PATCH-ATLAS-DUMP (nx::g_frame)
#include <cstring>
#include <set>
#include <vector>

#include "nvn_astc.h"
#include "nvn_pipeline.h"
#include "nvn_tiling.h"
#include "platform.h"

namespace nx::nvn {

using namespace nx::vk;

void readback_linear_texture(VkCommandBuffer cb, const Texture& t, GpuImage& img, std::vector<WriteBack>& writes) {
    CpuReplayScope cpu_scope(CpuReplayStage::Transfers);
    if (!(t.flags & 0x40) || !t.memory || !t.stride || t.levels != 1 || t.depth != 1 ||
        img.levels != 1 || img.layers != 1 || img.depth != 1 || t.samples > 1 ||
        img.aspect != VK_IMAGE_ASPECT_COLOR_BIT || img.format != vk_format(t.format)) return;
    uint32_t bw = 0, bh = 0, bytes = 0;
    format_block(t.format, bw, bh, bytes);
    if (bw != 1 || bh != 1 || !bytes || bytes != vk_block_bytes(img.format) ||
        !img.width || !img.height || img.width != t.width || img.height != t.height) return;
    const uint64_t row = uint64_t(img.width) * bytes;
    const uint64_t span = uint64_t(img.height - 1) * t.stride + row;
    if (row > t.stride || (t.storage_size && span > t.storage_size) || span > (64ull << 20) ||
        t.memory > UINT64_MAX - span) return;
    const uint32_t alignment = std::lcm(4u, bytes);
    Upload u = upload_alloc(row * img.height + alignment, 16);
    const uint64_t shift = (alignment - u.offset % alignment) % alignment;
    u.offset += shift;
    u.ptr += shift;
    VkImageLayout back = img.layout;
    transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r{};
    r.bufferOffset = u.offset;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {img.width, img.height, 1};
    p_vkCmdCopyImageToBuffer(cb, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u.buffer, 1, &r);
    transition(cb, img, back);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    // Copy only texels, not pitch padding. The upload allocation remains mapped and alive until the submit retires.
    auto* guest = reinterpret_cast<uint8_t*>(t.memory);
    for (uint32_t y = 0; y < img.height; y++)
        writes.push_back({u.ptr + y * row, guest + uint64_t(y) * t.stride, row, {}, true});
}

namespace {

// R11G11B10F (NVN 0x3f) is stored as RGBA16F (nvn_format.cpp). Its channels are unsigned floats with half's 5-bit
// exponent and bias 15, and 6 (R, G) or 5 (B) mantissa bits: each is a half with the low mantissa bits zero and no
// sign, so shifting it into place is exact (Inf and NaN included). Alpha is 1. Copying the 4-byte texels as they are
// read twice the data: rows side by side, bits reinterpreted, the bottom half from other uploads (the garbage band).
void widen_r11g11b10(const uint8_t* src, uint8_t* dst, uint64_t texels) {
    for (uint64_t k = 0; k < texels; k++) {
        uint32_t v;
        std::memcpy(&v, src + k * 4, 4);
        uint16_t h[4] = {uint16_t((v & 0x7FF) << 4), uint16_t(((v >> 11) & 0x7FF) << 4),
                         uint16_t(((v >> 22) & 0x3FF) << 5), 0x3C00};
        std::memcpy(dst + k * 8, h, 8);
    }
}

// NX_FULL_UPLOAD=1: a pitch-linear texture the CPU wrote part of is uploaded whole again (bisecting).
bool full_upload() {
    static const bool on = std::getenv("NX_FULL_UPLOAD") != nullptr;
    return on;
}

// Bytes from `base` to the end of what vkCmdCopyBufferToImage reads for `r`, at `bytes` per bw x bh block.
uint64_t copy_end(const VkBufferImageCopy& r, uint64_t base, uint32_t bw, uint32_t bh, uint32_t bytes) {
    uint64_t row_blocks = ((r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width) + bw - 1) / bw;
    uint64_t image_rows = ((r.bufferImageHeight ? r.bufferImageHeight : r.imageExtent.height) + bh - 1) / bh;
    uint64_t w = (r.imageExtent.width + bw - 1) / bw, h = (r.imageExtent.height + bh - 1) / bh;
    uint64_t slices = uint64_t(r.imageExtent.depth) * r.imageSubresource.layerCount;
    if (!w || !h || !slices) return r.bufferOffset - base;
    return r.bufferOffset - base + ((slices - 1) * image_rows + (h - 1)) * row_blocks * bytes + w * bytes;
}

// The copies read at most `staged` bytes from `base`, counted at the host format's size. A copy past it reads other
// uploads of the submit (or past the buffer): garbage, so the image is cleared instead. NX_NO_UPLOAD_GUARD=1: the old
// way (bisecting).
bool copies_fit(const Texture& t, const VkBufferImageCopy* r, uint32_t n, uint64_t base, uint64_t staged, uint32_t bw,
                uint32_t bh, uint32_t bytes) {
    static const bool off = std::getenv("NX_NO_UPLOAD_GUARD") != nullptr;
    uint64_t need = 0;
    for (uint32_t k = 0; k < n; k++) need = std::max(need, copy_end(r[k], base, bw, bh, bytes));
    if (off || need <= staged) return true;
    static std::set<uint32_t> logged;  // once per format
    if (logged.insert(t.format).second)
        log("nvn/vk: upload short: texture %ux%u format %#x reads %llu bytes, %llu staged: cleared instead", t.width,
            t.height, t.format, (unsigned long long)need, (unsigned long long)staged);
    return false;
}

// ASTC on a GPU without it (nvn_format.cpp): the untiled blocks of every level become RGBA8 texels, and the levels
// are re-laid out for them (each level's layers back to back, 16-byte aligned). Logged every 200 textures: count,
// bytes and CPU time, the cost of the decoder at load.
void decode_astc(uint32_t format, std::vector<uint8_t>& linear, std::vector<LinearLevel>& levels, uint32_t layers,
                 uint32_t bw, uint32_t bh) {
    static uint64_t textures = 0, bytes = 0, ns = 0, invalid = 0;
    const uint64_t t0 = plat::monotonic_ns();
    const bool srgb = format >= 0x87;
    std::vector<LinearLevel> out = levels;
    uint64_t at = 0;
    for (LinearLevel& l : out) {
        l.offset = at;
        l.layer_size = uint64_t(l.width) * l.height * 4;
        l.width_blocks = l.width, l.height_blocks = l.height;
        at += (l.layer_size * layers + 15) & ~15ull;
    }
    std::vector<uint8_t> rgba(at);
    for (size_t k = 0; k < levels.size(); k++)
        if (levels[k].offset + levels[k].layer_size * layers <= linear.size())
            invalid += astc_decode_image(linear.data() + levels[k].offset, levels[k].width, levels[k].height, layers,
                                         bw, bh, srgb, rgba.data() + out[k].offset);
    linear.swap(rgba);
    levels.swap(out);
    const uint64_t spent = plat::monotonic_ns() - t0;
    note_astc_decoded(spent);  // per timing window (nvn_pipeline_cache.cpp)
    bytes += at, ns += spent;
    if (++textures % 200 == 1)
        log("nvn/vk: ASTC decoded on the CPU: %llu textures, %.1f MB, %.0f ms, %llu invalid blocks",
            (unsigned long long)textures, double(bytes) / 1e6, double(ns) / 1e6, (unsigned long long)invalid);
}

// Whether a 1 MB+ upload gets a staging buffer of its own (PHASE4.md U1). In steady state (a course frame stages ~30
// such textures, ~40 MB per second) the ring takes them: a fresh buffer each was an allocation (a kgsl ioctl that
// zero-fills), a page fault per 4 KB of the copy and a free at retire, on the replay thread. A scene load, which
// stages hundreds of MB in one submit, still gets its own buffers: past a quarter of the ring in this submit, or one
// upload over an eighth of it. NX_STAGING_MIN=0: a staging buffer for every 1 MB+ upload, as before.
bool staging_wanted(uint64_t size) {
    static const bool always = [] {
        const char* e = std::getenv("NX_STAGING_MIN");
        return e && e[0] == '0';
    }();
    // PATCH-SYNC-UPLOAD-STAGING: the synchronous path has an upload buffer too.
    // Keep the same conservative quarter/eighth policy without unsigned wrap.
    const uint64_t ring = upload_capacity(), used = upload_bytes_used();
    if (always || !ring) return true;
    return size > ring / 8 || used > ring / 4 || size > ring / 4 - used;
}

}  // namespace

// NX_1D_IMAGES=1: NVN 1D textures as Vulkan 1D images again (they are 2D of height 1: Ryujinx samples 1D as 2D, G8).
bool vk_1d_images() {
    static const bool on = std::getenv("NX_1D_IMAGES") != nullptr;
    return on;
}

bool compressed_format(VkFormat f) {
    return f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}

void clear_image(VkCommandBuffer cb, GpuImage& img, bool magenta) {
    transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageSubresourceRange r{img.aspect, 0, img.levels, 0, img.layers};
    // A software driver cannot clear a block-compressed image: Mesa's util_clear_texture_sw ends up calling the
    // format's unpacker, which is NULL for DXT5, and jumps to 0 in Mesa's queue submit thread
    // (util_format_unpack_rgba, u_format.h:1409). These clears are the fallback for an upload that never
    // happened, so the image keeps its (undefined) content instead of the cleared one.
    if (compressed_format(img.format)) return;
    if (img.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        VkClearColorValue v{};
        if (magenta) v = {{1.0f, 0.0f, 1.0f, 1.0f}};
        p_vkCmdClearColorImage(cb, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    } else {
        VkClearDepthStencilValue v{1.0f, 0};  // far: the course passes test LESS
        p_vkCmdClearDepthStencilImage(cb, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    }
}

void upload_texture(VkCommandBuffer cb, const Texture& t, GpuImage& img, uint64_t lo, uint64_t hi) {
    CpuReplayScope cpu_scope(CpuReplayStage::Transfers);
    // The copy half of the same guard as transition()'s (nvn_image.cpp): vkCmdCopyBufferToImage is illegal inside a
    // dynamic-rendering instance (VUID-vkCmdCopyBufferToImage-renderpass). Loud on purpose.
    if (pass_open_any()) {
        static uint64_t mid_pass_copy = 0;
        ++mid_pass_copy;
        log("nvn/vk: MID-PASS UPLOAD #%llu: vkCmdCopyBufferToImage for %ux%u fmt %u inside an open render pass "
            "(validation CopyBufferToImage-renderpass will fire; docs/IN_PASS_UPLOAD.md)",
            (unsigned long long)mid_pass_copy, img.width, img.height, unsigned(t.format));
    }
    const bool was_uploaded = img.uploaded;
    img.uploaded = true;
    if (gpu_profile_on()) gpu_profile_mark(cb, "texture uploads");
    if (!t.memory || !t.storage_size) return;
    // PATCH-ATLAS-DUMP: NX_DUMP_ATLAS=<n> logs every R8 (glyph atlas) upload and writes some of them as gray
    // PPMs, packed and untiled, to see which layout the game wrote and when the glyphs arrive.
    if (const char* da = std::getenv("NX_DUMP_ATLAS"); da && t.format == 0x1 && img.width >= 64) {
        static int dumps = 0;
        static std::map<std::tuple<uint64_t, uint32_t, uint32_t>, int> seen;  // memory, w, h -> uploads seen
        int n = ++seen[std::make_tuple(t.memory, img.width, img.height)];
        if (n == 1 || n % 50 == 0)
            log("atlas: R8 #%d %ux%u stride %u mem %llx storage %llu block_h %u pool_sw %#x alpha %d dirty "
                "%llx..%llx uploaded %d",
                n, img.width, img.height, t.stride, (unsigned long long)t.memory,
                (unsigned long long)t.storage_size, t.block_height_gobs, t.pool_swizzle.load(), int(img.alpha_from_r),
                (unsigned long long)lo, (unsigned long long)hi, int(was_uploaded));
        if ((n == 1 || n == 10 || n == 40) && dumps < std::atoi(da)) {
            const uint64_t row_stride = t.stride ? uint64_t(t.stride) : uint64_t(img.width);
            const uint8_t* dsrc = reinterpret_cast<const uint8_t*>(t.memory);
            uint64_t drows = img.height;
            if (row_stride * drows > t.storage_size) drows = t.storage_size / row_stride;
            auto write_gray = [](const char* p, const uint8_t* buf, uint64_t stride, uint32_t w, uint64_t h) {
                FILE* f = std::fopen(p, "wb");
                if (!f) return;
                std::fprintf(f, "P6\n%u %u\n255\n", w, uint32_t(h));
                std::vector<uint8_t> row(size_t(w) * 3);
                for (uint64_t y = 0; y < h; y++) {
                    const uint8_t* s = buf + y * stride;
                    for (uint32_t x = 0; x < w; x++) row[x * 3] = row[x * 3 + 1] = row[x * 3 + 2] = s[x];
                    std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
            };
            char path[512];
            std::snprintf(path, sizeof path, "%s/frames/atlas_%02d_f%llu_%ux%u_s%u_n%d_packed.ppm",
                          plat::data_root().c_str(), dumps, (unsigned long long)nx::g_frame.load(), img.width,
                          uint32_t(drows), uint32_t(row_stride), n);
            write_gray(path, dsrc, row_stride, img.width, drows);
            std::vector<uint8_t> dlinear;
            uint32_t d_bw = 1, d_bh = 1, d_bytes = 1;
            format_block(t.format, d_bw, d_bh, d_bytes);
            uint32_t dlayers = img.view_type == VK_IMAGE_VIEW_TYPE_3D ? std::max(1u, t.depth) : img.layers;
            auto dlevels = deswizzle_texture(dsrc, t.storage_size, img.width, img.height, dlayers, img.levels, d_bw,
                                            d_bh, d_bytes, dlinear, t.block_height_gobs);
            if (!dlevels.empty()) {
                std::snprintf(path, sizeof path, "%s/frames/atlas_%02d_f%llu_%ux%u_s%u_n%d_tiled.ppm",
                              plat::data_root().c_str(), dumps, (unsigned long long)nx::g_frame.load(), img.width,
                              uint32_t(drows), uint32_t(row_stride), n);
                write_gray(path, dlinear.data() + dlevels[0].offset, img.width, img.width, dlevels[0].height);
            }
            dumps++;
        }
    }
    if (std::getenv("NX_TRACE_UPLOADS") && t.storage_size >= (1u << 20)) {
        const uint8_t* m = reinterpret_cast<const uint8_t*>(t.memory);
        size_t nz = 0;
        for (uint64_t k = 0; k < t.storage_size; k += 64) nz += m[k] != 0;
        log("nvn: upload %ux%u fmt %#x stride %u: %zu of %llu sampled bytes non-zero", t.width, t.height, t.format,
            t.stride, nz, (unsigned long long)(t.storage_size / 64));
    }
    uint32_t bw = 1, bh = 1, bytes = 4;
    format_block(t.format, bw, bh, bytes);
    // What the copies read per block: the host format's size (RGBA16F for R11G11B10F), else the NVN one.
    uint32_t host_bytes = vk_block_bytes(img.format) ? vk_block_bytes(img.format) : bytes;
    // NX_R11G11B10_NARROW=1: R11G11B10F copied at 4 bytes per texel, as before (the guard then clears it unless
    // NX_NO_UPLOAD_GUARD=1 too; bisecting).
    static const bool narrow = std::getenv("NX_R11G11B10_NARROW") != nullptr;
    bool widen = !narrow && t.format == 0x3f && img.format == VK_FORMAT_R16G16B16A16_SFLOAT && !img.alpha_from_r;
    std::vector<uint8_t> linear;
    std::vector<VkBufferImageCopy> copies;
    uint32_t layers = img.view_type == VK_IMAGE_VIEW_TYPE_3D ? std::max(1u, t.depth) : img.layers;
    if (img.alpha_from_r) {  // R8 -> RGBA8 (255, 255, 255, R), level 0; CPU-written, so packed rows
        const uint64_t row_stride = t.stride ? uint64_t(t.stride) : uint64_t(img.width);
        const uint8_t* src = reinterpret_cast<const uint8_t*>(t.memory);
        uint64_t rows = uint64_t(img.height) * layers;
        if (row_stride * rows > t.storage_size) rows = t.storage_size / row_stride;
        // of them as gray PPMs, packed and untiled, to see which layout the game wrote.
        if (const char* da = std::getenv("NX_DUMP_ATLAS")) {
            static int dumps = 0;
            static std::set<std::tuple<uint64_t, uint32_t, uint32_t, uint32_t>> seen;
            bool first = seen.insert({t.memory, img.width, img.height, uint32_t(row_stride)}).second;
            if (first) {
                log("atlas: R8 %ux%u stride %u mem %llx storage %llu block_h %u levels %u layers %u", img.width,
                    img.height, t.stride, (unsigned long long)t.memory, (unsigned long long)t.storage_size,
                    t.block_height_gobs, img.levels, layers);
                if (dumps < std::atoi(da) && img.width >= 64 && img.height >= 64 && rows <= 8192) {
                    auto write_gray = [](const char* p, const uint8_t* buf, uint64_t stride, uint32_t w, uint64_t h) {
                        FILE* f = std::fopen(p, "wb");
                        if (!f) return;
                        std::fprintf(f, "P6\n%u %u\n255\n", w, uint32_t(h));
                        std::vector<uint8_t> row(size_t(w) * 3);
                        for (uint64_t y = 0; y < h; y++) {
                            const uint8_t* s = buf + y * stride;
                            for (uint32_t x = 0; x < w; x++) row[x * 3] = row[x * 3 + 1] = row[x * 3 + 2] = s[x];
                            std::fwrite(row.data(), 1, row.size(), f);
                        }
                        std::fclose(f);
                    };
                    char path[512];
                    std::snprintf(path, sizeof path, "%s/frames/atlas_%02d_f%llu_%ux%u_s%u_packed.ppm",
                                  plat::data_root().c_str(), dumps, (unsigned long long)nx::g_frame.load(), img.width,
                                  uint32_t(rows), uint32_t(row_stride));
                    write_gray(path, src, row_stride, img.width, rows);
                    std::vector<uint8_t> linear;
                    uint32_t d_bw = 1, d_bh = 1, d_bytes = 1;
                    format_block(t.format, d_bw, d_bh, d_bytes);
                    auto levels = deswizzle_texture(src, t.storage_size, img.width, img.height, layers, img.levels,
                                                    d_bw, d_bh, d_bytes, linear, t.block_height_gobs);
                    if (!levels.empty()) {
                        std::snprintf(path, sizeof path, "%s/frames/atlas_%02d_f%llu_%ux%u_s%u_tiled.ppm",
                                      plat::data_root().c_str(), dumps, (unsigned long long)nx::g_frame.load(),
                                      img.width, uint32_t(rows), uint32_t(row_stride));
                        write_gray(path, linear.data() + levels[0].offset, img.width, img.width, levels[0].height);
                    }
                    dumps++;
                }
            }
        }
        // Only the rows the CPU wrote (a single layer), when the texture is already there (NX_FULL_UPLOAD=1: all).
        uint64_t y0 = 0, y1 = rows;
        if (was_uploaded && layers == 1 && !full_upload() && hi != UINT64_MAX)
            y0 = std::min(rows, lo / row_stride), y1 = std::min(rows, (hi + row_stride - 1) / row_stride);
        if (y1 <= y0) return;
        Upload u = upload_alloc((y1 - y0) * img.width * 4, 16);
        for (uint64_t y = y0; y < y1; y++) {
            const uint8_t* s = src + y * row_stride;
            uint32_t* d = reinterpret_cast<uint32_t*>(u.ptr + (y - y0) * img.width * 4);
            for (uint32_t x = 0; x < img.width; x++) d[x] = 0x00FFFFFFu | (uint32_t(s[x]) << 24);
        }
        VkBufferImageCopy r{};
        r.bufferOffset = u.offset;
        r.imageSubresource = {img.aspect, 0, 0, img.layers};
        r.imageOffset = {0, int32_t(y0), 0};
        r.imageExtent = {img.width, uint32_t(std::min<uint64_t>(y1, img.height) - y0), 1};
        transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        p_vkCmdCopyBufferToImage(cb, u.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        return;
    }
    bool decode = bc_host_decode(t.format);  // nvn_bc.cpp: no BC on this GPU
    if (decode && t.stride) {
        static bool logged = false;
        if (!logged) log("nvn/vk: pitch-linear BC texture (format %#x): not decoded, cleared", t.format), logged = true;
        return clear_image(cb, img);
    }
    if (t.stride && astc_decoded(t.format)) {  // never seen: pitch-linear ASTC would need the decoder too
        log("nvn/vk: pitch-linear ASTC texture %ux%u format %#x: cleared", img.width, img.height, t.format);
        return clear_image(cb, img);
    }
    if (t.stride) {  // pitch-linear: rows as they are
        uint64_t rows = (img.height + bh - 1) / bh;
        VkBufferImageCopy r{};
        r.imageSubresource = {img.aspect, 0, 0, img.layers};
        r.imageExtent = {img.width, img.height, 1};
        Upload u;
        uint64_t staged = 0;
        if (widen) {  // tightly packed RGBA16F rows; rows past the storage stay zero
            const uint8_t* src = reinterpret_cast<const uint8_t*>(t.memory);
            uint64_t n = rows * layers, have = std::min<uint64_t>(n, t.storage_size / t.stride);
            uint64_t texels = std::min<uint64_t>(img.width, t.stride / 4);
            staged = n * img.width * 8;
            u = upload_alloc(staged, 16);
            std::memset(u.ptr, 0, staged);
            for (uint64_t y = 0; y < have; y++) widen_r11g11b10(src + y * t.stride, u.ptr + y * img.width * 8, texels);
        } else {
            uint64_t y0 = 0, y1 = rows;  // only the rows the CPU wrote, for a texture already there
            if (was_uploaded && bw == 1 && bh == 1 && layers == 1 && !full_upload() && hi != UINT64_MAX) {
                y0 = std::min(rows, lo / t.stride), y1 = std::min(rows, (hi + t.stride - 1) / t.stride);
                if (y1 <= y0) return;
                r.imageOffset = {0, int32_t(y0), 0};
                r.imageExtent = {img.width, uint32_t(y1 - y0), 1};
            }
            staged = uint64_t(t.stride) * (y1 - y0) * layers;
            u = upload(reinterpret_cast<const uint8_t*>(t.memory) + y0 * t.stride, staged, 16);
            r.bufferRowLength = t.stride / bytes * bw;
        }
        r.bufferOffset = u.offset;
        if (!copies_fit(t, &r, 1, u.offset, staged, bw, bh, host_bytes)) return clear_image(cb, img);
        transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        p_vkCmdCopyBufferToImage(cb, u.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        return;
    }
    auto levels = deswizzle_texture(reinterpret_cast<const uint8_t*>(t.memory), t.storage_size, img.width,
                                    img.height, layers, img.levels, bw, bh, bytes, linear, t.block_height_gobs);
    if (levels.empty()) {
        log("nvn/vk: texture %ux%u format %#x: could not untile (%llu bytes)", img.width, img.height, t.format,
            (unsigned long long)t.storage_size);
        // PATCH-UNTILE-CLEAR: every other early return here clears; leaving the layout UNDEFINED made the sampler
        // read whatever the image happened to hold, and ensure_contents cleared it to black as if it were a fresh
        // render target.
        clear_image(cb, img);
        return;
    }
    if (decode) {  // every level's blocks -> texels, tightly packed, then copied as an uncompressed image
        uint32_t tb = bc_decoded_bytes(t.format), slices = img.view_type == VK_IMAGE_VIEW_TYPE_3D ? layers : img.layers;
        uint64_t total = 0;
        for (const auto& l : levels) total += uint64_t(l.width) * l.height * slices * tb;
        Upload u = upload_alloc(total, 16);
        uint64_t at = 0;
        for (uint32_t k = 0; k < levels.size(); k++) {
            bc_decode(t.format, linear.data() + levels[k].offset, levels[k].width, levels[k].height, slices, u.ptr + at);
            VkBufferImageCopy r{};
            r.bufferOffset = u.offset + at;
            r.imageSubresource = {img.aspect, k, 0, img.view_type == VK_IMAGE_VIEW_TYPE_3D ? 1u : img.layers};
            r.imageExtent = {levels[k].width, levels[k].height, img.view_type == VK_IMAGE_VIEW_TYPE_3D ? layers : 1u};
            copies.push_back(r);
            at += uint64_t(levels[k].width) * levels[k].height * slices * tb;
        }
        transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        p_vkCmdCopyBufferToImage(cb, u.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(copies.size()),
                                 copies.data());
        return;
    }
    if (astc_decoded(t.format)) {  // RGBA8 texels from here on
        decode_astc(t.format, linear, levels, layers, bw, bh);
        bw = bh = 1, bytes = host_bytes = 4;
    }
    // Widened, every offset in the linear buffer doubles (level offsets are multiples of the 4-byte texel).
    uint64_t scale = widen ? 2 : 1;
    Upload u;
    if (widen) {
        u = upload_alloc(linear.size() * 2, 16);
        widen_r11g11b10(linear.data(), u.ptr, linear.size() / 4);
    } else if (linear.size() >= (1u << 20) && !std::getenv("NX_STAGING_RING") && staging_wanted(linear.size())) {
        // 1 MB and up: a staging buffer of its own, so a scene load cannot wrap the ring over itself (DEBUG-2 #72).
        // NX_STAGING_RING=1: through the ring, as before (bisecting).
        u = staging_alloc(linear.size());
        std::memcpy(u.ptr, linear.data(), linear.size());
    } else {
        u = upload(linear.data(), linear.size(), 16);
    }
    for (uint32_t k = 0; k < levels.size(); k++) {
        VkBufferImageCopy r{};
        r.bufferOffset = u.offset + levels[k].offset * scale;
        r.imageSubresource = {img.aspect, k, 0, img.view_type == VK_IMAGE_VIEW_TYPE_3D ? 1u : img.layers};
        r.imageExtent = {levels[k].width, levels[k].height, img.view_type == VK_IMAGE_VIEW_TYPE_3D ? layers : 1u};
        copies.push_back(r);
    }
    if (!copies_fit(t, copies.data(), uint32_t(copies.size()), u.offset, linear.size() * scale, bw, bh, host_bytes))
        return clear_image(cb, img);
    transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    p_vkCmdCopyBufferToImage(cb, u.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(copies.size()),
                             copies.data());
}

}  // namespace nx::nvn
