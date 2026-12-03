// PATCH-NATIVE-CENSUS: who is actually running in the host process, over a short window.
//
// The stall sampler and the host profiler both work on the GUEST threads: the ones thread_main() started for the
// game. The runtime's own threads (vsync, the audio device thread the platform audio owns, the janitor, the stall
// sampler itself, the log writer, ...) are invisible to them, so a spin inside one of those shows up only as "every
// guest thread is in a wait system call, yet the process burns a core" -- exactly the symptom the boot wedge gives.
// This walks the OS's own thread list instead (Toolhelp: id, name, start address), takes each thread's CPU time before
// and after, and reports the ones that consumed CPU, with the pc each was at.
//
// Two ways in: NX_NATIVE_LOG=<ms> asks for a census every <ms> from the stall sampler (kernel_watch.cpp), and
// nvn_worker.cpp reports a census when gpu_present() takes over 2 s (a long submit is the other place a native thread
// hides a spin: the guest is in a wait system call, so the guest sampler sees nothing).
#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "platform.h"

namespace nx::plat {

namespace {

// PATCH-NATIVE-CENSUS: host tid -> the guest thread's entry point, filled in by the stall sampler (kernel_watch.cpp).
std::mutex g_note_lock;
std::map<int32_t, std::string> g_notes;

std::string note_for(int32_t tid) {
    std::lock_guard lk(g_note_lock);
    auto it = g_notes.find(tid);
    return it == g_notes.end() ? std::string() : it->second;
}


std::string thread_name(HANDLE h) {
    using GetDesc = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static GetDesc get = [] {
        // GetThreadDescription is Windows 10 1607+: resolved once, benign when absent.
        HMODULE k = GetModuleHandleW(L"kernel32.dll");
        return k ? reinterpret_cast<GetDesc>(reinterpret_cast<void*>(GetProcAddress(k, "GetThreadDescription")))
                 : nullptr;
    }();
    if (!get) return "";
    PWSTR w = nullptr;
    if (FAILED(get(h, &w)) || !w) return "";
    char utf8[96] = {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, utf8, int(sizeof utf8), nullptr, nullptr);
    LocalFree(w);
    return n > 0 ? std::string(utf8) : std::string();
}

uint64_t cpu_100ns(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    return (uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime);
}

struct Row {
    DWORD id = 0;
    std::string name;
    uint64_t cpu = 0;
};

// Every thread of this process: its id, its name, and its CPU time so far.
void snapshot(DWORD pid, std::vector<Row>& out) {
    out.clear();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        Row r;
        r.id = te.th32ThreadID;
        r.name = thread_name(h);
        r.cpu = cpu_100ns(h);
        CloseHandle(h);
        out.push_back(r);
    }
    CloseHandle(snap);
}

// The exe's image: base and size from the module list (no psapi link needed), so a pc in it shows as exe+rva.
void image_range(DWORD pid, uint64_t& base, uint64_t& size) {
    base = uint64_t(GetModuleHandleW(nullptr));
    size = 0;
    HANDLE ms = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    if (ms == INVALID_HANDLE_VALUE) return;
    MODULEENTRY32W me{};
    me.dwSize = sizeof me;
    for (BOOL ok = Module32FirstW(ms, &me); ok; ok = Module32NextW(ms, &me))
        if (uint64_t(me.modBaseAddr) == base) {
            size = me.modBaseSize;
            break;
        }
    CloseHandle(ms);
}

}  // namespace

void native_thread_note(int32_t host_tid, const char* what) {
    std::lock_guard lk(g_note_lock);
    g_notes[host_tid] = what ? what : "";
}

void native_threads_report(int ms) {
    const DWORD pid = GetCurrentProcessId();
    uint64_t image_base = 0, image_size = 0;
    image_range(pid, image_base, image_size);
    std::vector<Row> before, after;
    snapshot(pid, before);
    Sleep(DWORD(ms));
    snapshot(pid, after);
    int shown = 0;
    for (auto& b : before) {
        uint64_t now = b.cpu;
        for (auto& a : after)
            if (a.id == b.id) {
                now = a.cpu;
                break;
            }
        const uint64_t used = now - b.cpu;
        const double cores = double(used) / 1e7 / (double(ms) / 1000.0);
        if (cores < 0.02) continue;
        uint64_t pc = 0;
        HANDLE h = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, b.id);
        if (h) {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(h) != DWORD(-1) && GetThreadContext(h, &c)) pc = uint64_t(c.Rip);
            ResumeThread(h);
            CloseHandle(h);
        }
        char where[160];
        bool named = false;
        if (image_base && pc >= image_base && pc - image_base < image_size) {
            std::snprintf(where, sizeof where, "exe+%llx", (unsigned long long)(pc - image_base));
            named = true;
        } else {
            HANDLE ms_snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
            if (ms_snap != INVALID_HANDLE_VALUE) {
                MODULEENTRY32W me{};
                me.dwSize = sizeof me;
                for (BOOL ok = Module32FirstW(ms_snap, &me); ok; ok = Module32NextW(ms_snap, &me))
                    if (pc >= uint64_t(me.modBaseAddr) && pc < uint64_t(me.modBaseAddr) + me.modBaseSize) {
                        char name[96] = {};
                        WideCharToMultiByte(CP_UTF8, 0, me.szModule, -1, name, sizeof name, nullptr, nullptr);
                        std::snprintf(where, sizeof where, "%s+%llx", name,
                                      (unsigned long long)(pc - uint64_t(me.modBaseAddr)));
                        named = true;
                        break;
                    }
                CloseHandle(ms_snap);
            }
            if (!named) std::snprintf(where, sizeof where, "pc %llx", (unsigned long long)pc);
        }
        char line[768];
        const std::string note = note_for(int32_t(b.id));
        std::snprintf(line, sizeof line,
                      "native: tid %lu '%s' used %.2f s over %.2f s (%.0f%% of a core) at %s%s%s", (unsigned long)b.id,
                      b.name.c_str(), double(used) / 1e7, ms / 1000.0, cores * 100.0, where,
                      note.empty() ? "" : " entry ", note.c_str());
        log_line(line);
        shown++;
    }
    char tail[160];
    std::snprintf(tail, sizeof tail, "native: %d of %zu threads used CPU over the last %d ms", shown, before.size(), ms);
    log_line(tail);
}

}  // namespace nx::plat
