// Opt-in sampled HOST elapsed time, under the existing GPU lock. No Vulkan calls.
#pragma once
#include <array>
#include <cstdint>
#include <cstdlib>
#include <nx/runtime.h>
#include "platform.h"

namespace nx::nvn {
enum class CpuReplayStage : unsigned {
    Traversal, StateCommands, DrawSetup, Resources, Descriptors, VertexIndex,
    Pipelines, DriverCommands, Passes, Transfers,
    ImageLookup, TextureReady, TextureContents, TextureView, ViewLookup,
    HandleResolve, BufferPrepare, UploadReuse, GpuAddressLookup, ConstantBlockLookup,
    DescriptorResolve, DescriptorUpdate, DescriptorBind, ProgramLookup, ProgramLayoutLookup, Count
};
constexpr unsigned kCpuReplayStages = unsigned(CpuReplayStage::Count);
struct CpuReplayTotals {
    std::array<uint64_t, kCpuReplayStages> ns{}, calls{};
    uint64_t frames = 0, submits = 0, last_frame = UINT64_MAX;
};
inline CpuReplayTotals g_cpu_replay_totals;
inline thread_local bool t_cpu_replay_sample = false;
class CpuReplayScope;
inline thread_local CpuReplayScope* t_cpu_replay_scope = nullptr;
inline bool cpu_replay_profile_on() {
    static const bool on = [] {
        const char* e = std::getenv("NX_CPU_REPLAY_PROFILE");
        return e && e[0] == '1';
    }();
    return on;
}
class CpuReplaySession {
    bool saved_;
public:
    explicit CpuReplaySession(uint64_t frame) : saved_(t_cpu_replay_sample) {
        t_cpu_replay_sample = cpu_replay_profile_on() && frame && frame % 8 == 0;
        if (t_cpu_replay_sample) {
            auto& total = g_cpu_replay_totals;
            ++total.submits;
            if (total.last_frame != frame) ++total.frames, total.last_frame = frame;
        }
    }
    ~CpuReplaySession() { t_cpu_replay_sample = saved_; }
    CpuReplaySession(const CpuReplaySession&) = delete;
};
class CpuReplayScope {
    CpuReplayStage stage_;
    CpuReplayScope* parent_ = nullptr;
    uint64_t start_ = 0, children_ = 0;
    bool active_ = false;
public:
    explicit CpuReplayScope(CpuReplayStage stage) : stage_(stage) {
        if (!t_cpu_replay_sample) return;
        active_ = true;
        parent_ = t_cpu_replay_scope;
        start_ = plat::monotonic_ns();
        t_cpu_replay_scope = this;
    }
    ~CpuReplayScope() {
        if (!active_) return;
        const uint64_t elapsed = plat::monotonic_ns() - start_;
        const auto index = unsigned(stage_);
        g_cpu_replay_totals.ns[index] += elapsed >= children_ ? elapsed - children_ : 0;
        ++g_cpu_replay_totals.calls[index];
        if (parent_) parent_->children_ += elapsed;
        t_cpu_replay_scope = parent_;
    }
    CpuReplayScope(const CpuReplayScope&) = delete;
};
inline void cpu_replay_profile_log(uint64_t presented_frames) {
    if (!cpu_replay_profile_on()) return;
    auto& t = g_cpu_replay_totals;
    uint64_t total = 0;
    for (auto ns : t.ns) total += ns;
    const double denominator = t.frames ? double(t.frames) : 1.0;
    nx::log("cpu replay: sampled %llu frames / %llu presented, %llu submits; %.3f ms/sample-frame exclusive host time (period 8; includes lock waits)",
        (unsigned long long)t.frames, (unsigned long long)presented_frames,
        (unsigned long long)t.submits, double(total) / denominator / 1e6);
    constexpr const char* names[] = {"traversal", "state commands", "draw setup", "resources",
        "descriptors", "vertex/index staging", "pipeline lookup/build", "driver bind/draw",
        "pass setup/end", "texture transfer encoding",
        "image resolution", "texture readiness", "texture contents", "sampled view", "image view lookup",
        "texture handle resolution", "buffer preparation", "upload reuse/copy", "GPU address translation", "driver constant lookup",
        "descriptor cache lookup", "native descriptor updates", "native descriptor binds", "program shader snapshot", "program layout lookup"};
    static_assert(sizeof names / sizeof *names == kCpuReplayStages);
    for (unsigned n = 0; n < kCpuReplayStages; ++n)
        nx::log("cpu replay: %.3f ms/sample-frame %s; %llu scopes", double(t.ns[n]) / denominator / 1e6,
                names[n], (unsigned long long)t.calls[n]);
    t = {};
}
} // namespace nx::nvn
