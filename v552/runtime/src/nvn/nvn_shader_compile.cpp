#include "nvn_shader_compile.h"
#include "nvn_shaders.h"
#include "platform.h"
#include "recomp_paths.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace nx::nvn {
namespace {
namespace fs = std::filesystem;

fs::path root() {
    auto p = fs::u8path(plat::cache_root());
    for (const auto& part : p)
        if (part == "..") throw std::runtime_error("parent traversal in shader cache root");
    return fs::absolute(p).lexically_normal();
}
std::string utf8(const fs::path& p) {
    auto s = p.u8string();
    return {s.begin(), s.end()};
}
void plain(const fs::path& p) {
    for (auto part = p; !part.empty(); part = part.parent_path()) {
        if (fs::is_symlink(fs::symlink_status(part))) throw std::runtime_error("linked compiler/cache path");
#ifdef _WIN32
        DWORD a = GetFileAttributesW(part.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("inaccessible or linked compiler/cache path");
#endif
        if (part == part.parent_path()) break;
    }
}
std::string read(const fs::path& p, size_t limit = 64u << 20) {
    plain(p);
    const auto size = fs::file_size(p);
    if (size > limit) throw std::runtime_error("oversized compiler file");
    std::string out(size_t(size), '\0');
    std::ifstream f(p, std::ios::binary);
    if (!f || !f.read(out.data(), std::streamsize(out.size()))) throw std::runtime_error("cannot read compiler file");
    return out;
}
void write(const fs::path& p, const void* bytes, size_t size) {
#ifdef _WIN32
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw std::runtime_error("shader input already exists or cannot be created");
    DWORD written = 0;
    const bool ok = size <= MAXDWORD && WriteFile(f, bytes, DWORD(size), &written, nullptr) && written == size &&
                    FlushFileBuffers(f);
    const bool closed = CloseHandle(f);
    if (!ok || !closed) throw std::runtime_error("cannot finish shader input");
#else
    FILE* f = std::fopen(p.c_str(), "wbx");
    if (!f) throw std::runtime_error("shader input already exists or cannot be created");
    const bool ok = std::fwrite(bytes, 1, size, f) == size;
    const bool closed = std::fclose(f) == 0;
    if (!ok || !closed)
        throw std::runtime_error("cannot write shader input");
#endif
}
bool valid_hash(const std::string& hash) {
    return hash.size() == 16 && hash.find_first_not_of("0123456789abcdef") == std::string::npos;
}
std::vector<std::string> columns(const std::string& line) {
    std::vector<std::string> out;
    for (size_t at = 0;;) {
        size_t end = line.find('\t', at);
        out.push_back(line.substr(at, end == line.npos ? end : end - at));
        if (end == line.npos) return out;
        at = end + 1;
    }
}
std::string record(const std::string& text, const std::string& hash, size_t bytes) {
    size_t e = text.find('\n');
    if (e == text.npos) throw std::runtime_error("missing translator record");
    auto first = text.substr(0, e);
    if (!first.empty() && first.back() == '\r') first.pop_back();
    auto header = columns(first);
    auto field = [&](const char* name) {
        for (size_t i = 0; i < header.size(); ++i) if (header[i] == name) return i;
        throw std::runtime_error("missing translator column");
    };
    const size_t h = field("hash"), status = field("status"), size = field("spv_bytes"), res = field("resources");
    std::string found;
    bool seen = false;
    for (size_t at = e + 1; at < text.size();) {
        e = text.find('\n', at);
        std::string line = text.substr(at, e == text.npos ? e : e - at);
        at = e == text.npos ? text.size() : e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        auto c = columns(line);
        if (c.size() != header.size() || c[h] != hash || seen ||
            (c[status] != "ok" && c[status] != "ok-retry") || c[size] != std::to_string(bytes))
            throw std::runtime_error("invalid or mismatched translator result");
        found = c[res];
        seen = true;
    }
    if (!seen) throw std::runtime_error("translator did not produce this shader");
    return found;
}
bool bundle(const fs::path& dir, const std::string& hash, std::string& bytes, std::string& resources) {
    if (!fs::exists(fs::symlink_status(dir))) return false;
    bytes = read(dir / (hash + ".spv"));
    uint32_t magic = 0;
    if (bytes.size() >= 4) std::memcpy(&magic, bytes.data(), 4);
    if (magic != 0x07230203 || bytes.size() < 20 || bytes.size() % 4)
        throw std::runtime_error("invalid cached SPIR-V");
    resources = record(read(dir / "results.tsv", 1u << 20), hash, bytes.size());
    return true;
}

#ifdef _WIN32
fs::path dotnet_path() {
    std::array<wchar_t, 32768> program_files{};
    DWORD length = GetEnvironmentVariableW(L"ProgramW6432", program_files.data(), DWORD(program_files.size()));
    if (!length || length >= program_files.size())
        length = GetEnvironmentVariableW(L"ProgramFiles", program_files.data(), DWORD(program_files.size()));
    if (!length || length >= program_files.size()) throw std::runtime_error("cannot locate installed .NET 10");
    return fs::path(program_files.data()) / "dotnet" / "dotnet.exe";
}
struct Handle {
    HANDLE h = nullptr;
    ~Handle() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
std::wstring quote(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') { ++slashes; continue; }
        out.append(slashes * (c == L'"' ? 2 : 1) + (c == L'"'), L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L'"';
}
void process(const fs::path& exe, const std::vector<std::wstring>& args,
             const fs::path& log, std::stop_token stop) {
    plain(exe);
    if (stop.stop_requested()) throw std::runtime_error("shader compiler cancelled");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    Handle output{CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    Handle input{CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr)};
    Handle job{CreateJobObjectW(nullptr, nullptr)};
    if (output.h == INVALID_HANDLE_VALUE || input.h == INVALID_HANDLE_VALUE || !job.h)
        throw std::runtime_error("cannot create compiler process handles");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.ProcessMemoryLimit = 1ull << 30;  // Each worker child is limited to 1 GiB private commit.
    if (!SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        throw std::runtime_error("cannot constrain compiler lifetime");
    // Inherit only the two standard handles, never the game's files or handles.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    auto* attrs = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size)) throw std::runtime_error("cannot prepare compiler handles");
    struct DeleteAttrs { PPROC_THREAD_ATTRIBUTE_LIST p; ~DeleteAttrs() { DeleteProcThreadAttributeList(p); } } cleanup{attrs};
    HANDLE handles[] = {output.h, input.h};
    if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr))
        throw std::runtime_error("cannot restrict inherited compiler handles");
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = output.h;
    si.StartupInfo.hStdInput = input.h;
    si.lpAttributeList = attrs;
    std::wstring command = quote(exe.wstring());
    for (const auto& a : args) command += L" " + quote(a);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                        CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | BELOW_NORMAL_PRIORITY_CLASS,
                        nullptr, exe.parent_path().c_str(), &si.StartupInfo, &pi))
        throw std::runtime_error("cannot start shader compiler/validator");
    Handle child{pi.hProcess}, thread{pi.hThread};
    if (!AssignProcessToJobObject(job.h, child.h)) {
        TerminateProcess(child.h, 1);
        WaitForSingleObject(child.h, INFINITE);
        throw std::runtime_error("cannot own compiler child process");
    }
    if (ResumeThread(thread.h) == DWORD(-1)) throw std::runtime_error("cannot resume compiler");
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    DWORD wait = WAIT_FAILED;
    while ((wait = WaitForSingleObject(child.h, 100)) == WAIT_TIMEOUT) {
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= until) {
            TerminateJobObject(job.h, 1);
            WaitForSingleObject(child.h, INFINITE);
            throw std::runtime_error("shader compiler cancelled or timed out (90 seconds)");
        }
    }
    if (wait != WAIT_OBJECT_0 || stop.stop_requested()) throw std::runtime_error("shader compiler wait cancelled or failed");
    DWORD code = 1;
    if (!GetExitCodeProcess(child.h, &code) || code != 0)
        throw std::runtime_error("compiler/validator failed; see " + utf8(log));
}
#endif
}

