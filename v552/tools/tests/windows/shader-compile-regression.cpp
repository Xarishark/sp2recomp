// Actual native compiler/validator/cache backend, without booting a guest or Vulkan.
#include "nvn/nvn_shader_compile.h"
#include "nvn/nvn_shaders.h"
#include "platform.h"
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#define NOMINMAX
#include <windows.h>

namespace fs = std::filesystem;
using namespace nx::nvn;
static std::string data;
namespace nx::plat { std::string data_root() { return data; } }
static std::string read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary); assert(f);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
static void put(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc); assert(f);
    f.write(text.data(), text.size()); f.close(); assert(f);
}
static const uint8_t* bytes(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--target-env") {
        // A test-only validator double used to check real CreateProcess/job cancellation.
        assert(argc == 4 && std::string(argv[2]) == "vulkan1.2");
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        assert(QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr));
        assert(limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
        assert(limits.ProcessMemoryLimit == (1ull << 30));
        if (fs::exists("reject-validation")) return 9;
        put("cancel-validator.pid", std::to_string(GetCurrentProcessId()));
        std::cout << std::string(1u << 20, 'x') << std::flush; // File output must not deadlock on a full pipe.
        for (;;) Sleep(1000);
    }
    assert(argc == 5); // fixture parent, staged tool bundle, real code, real control
    auto fixture = fs::absolute(fs::u8path(argv[1]) / ("shader compiler & spaces-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count())));
    assert(fs::create_directory(fixture));
    data = fixture.string();
    // A genuinely fresh data root has no spirv directory yet.
    assert(compiled_shader_hashes().empty());
    const auto tools = fixture / "shader-compiler";
    assert(fs::create_directory(tools));
    for (auto& entry : fs::directory_iterator(fs::u8path(argv[2]))) {
        assert(entry.is_regular_file());
        assert(fs::copy_file(entry.path(), tools / entry.path().filename()));
    }
    std::string availability_error;
    assert(shader_compiler_available(availability_error));
    const std::string code = read(fs::u8path(argv[3])), ctrl = read(fs::u8path(argv[4]));
    assert(ctrl.size() == 0x880);
    const auto hash = shader_hash(bytes(code), uint32_t(code.size()));
    std::string error, cached, resources;
    ShaderCompileJob job;
    assert(!capture_shader_compile(nullptr, bytes(ctrl), job, error));
    auto bad_ctrl = ctrl;
    uint32_t invalid = uint32_t(code.size()); std::memcpy(bad_ctrl.data() + 0x708, &invalid, 4);
    assert(!capture_shader_compile(bytes(code), bytes(bad_ctrl), job, error));
    assert(!fs::exists(fixture / "shader-compile"));
    assert(capture_shader_compile(bytes(code), bytes(ctrl), job, error));
    assert(job.hash == hash);
    assert(read(fs::u8path(job.directory) / "input" / ("code_" + hash + ".bin")) == code);
    assert(read(fs::u8path(job.directory) / "input" / ("ctrl_" + hash + ".bin")) == ctrl);
    std::stop_source cancelled; cancelled.request_stop();
    assert(!compile_shader(job, cancelled.get_token(), error));
    assert(!fs::exists(fs::u8path(job.directory) / "translator.log"));
    auto info = compile_shader(job, {}, error);
    if (!info) { std::cerr << "Native compilation failed: " << error << '\n'; return 1; }
    assert(info->usable && info->hash == hash && !info->spirv.empty());
    assert(read_compiled_shader(hash, cached, resources));
    assert(cached.size() == info->spirv.size() * 4 &&
           !std::memcmp(cached.data(), info->spirv.data(), cached.size()));
    const auto destination = fixture / "spirv" / "runtime" / hash;
    assert(fs::exists(destination / "results.tsv"));
    assert(compiled_shader_hashes().contains(hash));
    const auto modified = fs::last_write_time(destination / (hash + ".spv"));
    ShaderCompileJob duplicate;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), duplicate, error));
    assert(compile_shader(duplicate, {}, error));
    assert(fs::last_write_time(destination / (hash + ".spv")) == modified);
    // Never replace a conflicting entry, even if another process published first.
    auto different = cached; different[8] ^= 1;
    put(destination / (hash + ".spv"), different);
    ShaderCompileJob conflict;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), conflict, error));
    assert(!compile_shader(conflict, {}, error));
    assert(error.find("existing entry preserved") != std::string::npos);
    assert(read(destination / (hash + ".spv")) == different);
    put(destination / (hash + ".spv"), cached); // Restore ONLY this test's own fixture.
    const auto tsv = read(destination / "results.tsv");
    auto failed = tsv; auto pos = failed.find("\tok\t");
    if (pos == std::string::npos) pos = failed.find("\tok-retry\t");
    assert(pos != std::string::npos);
    const auto end = failed.find('\t', pos + 1); failed.replace(pos + 1, end - pos - 1, "exception");
    put(destination / "results.tsv", failed);
    assert(!read_compiled_shader(hash, cached, resources));
    assert(!compiled_shader_hashes().contains(hash));
    put(destination / "results.tsv", tsv);
    // Legacy inventory requires a matching successful row and real SPIR-V file;
    // malformed/missing entries never count as already warmed.
    const std::string legacy_hash = "0123456789abcdef";
    auto legacy_tsv = tsv;
    const auto hash_at = legacy_tsv.find(hash); assert(hash_at != std::string::npos);
    legacy_tsv.replace(hash_at, hash.size(), legacy_hash);
    put(fixture / "spirv" / (legacy_hash + ".spv"), read(destination / (hash + ".spv")));
    put(fixture / "spirv/results.tsv", legacy_tsv);
    auto inventory = compiled_shader_hashes(); assert(inventory.size() == 2 && inventory.contains(legacy_hash) && inventory.contains(hash));
    uint64_t checked=0,total=0;unsigned reports=0;
    inventory=compiled_shader_hashes({},[&](uint64_t done,uint64_t count){assert(done>=checked&&done<=count);checked=done;total=count;++reports;});
    assert(inventory.size()==2&&checked==total&&total==1&&reports>=2);
    put(fixture / "spirv" / (legacy_hash + ".spv"), "invalid");
    inventory = compiled_shader_hashes(); assert(inventory.size() == 1 && !inventory.contains(legacy_hash));
    assert(compiled_shader_hashes(cancelled.get_token()).empty());
    assert(!read_compiled_shader("../escape", cached, resources));
    ShaderCompileJob changed;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), changed, error));
    auto damaged = code; damaged.back() ^= 1;
    put(fs::u8path(changed.directory) / "input" / ("code_" + hash + ".bin"), damaged);
    assert(!compile_shader(changed, {}, error) && error.find("changed shader input") != std::string::npos);
    assert(!fs::exists(fs::u8path(changed.directory) / "translator.log"));
    const auto prior_data = data;
    data += "/../escape";
    assert(!capture_shader_compile(bytes(code), bytes(ctrl), changed, error));
    assert(!fs::exists(fixture.parent_path() / "escape"));
    data = prior_data;
    // Missing tools fail without publishing a cache directory.
    fs::rename(tools, fixture / "tools-before");
    assert(!shader_compiler_available(availability_error));
    ShaderCompileJob missing;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), missing, error));
    assert(!compile_shader(missing, {}, error));
    fs::rename(fixture / "tools-before", tools);
    // Replace ONLY our fixture's validator with this unit-test process. Verify
    // stop-token cancellation terminates that owned child/job, not any other process.
    std::array<wchar_t, 32768> self{};
    assert(GetModuleFileNameW(nullptr, self.data(), DWORD(self.size())) > 0);
    fs::rename(tools / "spirv-val.exe", tools / "spirv-val-real.exe");
    assert(fs::copy_file(fs::path(self.data()), tools / "spirv-val.exe"));
    put(tools / "reject-validation", "test only");
    ShaderCompileJob rejected;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), rejected, error));
    assert(!compile_shader(rejected, {}, error));
    assert(error.find("compiler/validator failed") != std::string::npos);
    assert(fs::exists(fs::u8path(rejected.directory) / "output" / (hash + ".spv")));
    assert(read(destination / (hash + ".spv")) == cached);
    // Also prove that rejection cannot create a fresh cache entry.
    fs::rename(destination, fixture / "valid-cache-before");
    ShaderCompileJob rejected_fresh;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), rejected_fresh, error));
    assert(!compile_shader(rejected_fresh, {}, error));
    assert(!fs::exists(destination));
    fs::rename(fixture / "valid-cache-before", destination);
    assert(fs::remove(tools / "reject-validation"));
    ShaderCompileJob interrupted;
    assert(capture_shader_compile(bytes(code), bytes(ctrl), interrupted, error));
    std::stop_source stop;
    bool child_started = false;
    std::thread interrupter([&] {
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (std::chrono::steady_clock::now() < until) {
            if (fs::exists(tools / "cancel-validator.pid")) { child_started = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        stop.request_stop();
    });
    assert(!compile_shader(interrupted, stop.get_token(), error));
    interrupter.join(); assert(child_started && error.find("cancel") != std::string::npos);
    DWORD pid = DWORD(std::stoul(read(tools / "cancel-validator.pid")));
    if (HANDLE child = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
        assert(WaitForSingleObject(child, 2000) == WAIT_OBJECT_0); CloseHandle(child);
    }
    assert(fs::file_size(fs::u8path(interrupted.directory) / "validator.log") >= (1u << 20));
    assert(read_compiled_shader(hash, cached, resources)); // A cancelled job cannot damage the good cache.
    std::cout << "PASS: native translation + Vulkan validation, paired persistence, no-overwrite, failed metadata/validation, changed inputs, missing tools, owned-child cancellation\n"
              << "Fixture retained: " << fixture << '\n';
}
