// PATCH-TIMER-RESOLUTION: a 1 ms system timer on Windows, for the life of the process.
//
// std::this_thread::sleep_for() on Windows rounds every wait up to the system timer's period, which is 15.6 ms
// unless a process asks for more (Win8+: timeBeginPeriod(1) makes it 1 ms). The runtime sleeps in sub-millisecond
// steps all over the place: frame pacing (nvn_queue.cpp pace_present), the audio render thread (every 5 ms), the
// vsync thread, SleepThread(0) yields, the janitor's spin. At 15.6 ms every one of those waits became at least
// 15.6 ms, which is what held Splatoon 2 at several seconds per frame with its threads taking turns on one tick.
//
// Included by platform_win.cpp and memguard_win.cpp (both call it from a static initialiser).
#pragma once

#include <windows.h>
#include <mmsystem.h>

namespace nx::plat {

inline void raise_timer_resolution() {
    static const bool once = [] {
        timeBeginPeriod(1);
        return true;
    }();
    (void)once;
}

}  // namespace nx::plat
