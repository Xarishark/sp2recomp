#include "nvn_shader_assets.h"
#include "nvn_shaders.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace nx::nvn {
namespace {
constexpr size_t kMaxExpanded = 512u << 20;
struct Bytes {
    std::span<const uint8_t> data;
    std::span<const uint8_t> at(uint64_t offset, uint64_t size) const {
        if (offset > data.size() || size > data.size() - offset) throw std::runtime_error("asset offset outside container");
        return data.subspan(size_t(offset), size_t(size));
    }
    uint16_t u16(uint64_t offset, bool big = false) const {
        auto p = at(offset, 2); return big ? uint16_t(p[0] << 8 | p[1]) : uint16_t(p[0] | p[1] << 8);
    }
    uint32_t u32(uint64_t offset, bool big = false) const {
        auto p = at(offset, 4); uint32_t v = 0;
        for (unsigned n = 0; n < 4; ++n) v |= uint32_t(p[n]) << (8 * (big ? 3 - n : n));
        return v;
    }
    uint64_t u64(uint64_t offset) const { return u32(offset) | uint64_t(u32(offset + 4)) << 32; }
    bool magic(uint64_t offset, const char* value, size_t size) const {
        return offset <= data.size() && size <= data.size() - offset && !std::memcmp(data.data() + offset, value, size);
    }
};
struct Scanner {
    const AssetShader& stage;
    std::stop_token stop;
    const std::function<void(const std::string&)>& warning;
    ShaderAssetStats stats;
    size_t expanded = 0;

    void emit(Bytes d, uint64_t code, uint64_t size, uint64_t control, uint64_t control_size, unsigned kind) {
        if (stop.stop_requested()) return;
        if (kind != 0 && kind != 4 && kind != 5) { ++stats.unsupported; return; }
        if (size < 4 || size > (16u << 20) || control_size < 0x758 || control_size > (1u << 20))
            throw std::runtime_error("invalid shader section size");
        const auto bytes = d.at(code, size), ctrl = d.at(control, control_size);
        const auto magic = d.u32(code);
        if (magic != (kind == 5 ? 0x12345679u : 0x12345678u) || d.u32(control) != kShaderControlMagic) {
            ++stats.unsupported; // e.g. legacy non-NVN BAHS data, not executable Maxwell.
            return;
        }
        std::array<uint8_t, 0x880> normalized{};
        std::copy_n(ctrl.begin(), std::min(ctrl.size(), normalized.size()), normalized.begin());
        auto c = read_control(normalized.data());
        if (c.code_size != size || c.program_start > size - 4 || c.program_size > size - c.program_start ||
            uint64_t(c.const_offset) + c.const_size > size ||
            c.const_offset < uint64_t(c.program_start) + c.program_size)
            throw std::runtime_error("shader code/control bounds disagree");
        if (kind != 5 && ((d.u32(code + c.program_start) >> 10) & 15) != (kind == 0 ? 1 : 5))
            throw std::runtime_error("shader stage/header disagree");
        ++stats.stages;
        stage(bytes, normalized);
    }

    void bnsh(Bytes remaining) {
        const size_t size = remaining.u32(0x1c);
        Bytes d{remaining.at(0, size)};
        const uint64_t g = d.u16(0x16);
        if (!d.magic(g, "grsc", 4)) throw std::runtime_error("missing BNSH grsc");
        if (d.u16(g + 0x10) != 4) { ++stats.unsupported; return; }
        const uint64_t count = d.u32(g + 0x1c), array = d.u64(g + 0x20);
        d.at(array, count * 0x40);
        for (uint64_t n = 0; n < count && !stop.stop_requested(); ++n) {
            const auto binary = d.u64(array + n * 0x40 + 0x10);
            if (!binary) continue;
            d.at(binary, 8 + 6 * 8);
            for (unsigned kind = 0; kind < 6 && !stop.stop_requested(); ++kind) {
                const auto descriptor = d.u64(binary + 8 + 8 * kind);
                if (!descriptor) continue;
                d.at(descriptor, 0x20);
                emit(d, d.u64(descriptor + 0x10), d.u32(descriptor + 0x18),
                     d.u64(descriptor + 8), d.u32(descriptor + 0x1c), kind);
            }
        }
    }

