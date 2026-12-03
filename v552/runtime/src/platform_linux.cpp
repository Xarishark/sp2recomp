// platform_linux.cpp -- the host layer the MIT runtime needs, for Linux.
//
// The runtime's own header (runtime/src/platform.h) says: "What the runtime needs from the host OS.
// platform_win.cpp and platform_android.cpp implement it." There is no Linux implementation -- the
// project's README says so explicitly ("Linux is not ported yet, but close ... What is missing is a
// platform_linux.cpp (window, input, audio) and a memguard_linux.cpp").
//
// A link of the full Splatoon 2 tree measured exactly 26 nx::plat::* symbols missing, which is this
// file. That measurement is in RECOMP_LINK_RESULT.md.
//
// DESIGN
//   Real implementations for everything the CPU/runtime path needs: memory reservation at fixed
//   guest addresses, threads, time, file I/O, logging, and an entry point.
//   HONEST STUBS for display, input, audio and perf, which are Android/PC-specific and which this
//   goal explicitly excludes (no GPU, no window, no shaders).
//
// NOT stubbed here: write_watch_*, which runtime/src/write_watch.cpp already implements with POSIX
// page protection -- that works on Linux, and duplicating it produced "multiple definition" errors.
#include "platform.h"

#include <cerrno>
#include <dlfcn.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace nx::plat {

