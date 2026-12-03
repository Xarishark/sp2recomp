// Diagnostic only: shared ownership must not count one allocation several times.
#pragma once
#include <array>
#include <cstdint>
#include <unordered_map>

namespace nx::nvn {
enum class ImageHolder : unsigned { Texture, Deferred, Reuse, Graveyard, Descriptor, Synthetic, Count };
struct ImageHolderInventory {
    struct Count { uint64_t images = 0, bytes = 0; };
    std::array<Count, unsigned(ImageHolder::Count)> buckets{};
    Count unique;
    std::unordered_map<const void*, uint32_t> masks;
    void add(ImageHolder owner, const void* image, uint64_t bytes) {
        if (!image) return;
        auto [it, inserted] = masks.try_emplace(image, 0);
        const uint32_t bit = 1u << unsigned(owner);
        if (!(it->second & bit)) { ++buckets[unsigned(owner)].images; buckets[unsigned(owner)].bytes += bytes; }
        it->second |= bit;
        if (inserted) { ++unique.images; unique.bytes += bytes; }
    }
};
} // namespace nx::nvn