bool capture_shader_compile(const uint8_t* code, const uint8_t* control,
                            ShaderCompileJob& job, std::string& error) {
    try {
        if (!code || !control) throw std::runtime_error("null shader input");
        auto c = read_control(control);
        if (!c.valid || c.code_size < 4 || c.code_size > (16u << 20) || c.program_start > c.code_size - 4 ||
            uint64_t(c.const_offset) + c.const_size > c.code_size)
            throw std::runtime_error("invalid shader bounds");
        job.hash = shader_hash(code, c.code_size);
        fs::path parent = root() / "shader-compile";
        plain(parent.parent_path());
        fs::create_directory(parent);
        plain(parent);
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        fs::path run;
        for (unsigned n = 0; n < 100; ++n) {
            auto p = parent / (job.hash + "-" + std::to_string(stamp) + "-" + std::to_string(n));
            if (fs::create_directory(p)) { run = p; break; }
        }
        if (run.empty()) throw std::runtime_error("cannot create exclusive shader job");
        fs::create_directory(run / "input");
        write(run / "input" / ("code_" + job.hash + ".bin"), code, c.code_size);
        write(run / "input" / ("ctrl_" + job.hash + ".bin"), control, 0x880);
        job.directory = utf8(run);
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}

bool read_compiled_shader(const std::string& hash, std::string& bytes, std::string& resources) {
    if (!valid_hash(hash)) return false;
    try { return bundle(root() / "spirv" / "runtime" / hash, hash, bytes, resources); }
    catch (const std::exception&) { return false; }
}

bool shader_compiler_available(std::string& error) {
    try {
        const auto tools = plat::shader_tools_root();
        for (const char* name : {"spirv_harness.dll", "spirv_harness.runtimeconfig.json", "spirv_harness.deps.json", "spirv-val.exe"})
            if (!fs::is_regular_file(tools / name)) throw std::runtime_error("shader compiler bundle is missing");
            else plain(tools / name);
#ifdef _WIN32
        plain(dotnet_path());
        if (!fs::is_regular_file(dotnet_path())) throw std::runtime_error("installed .NET 10 is missing");
        return true;
#else
        throw std::runtime_error("native shader compiler requires Windows");
#endif
    } catch (const std::exception& e) { error = e.what(); return false; }
}

std::unordered_set<std::string> compiled_shader_hashes(std::stop_token stop) {
    std::unordered_set<std::string> found;
    const auto data = root(), spirv = data / "spirv";
    plain(data);
    if (!fs::exists(fs::symlink_status(spirv))) return found;
    plain(spirv);
    auto cached_size = [](const fs::path& path) {
        plain(path);
        auto size = fs::file_size(path);
        if (size < 20 || size > (64u << 20) || size % 4) throw std::runtime_error("invalid cached shader size");
        uint32_t header[5]{};
        std::ifstream f(path, std::ios::binary);
        if (!f.read(reinterpret_cast<char*>(header), sizeof header) || header[0] != 0x07230203)
            throw std::runtime_error("invalid cached shader header");
        return size_t(size);
    };
    const auto runtime = spirv / "runtime";
    if (fs::exists(fs::symlink_status(runtime))) {
        plain(runtime);
        for (const auto& entry : fs::directory_iterator(runtime)) {
            if (stop.stop_requested()) return found;
            auto hash = entry.path().filename().string();
            if (!valid_hash(hash)) continue;
            try {
                record(read(entry.path() / "results.tsv", 1u << 20), hash,
                       cached_size(entry.path() / (hash + ".spv")));
                found.insert(hash);
            } catch (const std::exception&) { /* incomplete/invalid entries are not ready */ }
        }
    }
    const auto metadata = spirv / "results.tsv";
    if (fs::exists(fs::symlink_status(metadata))) {
        const std::string text = read(metadata);
        const auto first = text.find('\n');
        if (first != text.npos) for (size_t at = first + 1; at < text.size();) {
            if (stop.stop_requested()) return found;
            const auto end = text.find('\n', at);
            const auto line = text.substr(at, end == text.npos ? end : end - at);
            at = end == text.npos ? text.size() : end + 1;
            const auto tab = line.find('\t');
            const auto hash = line.substr(0, tab);
            if (!valid_hash(hash) || tab == line.npos || found.contains(hash)) continue;
            try {
                record(text.substr(0, first + 1) + line + '\n', hash, cached_size(spirv / (hash + ".spv")));
                found.insert(hash);
            } catch (const std::exception&) { /* no valid matching stage/resources */ }
        }
    }
    return found;
}

std::unique_ptr<ShaderInfo> compile_shader(const ShaderCompileJob& job,
                                         std::stop_token stop, std::string& error) {
    try {
        if (stop.stop_requested()) throw std::runtime_error("shader build cancelled");
        if (!valid_hash(job.hash)) throw std::runtime_error("invalid shader hash");
        const fs::path data = root(), run = fs::u8path(job.directory), tools = plat::shader_tools_root();
        if (run.parent_path() != data / "shader-compile") throw std::runtime_error("shader job outside capture directory");
        plain(run);
        auto code = read(run / "input" / ("code_" + job.hash + ".bin"), 16u << 20);
        auto ctrl = read(run / "input" / ("ctrl_" + job.hash + ".bin"), 0x880);
        if (ctrl.size() != 0x880 || shader_hash(reinterpret_cast<const uint8_t*>(code.data()), uint32_t(code.size())) != job.hash)
            throw std::runtime_error("changed shader input");
        auto c = read_control(reinterpret_cast<const uint8_t*>(ctrl.data()));
        if (!c.valid || c.code_size != code.size() || c.code_size < 4 || c.program_start > c.code_size - 4 ||
            uint64_t(c.const_offset) + c.const_size > c.code_size)
            throw std::runtime_error("changed shader control/bounds");
#ifdef _WIN32
        const auto dotnet = dotnet_path();
        plain(tools / "spirv_harness.dll");
        process(dotnet, {(tools / "spirv_harness.dll").wstring(), L"--batch", (run / "input").wstring(),
                        L"--out", (run / "output").wstring(), L"--jobs", L"1", L"--no-val"},
                run / "translator.log", stop);
        std::string bytes, resources;
        if (!bundle(run / "output", job.hash, bytes, resources)) throw std::runtime_error("missing translated shader");
        process(tools / "spirv-val.exe", {L"--target-env", L"vulkan1.2", (run / "output" / (job.hash + ".spv")).wstring()},
                run / "validator.log", stop);
        std::vector<uint32_t> words(bytes.size() / 4);
        std::memcpy(words.data(), bytes.data(), bytes.size());
        auto info = std::make_unique<ShaderInfo>();
        if (!make_shader_info(reinterpret_cast<const uint8_t*>(code.data()), reinterpret_cast<const uint8_t*>(ctrl.data()),
                              std::move(words), &resources, *info, &error))
            throw std::runtime_error("translated shader reflection/resources rejected: " + error);
        auto expected_stage = stage_of_header(reinterpret_cast<uint64_t>(code.data()), c.program_start, false);
        uint32_t version = 0;
        std::memcpy(&version, code.data(), 4);
        // The bundled translator also accepts old instruction-only compute blocks.
        if (!c.program_start && version != 0x12345678 && c.local_size[0] && c.local_size[1] && c.local_size[2])
            expected_stage = ShaderStage::Compute;
        if (info->stage == ShaderStage::Unknown || info->stage != expected_stage)
            throw std::runtime_error("translated stage does not match the guest header");
        for (const auto& binding : info->refl.bindings)
            if (binding.type == DescriptorType::StorageBuffer && binding.nvn.c0_offset < 0)
                throw std::runtime_error("translated storage binding lacks its driver-constant address");
        if (stop.stop_requested()) throw std::runtime_error("shader publication cancelled");
        fs::path parent = root() / "spirv" / "runtime", destination = parent / job.hash;
        fs::create_directory(data / "spirv");
        plain(parent.parent_path());
        fs::create_directory(parent);
        plain(parent);
        // Same-volume directory rename publishes SPIR-V and metadata as one
        // unit. No legacy TSV rewrite, and no replacement of another writer.
        std::error_code ec;
        fs::rename(run / "output", destination, ec);
        if (ec) {
            std::string prior, prior_resources;
            if (!bundle(destination, job.hash, prior, prior_resources) || prior != bytes || prior_resources != resources)
                throw std::runtime_error("concurrent runtime cache differs; existing entry preserved");
        }
        return info;
#else
        throw std::runtime_error("automatic compiler is available in the Windows development build");
#endif
    } catch (const std::exception& e) { error = e.what(); return nullptr; }
}
}
