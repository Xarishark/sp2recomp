#pragma once
#include "nvn_shader_compile.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nx::nvn {
struct ShaderWarmupProgress {
    uint64_t files = 0, scanned = 0, unique = 0, cached = 0, built = 0, failed = 0, asset_errors = 0;
    unsigned active = 0, queued = 0, workers = 0;
    bool scanning = true, finished = false, stopping = false, fatal_error = false;
    std::string status = "Checking compiler and existing shader cache...";
};
// A startup-only pool: compiled modules are validated/persisted then released,
// NOT loaded wholesale into the renderer's lifetime-long ShaderInfo cache.
class ShaderWarmup {
    mutable std::mutex mutex_;
    std::condition_variable_any changed_;
    std::stop_source stop_;
    ShaderWarmupProgress progress_;
    std::deque<ShaderCompileJob> queue_;
    std::vector<std::jthread> workers_;
    std::jthread scanner_; // joined before queues/progress are destroyed
    void scan();
    void worker();
public:
    ShaderWarmup();
    ~ShaderWarmup();
    ShaderWarmup(const ShaderWarmup&) = delete;
    ShaderWarmup& operator=(const ShaderWarmup&) = delete;
    void cancel();
    ShaderWarmupProgress progress() const;
};
// Separate-process entry point; never calls the guest bootstrap or Vulkan.
// Partial means the scan finished but some stages/assets could not be prepared;
// gameplay still has its existing asynchronous first-use compiler for these.
enum class ShaderPreparationResult : int { Complete = 0, Fatal = 1, Partial = 2, Cancelled = 3 };
ShaderPreparationResult prepare_shader_warmup();
} // namespace nx::nvn
