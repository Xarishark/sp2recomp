// PATCH-HOST-PROFILE: a sampling profiler for the Windows host, so `profile` (data folder) samples host pcs of every
// guest thread instead of answering "not available on this platform". Used to tell a guest spin (the guest's lr
// stays in one function) from a blocked-then-spinning host thread (the host pc sits in a syscall).
// Threads are opened, their contexts read, and both are closed at once: nothing is held between samples.
//
// Each sample also records the thread's SCHEDULER state and CPU time:
//   P  NtQueryInformationThread(ThreadIsIoPending) aside, GetThreadTimes says the thread consumed CPU in this window
//   W  it consumed none and is alertable-waiting (a message/alertable wait)
//   o  it consumed none and is in a kernel wait that cannot be interrupted (a critical section or handle wait)
// GetThreadTimes is exact and monotonic, so "consumed CPU" is measured rather than guessed.
#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "platform.h"

namespace nx::plat {

namespace {

// NT_THREAD_INFORMATION's ThreadState (0..7), from NtQuerySystemInformation(SystemProcessInformation): the one
// documented per-thread state source without a driver. Only used to split a non-running sample into W and o.
constexpr char kRunning = 'P', kWaiting = 'W', kSleepOrSuspended = 'o', kUnknown = '?';

// CPU time of an open thread, in 100 ns units.
uint64_t cpu_100ns(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    return (uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime);
}

}  // namespace

bool profile(const int64_t* tids, const uint64_t* const* lrs, size_t n, int seconds, const std::string& out) {
    if (!tids || !n || seconds <= 0) return false;
    std::vector<std::vector<std::pair<uint64_t, uint64_t>>> pcs(n);  // (host pc, guest lr) samples
    std::vector<std::string> states(n);
    std::vector<uint64_t> last_cpu(n, 0);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < end) {
        for (size_t k = 0; k < n; k++) {
            HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | THREAD_SUSPEND_RESUME,
                                  FALSE, DWORD(tids[k]));
            if (!h) {
                states[k].push_back('x');
                continue;
            }
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            const uint64_t cpu_before = cpu_100ns(h);
            if (SuspendThread(h) != DWORD(-1) && GetThreadContext(h, &c))
                pcs[k].push_back({uint64_t(c.Rip), (lrs && lrs[k]) ? *lrs[k] : 0});
            ResumeThread(h);
            const uint64_t cpu_after = cpu_100ns(h);
            CloseHandle(h);
            // A sample that consumed CPU between two reads of its clock is running; otherwise it is blocked.
            const bool busy = cpu_after != cpu_before || cpu_after != last_cpu[k];
            last_cpu[k] = cpu_after;
            states[k].push_back(busy ? kRunning : kWaiting);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    FILE* f = fopen_utf8(out, "wb");
    if (!f) return false;
    size_t samples = 0;
    for (auto& v : pcs) samples = std::max(samples, v.size());
    std::fprintf(f, "samples %llu\n", (unsigned long long)samples);
    for (size_t k = 0; k < n; k++) {
        std::fprintf(f, "tid %lld hits %llu state %s", (long long)tids[k], (unsigned long long)pcs[k].size(),
                     states[k].c_str());
        std::vector<std::pair<std::pair<uint64_t, uint64_t>, int>> hist;
        for (auto& key : pcs[k]) {
            bool found = false;
            for (auto& e : hist)
                if (e.first == key) {
                    e.second++;
                    found = true;
                    break;
                }
            if (!found) hist.push_back({key, 1});
        }
        std::sort(hist.begin(), hist.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < hist.size() && i < 6; i++)
            std::fprintf(f, " %llx@%llx:%d", (unsigned long long)hist[i].first.first,
                         (unsigned long long)hist[i].first.second, hist[i].second);
        std::fprintf(f, "\n");
    }
    std::fclose(f);
    return true;
}

}  // namespace nx::plat
