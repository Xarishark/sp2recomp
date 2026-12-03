#pragma once
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
namespace shader_fixture {
using Blob = std::vector<uint8_t>;
inline void word(Blob& d, size_t at, uint64_t value, unsigned bytes = 4, bool big = false) {
    assert(at <= d.size() && bytes <= d.size() - at);
    for (unsigned n = 0; n < bytes; ++n) d[at + n] = uint8_t(value >> (8 * (big ? bytes - n - 1 : n)));
}
inline void magic(Blob& d, size_t at, const char* value, size_t size) {
    assert(at <= d.size() && size <= d.size() - at); std::memcpy(d.data() + at, value, size);
}
inline void shader(Blob& d, size_t ctrl, size_t code, unsigned kind, unsigned seed) {
    word(d, ctrl, 0x98761234); word(d, ctrl + 0x6f8, 4); word(d, ctrl + 0x700, 8);
    word(d, ctrl + 0x704, 8); word(d, ctrl + 0x708, 4);
    word(d, code, kind == 5 ? 0x12345679 : 0x12345678);
    word(d, code + 4, ((kind == 0 ? 1 : 5) << 10) | (seed & 255));
    if (kind == 5) { word(d, ctrl + 0x748, 1); word(d, ctrl + 0x74c, 1); word(d, ctrl + 0x750, 1); }
}
inline Blob bnsh(unsigned kind = 0, unsigned seed = 0) {
    Blob d(0xb00);
    magic(d, 0, "BNSH\0\0\0\0", 8); word(d, 0x1c, d.size()); word(d, 0x16, 0x40, 2);
    magic(d, 0x40, "grsc", 4); word(d, 0x50, 4, 2); word(d, 0x5c, 1); word(d, 0x60, 0x100, 8);
    word(d, 0x110, 0x140, 8); word(d, 0x148 + 8 * kind, 0x180, 8);
    word(d, 0x188, 0x200, 8); word(d, 0x190, 0xa80, 8); word(d, 0x198, 8); word(d, 0x19c, 0x848);
    shader(d, 0x200, 0xa80, kind, seed);
    return d;
}
inline Blob bahs(unsigned kind = 4) {
    Blob d(0xa08);
    magic(d, 0, "BAHS", 4); word(d, 4, 9); word(d, 8, d.size());
    word(d, 0x14, 0x40); word(d, 0x18, 8); word(d, 0x1c, 0xa00);
    word(d, 0x40, 0x28); word(d, 0x44, 1); word(d, 0x48, 0x20);
    word(d, 0x4c, kind == 4 ? 1 : kind == 5 ? 3 : 0);
    word(d, 0x60, 0x848); word(d, 0x64, 0x100 - 0x58);
    shader(d, 0x100, 0xa00, kind, 3);
    return d;
}
inline Blob sarc(const Blob& child, bool big = false) {
    Blob d(0x40 + child.size());
    magic(d, 0, "SARC", 4); word(d, 4, 0x14, 2, big); word(d, 6, 0xfeff, 2, big);
    word(d, 8, d.size(), 4, big); word(d, 12, 0x40, 4, big);
    magic(d, 0x14, "SFAT", 4); word(d, 0x18, 12, 2, big); word(d, 0x1a, 1, 2, big);
    word(d, 0x2c, child.size(), 4, big); magic(d, 0x30, "SFNT", 4); word(d, 0x34, 8, 2, big);
    std::memcpy(d.data() + 0x40, child.data(), child.size());
    return d;
}
inline Blob yaz0(const Blob& child) {
    Blob d(16); magic(d, 0, "Yaz0", 4); word(d, 4, child.size(), 4, true);
    for (size_t at = 0; at < child.size();) {
        d.push_back(0xff);
        for (unsigned n = 0; n < 8 && at < child.size(); ++n) d.push_back(child[at++]);
    }
    return d;
}
} // namespace shader_fixture
