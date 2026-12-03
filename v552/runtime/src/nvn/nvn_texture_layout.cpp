// Texture storage layout (docs/NVN.md, N4): how many bytes of a memory pool an NVN texture occupies, and how it is
// aligned. The SDK driver computes this through its device's surface-layout object, which only its own
// nvnDeviceInitialize (talking to the GPU kernel driver) sets up, so we compute it here: Maxwell block-linear.
//
// Format facts come from v5.5.2's SDK (build EAD5AAD43C3EFA01682460ECE70A8189): the RELATIVE relocation at
// +0x91e6e8 points to +0x923078, with 0x34 bytes per NVNformat. Its layout helper at +0x2c8190 reads entry
// +8 block width, +9 block height and +0x10 bytes per block. The v1 subsdk0 slot +0x17ebd0 is code in this SDK;
// silently falling back to four bytes there corrupts R8, RGBA16F and compressed textures. Unknown metadata is
// a port error, never an assumed RGBA8 format. tests/nvn_format_table.py verifies the source NSO statically.
// Block linear: the image is cut into GOBs of 64 bytes x 8 rows; GOBs stack vertically into blocks of
// 1..32 GOBs (default at most 16, or explicit packaged metadata); a level's rows of blocks are
// 64-byte aligned in width and block-aligned in height. Pre-tiled data (BNTX) is laid out the same way, so the
// sizes must not come out smaller than the real driver's.
#include <algorithm>

#include "nvn.h"
#include "nvn_tiling.h"

