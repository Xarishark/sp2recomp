// mingw-w64's <time.h> defines clock_gettime() as an always_inline wrapper around clock_gettime64(), which the
// UCRT/LLVM-MinGW CRTs do not provide. The runtime only uses it for frame statistics (frame_stats.cpp), so this
// small translation unit supplies the three clocks that appear in the code, on top of the Win32 primitives.
#include <ctime>
#include <windows.h>

extern "C" int clock_gettime64(int clock_id, struct _timespec64* tp) {
    if (!tp) return -1;
    unsigned long long ns = 0;
    switch (clock_id) {
        case CLOCK_REALTIME: {
            FILETIME ft;
            GetSystemTimePreciseAsFileTime(&ft);
            ULARGE_INTEGER u;
            u.LowPart = ft.dwLowDateTime;
            u.HighPart = ft.dwHighDateTime;
            ns = u.QuadPart * 100ull - 11644473600000000000ull;  // FILETIME counts 100 ns from 1601, POSIX from 1970
            break;
        }
        case CLOCK_THREAD_CPUTIME_ID: {
            FILETIME create, exit, kernel, user;
            if (!GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user)) return -1;
            auto units = [](const FILETIME& f) {
                return ((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime;
            };
            ns = (units(kernel) + units(user)) * 100ull;
            break;
        }
        default: {  // CLOCK_MONOTONIC and friends: the performance counter
            LARGE_INTEGER freq, count;
            if (!QueryPerformanceFrequency(&freq) || !freq.QuadPart || !QueryPerformanceCounter(&count)) return -1;
            ns = (unsigned long long)((double)count.QuadPart * 1e9 / (double)freq.QuadPart);
            break;
        }
    }
    tp->tv_sec = (long long)(ns / 1000000000ull);
    tp->tv_nsec = (long)(ns % 1000000000ull);
    return 0;
}