// ---- memory: fixed-address reservations ---------------------------------------------------
bool reserve(uint64_t addr, uint64_t size) {
    void* p = mmap(reinterpret_cast<void*>(addr), size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    return reinterpret_cast<uint64_t>(p) == addr;
}

bool commit(uint64_t addr, uint64_t size) {
    // "Make [addr, addr+size) read/write" must WORK EVEN IF NOTHING IS MAPPED THERE YET -- the
    // loader commits module memory without a preceding reserve on this path, and a bare mprotect
    // then fails with ENOMEM ("FATAL: cannot commit module main", observed on the first run).
    // So: try mprotect first (cheap, respects an earlier PROT_NONE reservation), and if that fails,
    // install the mapping outright.
    if (mprotect(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE) == 0) return true;
    void* p = mmap(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return p != MAP_FAILED && reinterpret_cast<uint64_t>(p) == addr;
}

void decommit(uint64_t addr, uint64_t size) {
    (void)madvise(reinterpret_cast<void*>(addr), size, MADV_DONTNEED);
    (void)mprotect(reinterpret_cast<void*>(addr), size, PROT_NONE);
}

// ---- threads and time ---------------------------------------------------------------------
void start_thread(ThreadFn fn, void* arg, size_t stack_size) {
    (void)stack_size;
    std::thread t([fn, arg] { fn(arg); });
    t.detach();
}

void exit_thread() { pthread_exit(nullptr); }
void exit_process(int code) { std::exit(code); }

void sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    timespec ts;
    ts.tv_sec = static_cast<time_t>(ns / 1000000000);
    ts.tv_nsec = static_cast<long>(ns % 1000000000);
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

void yield() { std::this_thread::yield(); }

void set_thread_name(const char* name) {
    if (name == nullptr) return;
    char buf[16];
    std::strncpy(buf, name, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    (void)pthread_setname_np(pthread_self(), buf);
}

int64_t current_thread_id() { return static_cast<int64_t>(gettid()); }

bool profile(const int64_t* tids, const uint64_t* const* guest_lr, size_t count, int seconds,
             const std::string& path) {
    (void)tids; (void)guest_lr; (void)count; (void)seconds; (void)path;
    return false;
}

// PATCH-NATIVE-CENSUS: the Windows host's own thread census; nothing to do where there is none.
void native_threads_report(int ms) { (void)ms; }
void native_thread_note(int32_t host_tid, const char* what) { (void)host_tid; (void)what; }

// PATCH-CPU-ACCOUNTING: CPU time of the whole process (100 ns units), from /proc/self/stat's utime+stime, which are
// in clock ticks. Linux does not sample-clock the guest threads here, so this is the only cheap CPU read.
bool process_cpu_100ns(uint64_t& out) {
    FILE* f = std::fopen("/proc/self/stat", "r");
    if (!f) return false;
    char buf[512];
    size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = 0;
    // Fields after the (comm) that may contain spaces: utime is field 14, stime 15 (1-based).
    const char* p = std::strrchr(buf, ')');
    if (!p) return false;
    unsigned long long vals[13] = {};
    int got = std::sscanf(p + 1, "%*c %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &vals[0],
                          &vals[1], &vals[2], &vals[3], &vals[4], &vals[5], &vals[6], &vals[7], &vals[8], &vals[9],
                          &vals[10], &vals[11], &vals[12]);
    if (got < 12) return false;
    const unsigned long long ticks = vals[11] + vals[12];  // utime, stime
    out = ticks * (1000000000ull / 100ull) / uint64_t(sysconf(_SC_CLK_TCK));  // ticks -> ns -> 100 ns units
    return true;
}

uint64_t monotonic_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// ---- files --------------------------------------------------------------------------------
FILE* fopen_utf8(const std::string& path, const char* mode) { return std::fopen(path.c_str(), mode); }
int64_t ftell64(FILE* f) { return static_cast<int64_t>(ftello(f)); }
int fseek64(FILE* f, int64_t off, int origin) { return fseeko(f, static_cast<off_t>(off), origin); }

uint64_t read_at(FILE* f, int64_t off, void* buf, uint64_t size) {
    if (f == nullptr || buf == nullptr) return 0;
    ssize_t n = pread(fileno(f), buf, static_cast<size_t>(size), static_cast<off_t>(off));
    return n > 0 ? static_cast<uint64_t>(n) : 0;
}

bool make_dirs(const std::string& path) {
    if (path.empty()) return false;
    std::string acc;
    for (size_t i = 0; i < path.size(); ++i) {
        acc.push_back(path[i]);
        const bool last = (i + 1 == path.size());
        if (path[i] == '/' || last) {
            if (acc == "/" || acc.empty()) continue;
            if (mkdir(acc.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

// ---- output -------------------------------------------------------------------------------
void log_line(const char* line) {
    if (line == nullptr) return;
    std::fputs(line, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

uint64_t log_pos() {
    static uint64_t written = 0;
    return written;  // only the Windows runtime's line offsets are used by the probes (platform_win.cpp)
}

std::string data_root() {
    const char* env = std::getenv("NX_DATA");
    return env != nullptr ? std::string(env) : std::string("private");
}

std::string setting(const std::string& key) {
    std::string name = "NX_";
    for (char c : key) name.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    const char* env = std::getenv(name.c_str());
    return env != nullptr ? std::string(env) : std::string();
}

// ---- display and input -- STUBS -----------------------------------------------------------
void* create_window() { return nullptr; }
void release_window(void* w) { (void)w; }
uint64_t window_generation() { return 0; }
bool window_minimized() { return false; }  // no window to minimize; vk_swapchain waits on this
void window_size(uint32_t& w, uint32_t& h) { w = 1280; h = 720; }
void screen_size(uint32_t& w, uint32_t& h) { w = 1280; h = 720; }
float default_render_scale() { return 1.0f; }
void read_pad(PadState& p) { p = PadState{}; }
// PATCHED (round 16): touch_overlay, perf_hint_*, gpu_turbo, frame_thread_tick/frame_presented,
// thread_counters and input_script are implemented by the shared files (touch_layout.cpp, perf_hint.cpp,
// frame_stats.cpp, input_script.cpp) on Linux as on Windows -- stubs here were duplicate definitions.

// NX_HEADLESS=1: nothing presented (frames still render; NX_DUMP_FRAMES still writes them). Same as Windows.
bool headless() {
    static const bool on = std::getenv("NX_HEADLESS") != nullptr;
    return on;
}

// memguard_android.cpp has the real one; zero elsewhere (platform.h).
uint64_t memguard_overlap_ns(uint64_t from, uint64_t to) { (void)from; (void)to; return 0; }

// ---- Vulkan loader and surface --------------------------------------------------------------
// The loader at run time, as platform_win.cpp does with vulkan-1.dll; the port never links Vulkan.
void* vulkan_get_instance_proc_addr() {
    static void* p = [] {
        void* m = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        return m ? dlsym(m, "vkGetInstanceProcAddr") : nullptr;
    }();
    return p;
}

// VK_EXT_headless_surface: a real surface with no window system. Both ICDs on this box (lavapipe,
// gfxstream) support it, so a surface -- and therefore the present-capable queue nvn_vk wants -- exists
// without a display. vulkan_create_surface below makes the matching surface.
const char* vulkan_surface_extension() { return "VK_EXT_headless_surface"; }

int vulkan_create_surface(void* instance, void* native_window, uint64_t* surface, void* gipa) {
    (void)native_window;  // headless: there is no window to attach to
    auto gipa_fn = reinterpret_cast<void* (*)(void*, const char*)>(gipa);
    auto create = reinterpret_cast<int (*)(void*, const void*, const void*, uint64_t*)>(
        gipa_fn(instance, "vkCreateHeadlessSurfaceEXT"));
    *surface = 0;
    if (create == nullptr) return -3;  // VK_ERROR_INITIALIZATION_FAILED
    // VkHeadlessSurfaceCreateInfoEXT{ sType=1000257000, pNext, flags } -- without the header, spelled out.
    struct { uint32_t sType; const void* pNext; uint32_t flags; } ci = {1000257000u, nullptr, 0u};
    uint64_t s = 0;
    int r = create(instance, &ci, nullptr, &s);
    *surface = s;
    return r;
}

// ---- audio -- STUB, and honestly so -------------------------------------------------------
// platform.h says audio_submit returning false means "no device (caller paces itself)". Opening NO
// device is the correct headless behaviour: the game's audio renderer then paces itself instead of
// waiting on a device that does not exist.
bool audio_open(AudioDone done) { (void)done; return false; }
bool audio_submit(const void* data, size_t bytes, void* ctx) {
    (void)data; (void)bytes; (void)ctx;
    return false;
}
uint32_t audio_queued() { return 0; }
void audio_pause(bool paused) { (void)paused; }

} // namespace nx::plat


// ---- fault reporting ----------------------------------------------------------------------
// Without this the game dies with an anonymous SIGSEGV and no address. With it, the faulting
// address and the guest's lr/sp are resolved through nx::describe() ("sdk+0x1234 (sym+0x10)"),
// the registers are dumped, and a host backtrace is printed.
#include <signal.h>

#include <nx/cpu.h>
#include <nx/runtime.h>

extern "C" int backtrace(void**, int); // glibc execinfo, no header needed

namespace {
const char* sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS:  return "SIGBUS";
        case SIGILL:  return "SIGILL";
        case SIGFPE:  return "SIGFPE";
        default:      return "signal";
    }
}

void fault_handler(int sig, siginfo_t* si, void* /*uc*/) {
    // Async-signal-safe enough for a fatal report: log(), describe() and backtrace() are not
    // strictly safe, but this runs once, on a process that is already dying.
    char buf[2048];
    std::snprintf(buf, sizeof buf,
                  "\n=== HOST %s ===\n  fault address : %p  %s\n",
                  sig_name(sig), si ? si->si_addr : nullptr,
                  si ? nx::describe(reinterpret_cast<uint64_t>(si->si_addr)).c_str() : "?");
    nx::plat::log_line(buf);

    // The guest's link register and stack pointer usually locate the failing call.
    nx::CPU& c = nx::current_cpu();
    std::snprintf(buf, sizeof buf,
                  "  guest lr      : 0x%llx  %s\n  guest sp      : 0x%llx  %s\n",
                  (unsigned long long)c.x[30], nx::describe(c.x[30]).c_str(),
                  (unsigned long long)c.x[31], nx::describe(c.x[31]).c_str());
    nx::plat::log_line(buf);

    // Registers, four per line, as the runtime's own dump_guest does.
    for (int k = 0; k < 31; k += 4) {
        std::snprintf(buf, sizeof buf, "  x%-2d %016llx %016llx %016llx %016llx", k,
                      (unsigned long long)c.x[k], (unsigned long long)c.x[k + 1],
                      (unsigned long long)c.x[k + 2],
                      (unsigned long long)(k + 3 < 31 ? c.x[k + 3] : c.x[31]));
        nx::plat::log_line(buf);
    }

    // Guest frames: guest addresses ARE host addresses in this port, so the saved-frame chain can be read
    // directly -- [fp] = caller's fp, [fp+8] = caller's lr -- which names the callers of the faulting code.
    nx::plat::log_line("  guest frames:");
    uint64_t fp = c.x[29];
    for (int k = 0; k < 24; ++k) {
        if (fp < 0x5000000000ull || fp >= 0x7300000000ull || (fp & 7) != 0) break;
        uint64_t next = *reinterpret_cast<const uint64_t*>(fp);
        uint64_t lr = *reinterpret_cast<const uint64_t*>(fp + 8);
        if (lr < 0x7100000000ull || lr >= 0x7250000000ull) break;
        std::snprintf(buf, sizeof buf, "    #%-2d 0x%llx %s", k, (unsigned long long)lr, nx::describe(lr).c_str());
        nx::plat::log_line(buf);
        fp = next;
    }

    // Host backtrace: the fault happened in recompiled code, so these frames are generated C++.
    void* frames[32]; // execinfo.h is glibc-only; declared here
    int n = ::backtrace(frames, 32);
    nx::plat::log_line("  host backtrace:");
    for (int k = 0; k < n; ++k) {
        std::snprintf(buf, sizeof buf, "    #%-2d %p", k, frames[k]);
        nx::plat::log_line(buf);
    }
    nx::plat::log_line("=== end of fault report ===");

    _exit(70); // do not resume a guest that already faulted
}
}  // namespace

namespace nx::plat {
void install_fault_handler() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = &fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
}
}  // namespace nx::plat

// ---- the entry point ----------------------------------------------------------------------
// platform_win.cpp and platform_mac.cpp each provide main(); the runtime has no entry point of its
// own. Same shape as the Windows one, minus the Win32 crash/watch setup.
#include <nx/runtime.h>

namespace nx {
void boot(); // defined in runtime/src/main.cpp; declared in no header
}

int main() {
    nx::plat::install_fault_handler();
    try {
        nx::boot();
    } catch (const nx::LongJmp& j) {
        (void)j;
        nx::plat::log_line("longjmp with no setjmp frame");
        return 3;
    } catch (const std::exception& e) {
        nx::plat::log_line(e.what());
        return 4;
    }
    return 0;
}
