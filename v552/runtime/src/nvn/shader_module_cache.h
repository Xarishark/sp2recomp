// Called only under gpu_lock. Trim between submits, never while assembling stages.
#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <vector>

namespace nx::nvn {
template<class Key, class Handle> class ShaderModuleCache {
public:
    struct Entry { Handle handle{}; uint64_t identity = 0, used = 0; };
private:
    std::map<Key, Entry> entries_;
    std::map<Handle, Entry*> live_;
    uint64_t clock_ = 0, next_identity_ = 0;
public:
    Entry& touch(const Key& key) {
        auto& e = entries_[key];
        if (!e.identity) e.identity = ++next_identity_;
        e.used = ++clock_;
        return e;
    }
    void publish(Entry& e, Handle handle) {
        e.handle = handle;
        if (handle) live_[handle] = &e;
    }
    uint64_t identity(Handle handle) const {
        auto i = live_.find(handle);
        return i == live_.end() ? 0 : i->second->identity;
    }
    size_t live() const { return live_.size(); }
    size_t variants() const { return entries_.size(); }
    // Zero means unlimited. Metadata survives native eviction so recreated
    // variants reuse their compiled GPL libraries even if handles are recycled.
    template<class Destroy> size_t trim(size_t cap, Destroy destroy) {
        if (!cap || live_.size() <= cap) return 0;
        std::vector<Entry*> order;
        order.reserve(live_.size());
        for (auto& [handle, entry] : live_) order.push_back(entry);
        std::sort(order.begin(), order.end(), [](auto a, auto b) { return a->used < b->used; });
        const size_t count = order.size() - cap;
        for (size_t n = 0; n < count; ++n) {
            auto& e = *order[n];
            auto handle = e.handle;
            live_.erase(handle); e.handle = {};
            destroy(handle);
        }
        return count;
    }
};
} // namespace nx::nvn
