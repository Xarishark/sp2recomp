// Compact exclusively-owned recording arrays BEFORE publishing a command list.
#pragma once
#include <cstdint>
#include <new>
#include <vector>

namespace nx::nvn {
template<class T> uint64_t compact_recorded_vector(std::vector<T>& values) {
    const size_t capacity = values.capacity(), size = values.size();
    const uint64_t waste = uint64_t(capacity - size) * sizeof(T);
    // Avoid allocation/copy churn on small or nearly full vectors.
    if (waste < 4096 || capacity - size <= size / 8) return 0;
    try { values.shrink_to_fit(); }
    catch (const std::bad_alloc&) { return 0; } // optimization only; keep valid recording
    return uint64_t(capacity - values.capacity()) * sizeof(T);
}
template<class List> uint64_t compact_recorded_list(List& list) {
    uint64_t saved = compact_recorded_vector(list.cmds);
    for (auto& blob : list.blobs) saved += compact_recorded_vector(blob);
    saved += compact_recorded_vector(list.blobs);
    saved += compact_recorded_vector(list.textures);
    return saved;
}
} // namespace nx::nvn
