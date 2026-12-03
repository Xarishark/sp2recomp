// Memory guard (Windows), as memguard_mac.cpp: the process's private commit (PrivateUsage: the guest heap, host
// allocations and what the GPU driver commits for us; with an integrated GPU that includes its "video" memory) is
// checked every 250 ms; past NX_MEM_LIMIT_GB (default 8) the process ends at once, so a leak can never push the
// machine into swap (one reached 85 GB on the Mac). The footprint is logged every 30 s so growth shows early.
// NX_MEMGUARD_STANDALONE: only the helpers, for tests/memguard_test.cpp.
#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#ifndef NX_MEMGUARD_STANDALONE
#include <nx/runtime.h>

#include "platform.h"
#endif

namespace nx::plat {

// Bytes of private memory committed by this process (0 if the query fails).
uint64_t memory_footprint() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        return 0;
    return uint64_t(pmc.PrivateUsage);
}

// NX_MEM_LIMIT_GB's value in GB: a positive number, else 8.
double memory_limit_gb(const char* env) {
    double gb = env ? std::atof(env) : 0.0;
    return gb > 0 ? gb : 8.0;
}

bool memory_guard_should_stop(uint64_t footprint, uint64_t limit, uint64_t available) {
    return footprint > limit || available < (2ull << 30);
}

#ifndef NX_MEMGUARD_STANDALONE

// PATCH-MEMORY-ACCOUNTING: committed bytes in a guest range (VirtualQuery walks the regions).
static uint64_t committed_in(uint64_t start, uint64_t size) {
    uint64_t total = 0, a = start;
    while (a < start + size) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi) || !mbi.RegionSize) break;
        if (mbi.State == MEM_COMMIT) total += mbi.RegionSize;
        a += mbi.RegionSize;
    }
    return total;
}

void start_memory_guard() {
    const double gb = memory_limit_gb(std::getenv("NX_MEM_LIMIT_GB"));
    const uint64_t limit = uint64_t(gb * double(1ull << 30));
    log("memory: guard on, limit %.1f GB (NX_MEM_LIMIT_GB), minimum 2 GB free system RAM", gb);
    std::thread([limit, gb] {
        plat::set_thread_name("memguard");
        uint64_t ticks = 0, peak = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            MEMORYSTATUSEX ms{sizeof ms};
            if (!GlobalMemoryStatusEx(&ms)) {
                log("memory: cannot query free system RAM: stopping safety test");
                std::fflush(nullptr);
                TerminateProcess(GetCurrentProcess(), 3);
            }
            uint64_t f = memory_footprint();
            if (f > peak) peak = f;
            if (++ticks % 120 == 0)  // PATCH-MEMORY-ACCOUNTING: split out the guest heap's commit
                log("memory: %.2f GB (peak %.2f GB, limit %.1f GB) [guest heap %.2f GB committed]",
                    double(f) / double(1ull << 30), double(peak) / double(1ull << 30), gb,
                    double(committed_in(kHeapBase, kHeapMax)) / double(1ull << 30));
            if (memory_guard_should_stop(f, limit, ms.ullAvailPhys)) {
                PROCESS_MEMORY_COUNTERS_EX pmc{};
                pmc.cb = sizeof pmc;
                if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
                    log("memory: stopping snapshot: guest heap %.2f GB committed, process working set %.2f GB, host free %.2f GB",
                        double(committed_in(kHeapBase, kHeapMax)) / double(1ull << 30),
                        double(pmc.WorkingSetSize) / double(1ull << 30), double(ms.ullAvailPhys) / double(1ull << 30));
                char msg[160];
                if (f > limit)
                    std::snprintf(msg, sizeof msg, "memory: %.2f GB is over the %.1f GB limit (NX_MEM_LIMIT_GB): stopping",
                                  double(f) / double(1ull << 30), gb);
                else
                    std::snprintf(msg, sizeof msg, "memory: %.2f GB free system RAM is below the 2 GB safety floor: stopping",
                                  double(ms.ullAvailPhys) / double(1ull << 30));
                log("%s", msg);
                std::fprintf(stderr, "%s\n", msg);
                std::fflush(nullptr);
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }
    }).detach();
}

#endif

uint64_t memguard_overlap_ns(uint64_t, uint64_t) { return 0; }

}  // namespace nx::plat