    void bahs(Bytes remaining) {
        if (remaining.u32(4) > 1000) return; // coincidental text/magic, not an archive
        Bytes d{remaining.at(0, remaining.u32(8))};
        // Both modern NVN and the bundled legacy GSys archives identify as
        // BAHS v9, but their section layouts differ. The latter have Gfx2 data
        // and no NVN control blocks at all. Do not interpret their string bytes
        // as modern section pointers. An identifiable NVN archive still gets
        // every bounds check below (malformed offsets are not hidden).
        constexpr uint8_t nv_control[] = {0x34, 0x12, 0x76, 0x98};
        if (std::search(d.data.begin(), d.data.end(), std::begin(nv_control), std::end(nv_control)) == d.data.end()) {
            ++stats.unsupported;
            return;
        }
        uint64_t records = d.u32(0x14);
        const uint64_t code_area = d.u32(0x1c);
        d.at(code_area, d.u32(0x18));
        while (!d.u32(records)) { records += 4; if (stop.stop_requested()) return; }
        const uint64_t area = d.u32(records), count = d.u32(records + 4), end = records + area;
        d.at(records, area);
        if (area < 8 || count > (area - 8) / 0x20) throw std::runtime_error("invalid BAHS record count");
        records += 8;
        for (uint64_t n = 0; n < count && !stop.stop_requested(); ++n) {
            auto size = d.u32(records), kind = d.u32(records + 4);
            if (size < 0x20 || records > end || size > end - records) throw std::runtime_error("invalid BAHS record size");
            const int64_t control = int64_t(records + 0x10) + int32_t(d.u32(records + 0x1c));
            if (control < 0) throw std::runtime_error("negative BAHS control offset");
            // BAHS uses 1=fragment, 3=compute; BNSH uses 4 and 5 respectively.
            const unsigned stage = kind == 1 ? 4 : kind == 3 ? 5 : kind == 0 ? 0 : 2;
            emit(d, code_area + d.u32(records + 0x10), d.u32(uint64_t(control) + 0x704),
                 uint64_t(control), d.u32(records + 0x18), stage);
            records += size;
        }
        if (!stop.stop_requested() && records != end) throw std::runtime_error("BAHS records do not fill their area");
    }

    std::vector<uint8_t> yaz0(Bytes d) {
        const size_t size = d.u32(4, true);
        if (!size || size > kMaxExpanded - expanded) throw std::runtime_error("Yaz0 expansion limit (512 MiB)");
        expanded += size;
        std::vector<uint8_t> output(size);
        size_t in = 16, out = 0;
        while (out < size && !stop.stop_requested()) {
            unsigned mask = d.at(in++, 1)[0];
            for (unsigned bit = 0; bit < 8 && out < size; ++bit, mask <<= 1) {
                if (mask & 0x80) output[out++] = d.at(in++, 1)[0];
                else {
                    auto pair = d.at(in, 2); in += 2;
                    const size_t distance = ((pair[0] & 15) << 8 | pair[1]) + 1;
                    size_t length = pair[0] >> 4;
                    length = length ? length + 2 : size_t(d.at(in++, 1)[0]) + 0x12;
                    if (distance > out || length > size - out) throw std::runtime_error("invalid Yaz0 back-reference");
                    while (length--) { output[out] = output[out - distance]; ++out; }
                }
            }
        }
        return output;
    }

    void blob(Bytes d, unsigned depth) {
        if (stop.stop_requested()) return;
        try {
            if (depth > 12) throw std::runtime_error("asset nesting limit");
            if (d.magic(0, "Yaz0", 4)) {
                auto output = yaz0(d);
                if (!stop.stop_requested()) blob({output}, depth + 1);
                return;
            }
            if (d.magic(0, "SARC", 4)) {
                const auto bom = d.u16(6);
                if (bom != 0xfeff && bom != 0xfffe) throw std::runtime_error("invalid SARC byte order");
                const bool big = bom == 0xfffe;
                d = {d.at(0, d.u32(8, big))};
                const uint64_t fat = d.u16(4, big), data = d.u32(12, big);
                if (!d.magic(fat, "SFAT", 4) || d.u16(fat + 4, big) != 12)
                    throw std::runtime_error("invalid SARC SFAT");
                const uint64_t count = d.u16(fat + 6, big), nodes = fat + 12;
                d.at(nodes, count * 16);
                if (nodes + count * 16 > data || data > d.data.size()) throw std::runtime_error("invalid SARC data offset");
                for (uint64_t n = 0; n < count && !stop.stop_requested(); ++n) {
                    const uint64_t begin = d.u32(nodes + 16 * n + 8, big), end = d.u32(nodes + 16 * n + 12, big);
                    if (end < begin) throw std::runtime_error("invalid SARC member size");
                    blob({d.at(data + begin, end - begin)}, depth + 1);
                }
                return;
            }
            // FSHA, BFRES, VFXB/BYML contain self-relative BNSH/BAHS files.
            // Search their validated signatures; no unchecked outer pointers.
            for (size_t at = 0; at < d.data.size() && !stop.stop_requested();) {
                const void* p = std::memchr(d.data.data() + at, 'B', d.data.size() - at);
                if (!p) break;
                at = size_t(static_cast<const uint8_t*>(p) - d.data.data());
                try {
                    if (d.magic(at, "BNSH\0\0\0\0", 8)) bnsh({d.data.subspan(at)});
                    else if (d.magic(at, "BAHS", 4)) bahs({d.data.subspan(at)});
                } catch (const std::exception& e) { ++stats.errors; warning(e.what()); }
                ++at;
            }
        } catch (const std::exception& e) { ++stats.errors; warning(e.what()); }
    }
};
}
ShaderAssetStats scan_shader_asset(std::span<const uint8_t> data, const AssetShader& stage, std::stop_token stop,
                                  const std::function<void(const std::string&)>& warning) {
    Scanner scanner{stage, stop, warning};
    scanner.blob({data}, 0);
    return scanner.stats;
}
} // namespace nx::nvn
