// Replay-only hint under gpu_lock. Skipped checks would return before any
// submission: the draw counter has not reached the existing chunk threshold.
#pragma once
#include <cstdint>
namespace nx::nvn {
struct FrameChunkGate {
    uint64_t from = 0, interval = 0;
    bool enabled = true;
    bool due(uint64_t draws) const { return enabled && draws - from >= interval; }
    void reset() { from = interval = 0; enabled = true; }
    void stop() { enabled = false; }
    void arm(uint64_t first, uint64_t count) {
        enabled = true;
        from = first;
        // Preserve the original UINT64_MAX first-call sentinel even on wrap.
        interval = first == UINT64_MAX ? 0 : count;
    }
};
extern FrameChunkGate g_frame_chunk_gate;
}
