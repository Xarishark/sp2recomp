// NX_SHADER_STATS: where a submit's host time goes, for the first-use costs that can stall a frame (docs/nvn/DEBUG.md).
//
// The replay reflects a shader the first time a program uses it (nvn_shaders.cpp), patches and creates a VkShaderModule
// per vertex-input/unwritten-input variant (nvn_pipeline.cpp), and compiles a VkPipeline per state key
// (nvn_pipeline.cpp). On the Switch all of that was ahead of time; here it happens inside nvnQueueSubmitCommands, on
// the thread the frame loop waits for. These counters tell those three costs apart from the replay and the fence wait.
//
// Header-only (the Windows build takes its object list from the Linux one, so a new .cpp would not be compiled). The
// call sites all guard on host_stats_on(), so an unset NX_SHADER_STATS costs a static bool test and nothing else.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace nx::nvn {

struct HostStats {
    // nvn_shaders.cpp: whole first-use path of a hash (file read, reflect_spirv, masks), and its SPIR-V bytes.
    std::atomic<uint64_t> reflect_calls{0}, reflect_ns{0}, reflect_bytes{0};
    // nvn_pipeline.cpp module_of: patched_spirv + NX_CLIP_Z_PATCH + vkCreateShaderModule, per variant.
    std::atomic<uint64_t> module_calls{0}, module_ns{0};
    // graphics_pipeline: p_vkCreateGraphicsPipelines (the driver's compile), and cache traffic.
    std::atomic<uint64_t> pipe_builds{0}, pipe_build_ns{0}, pipe_hits{0}, pipe_evicted{0};
};

inline HostStats g_host_stats;

inline bool host_stats_on() {
    static const bool on = std::getenv("NX_SHADER_STATS") != nullptr;
    return on;
}

struct HostStatsSnapshot {
    uint64_t reflect_calls = 0, reflect_ns = 0, reflect_bytes = 0;
    uint64_t module_calls = 0, module_ns = 0;
    uint64_t pipe_builds = 0, pipe_build_ns = 0, pipe_hits = 0, pipe_evicted = 0;
};

inline HostStatsSnapshot host_stats_snapshot() {
    const HostStats& s = g_host_stats;
    HostStatsSnapshot o;
    o.reflect_calls = s.reflect_calls.load(std::memory_order_relaxed);
    o.reflect_ns = s.reflect_ns.load(std::memory_order_relaxed);
    o.reflect_bytes = s.reflect_bytes.load(std::memory_order_relaxed);
    o.module_calls = s.module_calls.load(std::memory_order_relaxed);
    o.module_ns = s.module_ns.load(std::memory_order_relaxed);
    o.pipe_builds = s.pipe_builds.load(std::memory_order_relaxed);
    o.pipe_build_ns = s.pipe_build_ns.load(std::memory_order_relaxed);
    o.pipe_hits = s.pipe_hits.load(std::memory_order_relaxed);
    o.pipe_evicted = s.pipe_evicted.load(std::memory_order_relaxed);
    return o;
}

}  // namespace nx::nvn
