#include "nvn_shader_warmup.h"
#include "nvn_shader_assets.h"
#include "nvn_shader_progress.h"
#include "nvn_shaders.h"
#include "aoc_content.h"
#include "platform.h"
#include <nx/runtime.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace nx::nvn {
namespace {
namespace fs = std::filesystem;
std::string utf8(const fs::path& p) { auto s = p.u8string(); return {s.begin(), s.end()}; }
void plain(const fs::path& p) {
    for (auto at = p; !at.empty(); at = at.parent_path()) {
        if (fs::is_symlink(fs::symlink_status(at))) throw std::runtime_error("linked warm-up asset path");
#ifdef _WIN32
        const auto attrs = GetFileAttributesW(at.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("inaccessible or linked warm-up asset path");
#endif
        if (at == at.parent_path()) break;
    }
}
bool candidate(const fs::path& p) {
    auto ext = p.extension().string();
    for (auto& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    for (const char* wanted : {".szs", ".sarc", ".pack", ".bfres", ".bfsha", ".bnsh", ".sharcb", ".byml", ".byaml", ".esetb"})
        if (ext == wanted) return true;
    return false;
}
}

ShaderWarmup::ShaderWarmup() {
    progress_.workers = shader_worker_limit(std::getenv("NX_SHADER_WORKERS"), std::thread::hardware_concurrency());
    try {
        for (unsigned n = 0; n < progress_.workers; ++n) workers_.emplace_back([this] { worker(); });
        scanner_ = std::jthread([this] {
            try { scan(); }
            catch (const std::exception& e) {
                log("shader warmup: %s", e.what());
                std::lock_guard lock(mutex_);
                ++progress_.failed;
                progress_.fatal_error = true;
                progress_.status = e.what();
            }
            {
                std::lock_guard lock(mutex_);
                progress_.scanning = false;
            }
            changed_.notify_all();
        });
    } catch (...) { cancel(); workers_.clear(); throw; }
}
ShaderWarmup::~ShaderWarmup() {
    cancel();
    if (scanner_.joinable()) scanner_.join();
    workers_.clear(); // jthread joins all owned compiler children before guest boot
}
void ShaderWarmup::cancel() {
    stop_.request_stop();
    {
        std::lock_guard lock(mutex_);
        queue_.clear();
        progress_.stopping = true;
    }
    changed_.notify_all();
}
ShaderWarmupProgress ShaderWarmup::progress() const {
    std::lock_guard lock(mutex_);
    auto p = progress_;
    p.queued = unsigned(queue_.size());
    p.finished = !p.scanning && !p.active && queue_.empty();
    return p;
}
void ShaderWarmup::worker() {
    const auto stop = stop_.get_token();
    const unsigned limit = shader_batch_limit(std::getenv("NX_SHADER_BATCH_SIZE"));
    for (;;) {
        std::vector<ShaderCompileJob> jobs;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, stop, [&] { return queue_.size() >= limit || !progress_.scanning; });
            if (stop.stop_requested() || queue_.empty()) return;
            while (!queue_.empty() && jobs.size() < limit) {
                jobs.push_back(std::move(queue_.front()));queue_.pop_front();
            }
            ++progress_.active;
        }
        changed_.notify_all();
        std::vector<std::string> errors;
        try { compile_shader_batch(jobs, stop, errors); }
        catch (const std::exception& e) { errors.assign(jobs.size(), e.what()); }
        if (errors.size() != jobs.size()) errors.assign(jobs.size(), "shader batch result count mismatch");
        {
            std::lock_guard lock(mutex_);
            --progress_.active;
            for (size_t i = 0; i < jobs.size(); ++i) {
                if (errors[i].empty()) ++progress_.built;
                else if (!stop.stop_requested()) { ++progress_.failed; progress_.status = jobs[i].hash + ": " + errors[i]; }
            }
        }
        for (size_t i = 0; i < jobs.size(); ++i)
            if (!errors[i].empty() && !stop.stop_requested()) log("shader warmup: %s failed: %s", jobs[i].hash.c_str(), errors[i].c_str());
        changed_.notify_all();
    }
}
void ShaderWarmup::scan() {
    const auto stop = stop_.get_token();
    auto data = fs::u8path(plat::data_root());
    for (const auto& part : data) if (part == "..") throw std::runtime_error("parent traversal in warm-up root");
    data = fs::absolute(data).lexically_normal();
    plain(data);
    std::string error;
    if (!shader_compiler_available(error)) throw std::runtime_error("Shader compiler unavailable: " + error);
    const auto ready = compiled_shader_hashes(stop,[&](uint64_t checked,uint64_t total) {
        std::lock_guard lock(mutex_);
        progress_.status="Checking existing shader cache: "+std::to_string(checked)+" / "+std::to_string(total)+" entries";
    });
    std::unordered_set<std::string> seen;
    std::vector<fs::path> roots{data / "extract" / "romfs"}, files;
    for (int32_t index : aoc::list(data)) roots.push_back(data / "aoc" / std::to_string(index) / "romfs");
    for (const auto& path : roots) {
        plain(path);
        if (!fs::is_directory(path)) throw std::runtime_error("Missing game asset directory: " + utf8(path));
        for (const auto& entry : fs::recursive_directory_iterator(path)) {
            if (stop.stop_requested()) return;
            plain(entry.path());
            if (entry.is_regular_file() && candidate(entry.path())) files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    { std::lock_guard lock(mutex_); progress_.files = files.size(); }
    for (const auto& path : files) {
        if (stop.stop_requested()) return;
        { std::lock_guard lock(mutex_); progress_.status = utf8(path.lexically_relative(data)); }
        try {
            plain(path);
            const auto size = fs::file_size(path);
            if (size > (512u << 20)) throw std::runtime_error("asset exceeds 512 MiB input limit");
            std::vector<uint8_t> bytes(size_t(size), uint8_t(0));
            std::ifstream f(path, std::ios::binary);
            if (!f || !f.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size())))
                throw std::runtime_error("cannot read shader asset");
            if (stop.stop_requested()) return;
            auto warn = [&](const std::string& reason) {
                { std::lock_guard lock(mutex_); ++progress_.asset_errors; }
                log("shader warmup: %s: %s", utf8(path).c_str(), reason.c_str());
            };
            scan_shader_asset(bytes, [&](auto code, auto control) {
                const auto hash = shader_hash(code.data(), uint32_t(code.size()));
                if (!seen.insert(hash).second || stop.stop_requested()) return;
                {
                    std::unique_lock lock(mutex_);
                    ++progress_.unique;
                    if (ready.contains(hash)) { ++progress_.cached; return; }
                    changed_.wait(lock, stop, [&] { return queue_.size() < 64; });
                }
                if (stop.stop_requested()) return;
                ShaderCompileJob job;
                std::string reason;
                if (!capture_shader_compile(code.data(), control.data(), job, reason, false)) {
                    { std::lock_guard lock(mutex_); ++progress_.failed; progress_.status = reason; }
                    log("shader warmup: %s capture failed: %s", hash.c_str(), reason.c_str());
                    return;
                }
                {
                    std::lock_guard lock(mutex_);
                    if (!stop.stop_requested()) queue_.push_back(std::move(job));
                }
                changed_.notify_all();
            }, stop, warn);
        } catch (const std::exception& e) {
            { std::lock_guard lock(mutex_); ++progress_.asset_errors; }
            log("shader warmup: %s: %s", utf8(path).c_str(), e.what());
        }
        { std::lock_guard lock(mutex_); ++progress_.scanned; }
    }
}
} // namespace nx::nvn
