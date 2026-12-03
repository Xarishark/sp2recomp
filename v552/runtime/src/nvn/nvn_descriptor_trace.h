// Opt-in, bounded numeric descriptor-cache trace. Record/save only under the existing GPU lock.
// The close-window pipeline-cache hook saves once; no gameplay file I/O, clocks, GPU calls or extra locks.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <type_traits>
namespace nx::nvn {
constexpr size_t kDescriptorTraceCapacity = 1u << 17;
struct DescriptorTraceKey {
    uint64_t memory = 0;
    uint32_t format = 0, width = 0, height = 0, depth = 0, levels = 0, target = 0, samples = 0, swizzle = 0;
};
enum class DescriptorTraceKind : uint32_t { Reset = 0, Query = 1, Fill = 2 };
enum class DescriptorTraceOutcome : uint32_t { FrontHit = 0, TreeHit = 1, ResolvedCached = 2, Uncached = 3 };
struct DescriptorTraceEvent {
    uint64_t frame = 0;
    DescriptorTraceKey key;
    DescriptorTraceKind kind = DescriptorTraceKind::Reset;
    DescriptorTraceOutcome outcome = DescriptorTraceOutcome::Uncached;
};
struct DescriptorTraceHeader {
    char magic[8] = {'S','P','2','D','C','0','1',0};
    uint32_t version = 1, event_size = sizeof(DescriptorTraceEvent);
    uint64_t count = 0, total = 0;
    uint32_t sample_period = 16, reserved = 0;
};
static_assert(sizeof(DescriptorTraceKey) == 40 && sizeof(DescriptorTraceEvent) == 56);
static_assert(sizeof(DescriptorTraceHeader) == 40 && std::is_trivially_copyable_v<DescriptorTraceEvent>);
class DescriptorCacheTrace {
    std::string path_;
    std::unique_ptr<DescriptorTraceEvent[]> events_;
    uint64_t total_ = 0;
    bool sealed_ = false;
    uint32_t sample_period_ = 16;
public:
    explicit DescriptorCacheTrace(const char* path, uint32_t period = 16) : path_(path ? path : ""), sample_period_(period) {}
    void record(const DescriptorTraceEvent& event) {
        if (path_.empty() || sealed_) return;
        if (!events_) events_ = std::make_unique<DescriptorTraceEvent[]>(kDescriptorTraceCapacity);
        events_[size_t(total_) & (kDescriptorTraceCapacity - 1)] = event;
        ++total_;
    }
    uint64_t total() const { return total_; }
    size_t retained() const { return size_t(std::min<uint64_t>(total_, kDescriptorTraceCapacity)); }
    bool allocated() const { return bool(events_); }
    bool save() { // The caller serializes with record via gpu_lock(). Never called during gameplay.
        if (sealed_ || path_.empty()) return true;
        FILE* file = std::fopen(path_.c_str(), "wb");
        if (!file) return false;
        DescriptorTraceHeader header;header.count = retained();header.total = total_;header.sample_period = sample_period_;
        bool ok = std::fwrite(&header, sizeof header, 1, file) == 1;
        if (header.count) {
            const size_t first = total_ >= kDescriptorTraceCapacity ? size_t(total_) & (kDescriptorTraceCapacity - 1) : 0;
            const size_t n = std::min<size_t>(size_t(header.count), kDescriptorTraceCapacity - first);
            ok = std::fwrite(events_.get() + first, sizeof(DescriptorTraceEvent), n, file) == n && ok;
            const size_t rest = size_t(header.count) - n;
            if (rest) ok = std::fwrite(events_.get(), sizeof(DescriptorTraceEvent), rest, file) == rest && ok;
        }
        if (std::fclose(file)) ok = false;
        sealed_ = ok;
        return ok;
    }
};
inline bool descriptor_cache_trace_on() {
    static const bool on = [] {const char* p = std::getenv("NX_DESCRIPTOR_CACHE_TRACE");return p && *p;}();
    return on;
}
inline bool descriptor_cache_trace_sample(uint64_t frame) { return descriptor_cache_trace_on() && (frame & 15) == 0; }
inline DescriptorCacheTrace& descriptor_cache_trace() {
    static DescriptorCacheTrace trace(std::getenv("NX_DESCRIPTOR_CACHE_TRACE"));
    return trace;
}
inline void descriptor_cache_trace_reset(uint64_t frame) {
    if (descriptor_cache_trace_sample(frame)) descriptor_cache_trace().record({frame, {}, DescriptorTraceKind::Reset});
}
} // namespace nx::nvn
