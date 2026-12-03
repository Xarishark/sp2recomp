// Actual startup scheduler/parser/UI; CPU-only compiler doubles and OWN assets.
#include "nvn/nvn_shader_warmup.h"
#include "nvn/nvn_shader_progress.h"
#include "nvn/nvn_shaders.h"
#include "shader_asset_fixture.h"
#include "platform.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif
namespace fs = std::filesystem;
using namespace nx::nvn;
using namespace shader_fixture;
static std::string data, fail_hash;
static std::unordered_set<std::string> ready;
static std::atomic<unsigned> captures{0}, compiles{0}, active{0}, maximum{0}, available_calls{0};
static std::atomic<bool> block{false};
static bool compiler_available = true, headless = false;
namespace nx {
void log(const char*, ...) {}
[[noreturn]] void fatal(const char*, ...) { std::abort(); }
}
namespace nx::plat { std::string data_root() { return data; } bool headless() { return ::headless; } }
namespace nx::nvn {
bool shader_compiler_available(std::string& error) { ++available_calls; error = "test missing compiler"; return compiler_available; }
std::unordered_set<std::string> compiled_shader_hashes(std::stop_token) { return ready; }
std::unordered_set<std::string> compiled_shader_hashes(std::stop_token stop,const std::function<void(uint64_t,uint64_t)>& progress) {
    if(progress)progress(ready.size(),ready.size());return compiled_shader_hashes(stop);
}
bool capture_shader_compile(const uint8_t* code, const uint8_t* ctrl, ShaderCompileJob& job, std::string&, bool durable) {
    assert(!durable); // startup captures close files without a physical-disk flush
    auto c = read_control(ctrl); assert(c.valid && c.code_size == 8);
    job.hash = shader_hash(code, c.code_size);
    auto path = fs::u8path(data) / "test-captures" / job.hash;
    assert(fs::create_directory(path));
    std::ofstream f(path / "code", std::ios::binary); f.write(reinterpret_cast<const char*>(code), c.code_size); f.close(); assert(f);
    job.directory = path.string(); ++captures;
    return true;
}
std::unique_ptr<ShaderInfo> compile_shader(const ShaderCompileJob& job, std::stop_token stop, std::string& error) {
    ++compiles;
    unsigned count = ++active, old = maximum;
    while (old < count && !maximum.compare_exchange_weak(old, count)) {}
    struct End { ~End() { --active; } } end;
    std::mutex mutex; std::condition_variable_any wait; std::unique_lock lock(mutex);
    wait.wait(lock, stop, [] { return !block; });
    if (stop.stop_requested()) { error = "cancelled"; return nullptr; }
    std::ifstream file(fs::u8path(job.directory) / "code", std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    assert(bytes.size() == 8 && shader_hash(reinterpret_cast<const uint8_t*>(bytes.data()), 8) == job.hash);
    if (job.hash == fail_hash) { error = "deliberate compiler failure"; return nullptr; }
    auto info = std::make_unique<ShaderInfo>(); info->usable = true; info->hash = job.hash; return info;
 }
void compile_shader_batch(const std::vector<ShaderCompileJob>& jobs,std::stop_token stop,std::vector<std::string>& errors) {
    errors.assign(jobs.size(), "cancelled");
    for(size_t i=0;i<jobs.size()&&!stop.stop_requested();++i)
        if(compile_shader(jobs[i],stop,errors[i]))errors[i].clear();
}
}
static void setting(const char* key, const char* value) {
#ifdef _WIN32
    assert(!_putenv_s(key, value ? value : ""));
#else
    assert(value ? !setenv(key, value, 1) : !unsetenv(key));
#endif
}
static void put(const fs::path& path, const Blob& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream f(path, std::ios::binary); assert(f.write(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}
template<class Check> static void until(Check check) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!check()) { assert(std::chrono::steady_clock::now() < deadline); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
}
#ifdef _WIN32
static HWND find_window() {
    HWND result = nullptr;
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        DWORD id = 0; GetWindowThreadProcessId(w, &id);
        wchar_t name[100]{}; GetClassNameW(w, name, 100);
        if (id == GetCurrentProcessId() && !std::wcscmp(name, L"Sp2DevelopmentShaderWarmup")) {
            *reinterpret_cast<HWND*>(p) = w; return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    return result;
}
#endif
int main(int argc, char** argv) {
    assert(argc == 3);
    const std::string mode = argv[1];
    if (mode == "linked-root") {
        // External OWN junction fixture, prepared by the Windows test runner.
        // Never traverse it, modify it or recursively delete its target here.
        data = fs::absolute(fs::u8path(argv[2])).string();
        setting("NX_SHADER_WORKERS", "2"); setting("NX_SHADER_WARMUP", nullptr);
        ShaderWarmup warmup;
        until([&] { return warmup.progress().finished; });
        assert(warmup.progress().failed == 1 && !captures && !compiles && !active);
        std::cout << "PASS: linked warm-up asset root refused before captures or compilers\n";
        return 0;
    }
    auto fixture = fs::absolute(fs::u8path(argv[2]) / ("warmup-" + mode + "-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count())));
    assert(fs::create_directory(fixture));
    data = fixture.string();
    fs::create_directory(fixture / "test-captures");
    auto vs = bnsh(0, 1), frag = bnsh(4, 2), compute = bnsh(5, 3);
    put(fixture / "extract/romfs/a.bnsh", vs);
    put(fixture / "extract/romfs/b.bnsh", frag);
    put(fixture / "aoc/101/romfs/c.szs", yaz0(sarc(compute)));
    put(fixture / "aoc/101/romfs/duplicate.bnsh", frag);
    ready.insert(shader_hash(vs.data() + 0xa80, 8));
    if (mode == "all-cached") {
        ready.insert(shader_hash(frag.data() + 0xa80, 8));
        ready.insert(shader_hash(compute.data() + 0xa80, 8));
    }
    setting("NX_SHADER_WORKERS", "2"); setting("NX_SHADER_WARMUP", nullptr);
    if (mode == "failure" || mode == "ui-errors") fail_hash = shader_hash(frag.data() + 0xa80, 8);
    if (mode == "missing" || mode == "ui-fatal") compiler_available = false;
    if (mode == "malformed" || mode == "ui-malformed") put(fixture / "extract/romfs/bad.bnsh", Blob{'B','N','S','H',0,0,0,0});
    if(mode.starts_with("stream-")) {
        setting("NX_SHADER_PREPARATION_PROGRESS","1");
        const auto flag=fixture/"cancel-native";setting("NX_SHADER_PREPARATION_CANCEL",flag.string().c_str());
        const bool cancel=mode=="stream-cancel";
        if(mode=="stream-fatal")compiler_available=false;
        if(mode=="stream-partial")fail_hash=shader_hash(frag.data()+0xa80,8);
        block=cancel;
        std::jthread observer;
        if(cancel)observer=std::jthread([&]{until([&]{return active==1;});put(flag,Blob{1});});
        const auto result=prepare_shader_warmup();
        assert(result==(cancel?ShaderPreparationResult::Cancelled:mode=="stream-fatal"?ShaderPreparationResult::Fatal:mode=="stream-partial"?ShaderPreparationResult::Partial:ShaderPreparationResult::Complete));
        if(observer.joinable())observer.join();assert(!active);
    } else if (mode == "cancel" || mode == "destruction") {
        block = true;
        // Fill both workers (up to 32 each) and the bounded 64-entry queue.
        for (unsigned n = 0; n < 160; ++n) put(fixture / ("extract/romfs/many" + std::to_string(n) + ".bnsh"), bnsh(0, n + 20));
        {
            ShaderWarmup warmup;
            until([&] { auto p = warmup.progress(); return p.active == 2 && p.queued == 64; });
            assert(captures <= 64 + 2 * shader_batch_limit(std::getenv("NX_SHADER_BATCH_SIZE")) && maximum == 2);
            if (mode == "cancel") {
                warmup.cancel();
                until([&] { return warmup.progress().finished; });
                const auto p = warmup.progress(); assert(p.built == 0 && p.failed == 0 && p.stopping);
            }
        }
        assert(active == 0 && compiles == 2);
    } else if (mode == "headless" || mode == "disabled") {
        headless = mode == "headless";
        if (mode == "disabled") setting("NX_SHADER_WARMUP", "0");
#ifdef _WIN32
        assert(prepare_shader_warmup() == ShaderPreparationResult::Complete);
        assert(available_calls == 1 && captures == 2 && compiles == 2 && !active);
#else
        assert(prepare_shader_warmup() == ShaderPreparationResult::Fatal);
        assert(!available_calls && !captures);
#endif
    } else if (mode.starts_with("ui-")) {
#ifdef _WIN32
        const bool close = mode == "ui-close", skip = mode == "ui-skip", errors = mode == "ui-errors";
        block = close || skip;
        std::jthread observer;
        if (close || skip) observer = std::jthread([&] {
            HWND window = nullptr;
            until([&] {
                window = find_window();
                if (!window) return false;
                return active == 2;
            });
            SendMessageW(window, close ? WM_CLOSE : WM_COMMAND, IDOK, 0);
        });
        const auto expected = close || skip ? ShaderPreparationResult::Cancelled :
            mode == "ui-fatal" ? ShaderPreparationResult::Fatal :
            errors || mode == "ui-malformed" ? ShaderPreparationResult::Partial : ShaderPreparationResult::Complete;
        assert(prepare_shader_warmup() == expected);
        if (observer.joinable()) observer.join();
        assert(active == 0 && !find_window());
#else
        assert(false && "UI mode requires Windows");
#endif
    } else {
        assert(mode == "complete" || mode == "all-cached" || mode == "failure" || mode == "missing" || mode == "malformed" || mode == "traversal" || mode == "linked");
        bool linked_supported = true;
        if (mode == "traversal") data += "/extract/..";
        if (mode == "linked") {
            fs::create_directory(fixture / "outside");
            std::error_code ec; fs::create_directory_symlink(fixture / "outside", fixture / "extract/romfs/link", ec);
            if (ec) { linked_supported = false; std::cout << "SKIP: symlink creation: " << ec.message() << '\n'; }
        }
        if (linked_supported) {
            ShaderWarmup warmup;
            until([&] { return warmup.progress().finished; });
            const auto p = warmup.progress();
            if (mode == "missing" || mode == "traversal" || mode == "linked") { assert(p.failed == 1 && p.fatal_error && !captures); }
            else if (mode == "all-cached") {
                assert(p.unique == 3 && p.cached == 3 && !p.built && !p.failed && !p.asset_errors);
                assert(p.scanned == p.files && !captures && !compiles && !active);
            }
            else {
                assert(p.unique == 3 && p.cached == 1 && p.scanned == p.files && p.files >= 4);
                assert(p.built == (mode == "failure" ? 1 : 2) && p.failed == (mode == "failure" ? 1 : 0));
                assert(p.asset_errors == (mode == "malformed" ? 1 : 0));
                assert(!p.fatal_error);
                assert(captures == 2 && compiles == 2 && maximum <= 2 && !active);
            }
        }
    }
    std::cout << "Fixture retained: " << fixture << '\n';
    std::cout << "PASS: startup warm-up " << mode << "; no guest, Vulkan, real cache or saves\n";
}
