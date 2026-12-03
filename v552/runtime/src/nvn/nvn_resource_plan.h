// Immutable shader-binding lists and the published CPU texture-write range. No Vulkan state is cached here.
#pragma once
#include <atomic>
#include <utility>
#include "nvn_shaders.h"

namespace nx::nvn {
using ProgramBinding = std::pair<const ShaderInfo*, const DescriptorBinding*>;
struct ProgramBindingPlan {
    std::vector<ProgramBinding> textures, buffers, storage_buffers, images;
};
// ShaderInfo/reflection is immutable for the lifetime of the existing ProgramLayout cache.
// Preserve stage order and duplicate bindings; each draw still resolves all bound resources live.
inline ProgramBindingPlan program_binding_plan(const std::vector<const ShaderInfo*>& stages) {
    ProgramBindingPlan plan;
    for (const ShaderInfo* s : stages)
        for (const DescriptorBinding& b : s->refl.bindings) {
            if (b.set == 2) plan.textures.emplace_back(s, &b);
            if (b.set == 3) plan.images.emplace_back(s, &b);
            if (b.set < 2) {
                plan.buffers.emplace_back(s, &b);
                if (b.nvn.source == NvnSource::StorageBuffer) plan.storage_buffers.emplace_back(s, &b);
            }
        }
    return plan;
}

struct TextureDirtyRange {
    bool dirty = false;
    uint64_t lo = 0, hi = UINT64_MAX;
};
inline TextureDirtyRange consume_texture_dirty(std::atomic<bool>& dirty,
                                              std::atomic<uint64_t>& lo, std::atomic<uint64_t>& hi) {
    // mark_dirty publishes true after merging bounds. A clean texture needs no atomic writes;
    // leave any concurrently prepared but unpublished range for its next dirty publication.
    if (!dirty.load(std::memory_order_acquire) || !dirty.exchange(false)) return {};
    TextureDirtyRange range{true, lo.exchange(UINT64_MAX), hi.exchange(0)};
    if (range.hi <= range.lo) range.lo = 0, range.hi = UINT64_MAX;
    return range;
}
}  // namespace nx::nvn