namespace nx::nvn {

namespace {

constexpr uint64_t kFormatTableSlot = 0x91e6e8;
constexpr uint32_t kFormatCount = 0xa1;  // NONE plus 160 records; the next data is a function-pointer array
constexpr uint32_t kFormatStride = 0x34;

struct FormatInfo {
    uint32_t block_w, block_h, bytes;
};

FormatInfo format_info(uint32_t format) {
    static uint64_t table = [] {
        uint64_t loader = find_symbol("nvnBootstrapLoader");
        const LoadedModule* m = module_at(loader);
        if (!m || m->size < kFormatTableSlot + 8)
            fatal("nvn: v5.5.2 format-table slot is not in the driver module");
        uint64_t t = *reinterpret_cast<const uint64_t*>(m->base + kFormatTableSlot);  // relocated at load
        constexpr uint64_t bytes = uint64_t(kFormatCount) * kFormatStride;
        if (t < m->base || bytes > m->size || t - m->base > m->size - bytes)
            fatal("nvn: v5.5.2 format table is outside the driver module");
        auto matches = [t](uint32_t format, uint8_t w, uint8_t h, uint8_t b) {
            const auto* e = reinterpret_cast<const uint8_t*>(t + uint64_t(format) * kFormatStride);
            return e[8] == w && e[9] == h && e[16] == b;
        };
        if (!matches(0x01, 1, 1, 1) || !matches(0x29, 1, 1, 8) ||
            !matches(0x41, 4, 4, 8) || !matches(0x94, 12, 12, 16))
            fatal("nvn: driver format table does not match the v5.5.2 SDK");
        log("nvn: verified v5.5.2 format table at driver+%llx (%u formats)",
            (unsigned long long)(t - m->base), kFormatCount - 1);
        return t;
    }();
    if (format >= kFormatCount) fatal("nvn: invalid v5.5.2 texture format %x", format);
    const uint8_t* e = reinterpret_cast<const uint8_t*>(table + uint64_t(format) * kFormatStride);
    uint32_t bw = e[8], bh = e[9], bytes = e[16];
    if (!bw || !bh || !bytes || bw > 16 || bh > 16 || bytes > 16)
        fatal("nvn: invalid block metadata for v5.5.2 texture format %x", format);
    return {bw, bh, bytes};
}

uint32_t div_up(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

struct Layout {
    uint64_t size = 0, alignment = 512;
};

Layout compute(CPU& c, uint64_t builder) {
    uint32_t format = uint32_t(driver(c, "nvnTextureBuilderGetFormat", {builder}));
    uint32_t width = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetWidth", {builder})));
    uint32_t height = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetHeight", {builder})));
    uint32_t depth = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetDepth", {builder})));
    uint32_t levels = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetLevels", {builder})));
    uint32_t samples = std::max<uint32_t>(1, uint32_t(driver(c, "nvnTextureBuilderGetSamples", {builder})));
    uint32_t stride = uint32_t(driver(c, "nvnTextureBuilderGetStride", {builder}));
    FormatInfo f = format_info(format);
    Layout l;
    if (stride) {  // linear (pitch) texture
        l.size = uint64_t(stride) * div_up(height, f.block_h) * depth;
        l.alignment = 0x100;
        return l;
    }
    uint64_t layer = 0;
    uint32_t bh0 = texture_builder_block_height_gobs(builder);
    if (!bh0) bh0 = default_block_height_gobs(div_up(height, f.block_h));
    for (uint32_t level = 0; level < levels; level++) {
        uint32_t w = std::max(1u, width >> level), h = std::max(1u, height >> level);
        uint32_t cols = div_up(w, f.block_w), rows = div_up(h, f.block_h);
        uint32_t bh = mip_block_height_gobs(rows, bh0);
        uint64_t pitch = (uint64_t(cols) * f.bytes + 63) & ~63ull;
        uint64_t tall = (uint64_t(rows) + 8 * bh - 1) / (8 * bh) * (8 * bh);
        layer += pitch * tall;
    }
    uint64_t block = 512ull * bh0;  // one block: 64 bytes x 8 rows x block height
    // Per-level sizes are block aligned; round the layer to a GOB rather than a whole vertical block.
    layer = (layer + 511) / 512 * 512;
    l.size = layer * depth * samples;
    l.alignment = block;
    return l;
}

void GetStorageSize(CPU& c) { c.x[0] = compute(c, c.x[0]).size; }            // size_t (const NVNtextureBuilder*)
void GetStorageAlignment(CPU& c) { c.x[0] = compute(c, c.x[0]).alignment; }  // size_t (const NVNtextureBuilder*)
void GetStorageClass(CPU& c) { c.x[0] = 0; }  // NVNstorageClass: only matters for compression / sparse tiles

}  // namespace

uint64_t texture_storage_size(CPU& c, uint64_t builder) { return compute(c, builder).size; }

uint32_t texture_builder_block_height_gobs(uint64_t builder) {
    // This SDK's SetPackagedTextureLayout (+0x2c78e8) packs the
    // layout-present nibble and height/depth/width log2 values at builder+0x58.
    // Its layout helper (+0x2c8328) reads those bits independently of the
    // packaged-data pointer at +0x50. The game's builder setup (+0x16a2c24)
    // sets explicit layouts without setting that pointer.
    const uint16_t packed = ld<uint16_t>(builder + 0x58);
    if (!(packed & 0xf)) return 0;
    const uint32_t height_log2 = (packed >> 4) & 0xf;
    if (height_log2 > 5) fatal("nvn: invalid packaged block-height log2 %u", height_log2);
    return 1u << height_log2;
}

void format_block(uint32_t format, uint32_t& block_w, uint32_t& block_h, uint32_t& bytes) {
    FormatInfo f = format_info(format);
    block_w = f.block_w, block_h = f.block_h, bytes = f.bytes;
}

NX_HLE("nvnTextureBuilderGetStorageSize", GetStorageSize);
NX_HLE("nvnTextureBuilderGetStorageAlignment", GetStorageAlignment);
NX_HLE("nvnTextureBuilderGetStorageClass", GetStorageClass);
NX_HLE("nvnTextureBuilderGetRawStorageClass", GetStorageClass);

}  // namespace nx::nvn
