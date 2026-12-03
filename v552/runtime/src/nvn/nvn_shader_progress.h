// Cheap UI snapshots of background Maxwell translation, not Vulkan pipeline builds.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cwchar>
namespace nx::nvn {
struct ShaderCompileStats {
    uint32_t queued = 0, active = 0, workers = 0;
    uint64_t completed = 0, failed = 0;
};
// Reads only atomics: no cache construction, disk I/O or render/cache lock.
ShaderCompileStats shader_compile_stats();
inline unsigned shader_worker_limit(const char* setting, unsigned cpus) {
    // Half the detected logical processors; retain one worker on small/unknown CPUs.
    const unsigned half = cpus / 2;
    const unsigned automatic = half == 0 ? 1 : (half > 64 ? 64 : half);
    if (!setting || !*setting) return automatic;
    unsigned requested = 0;
    for (const char* p = setting; *p; ++p) {
        if (*p < '0' || *p > '9') return automatic;
        requested = requested * 10 + unsigned(*p - '0');
        if (requested > 64) return automatic;
    }
    return requested ? requested : automatic;
}
inline void format_shader_progress(wchar_t* out, size_t count, const ShaderCompileStats& s) {
    if (!count) return;
    std::swprintf(out, count, L"\nShaders: %u/%u compiling | %u queued\nBuilt: %llu | failed: %llu",
        unsigned(s.active), unsigned(s.workers), unsigned(s.queued),
        static_cast<unsigned long long>(s.completed), static_cast<unsigned long long>(s.failed));
    out[count - 1] = 0;
}
}  // namespace nx::nvn
