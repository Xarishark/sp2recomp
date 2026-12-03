// Native, validated Maxwell translation for the development shader cache.
#pragma once
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
#include <unordered_set>
#include <vector>
#include <functional>

namespace nx::nvn {
struct ShaderInfo;
struct ShaderCompileJob {
    std::string hash, directory;
};
// Copy guest bytes now: the game may recycle its shader pool before the worker runs.
bool capture_shader_compile(const uint8_t* code, const uint8_t* control,
                            ShaderCompileJob& job, std::string& error);
// Startup inputs are reproducible from game assets: close their temporary files
// before translation without forcing each one through a physical-disk flush.
bool capture_shader_compile(const uint8_t* code, const uint8_t* control,
                            ShaderCompileJob& job, std::string& error, bool durable);
std::unique_ptr<ShaderInfo> compile_shader(const ShaderCompileJob& job,
                                         std::stop_token stop, std::string& error);
// Startup only: bounded multi-input translation, per-stage validation/publication,
// and individual retry of failed stages. Empty error means that stage succeeded.
void compile_shader_batch(const std::vector<ShaderCompileJob>& jobs,
                          std::stop_token stop, std::vector<std::string>& errors);
// Runtime bundles are atomically committed SPIR-V + resource records, separate
// from the legacy offline results.tsv, so concurrent offline writers cannot lose rows.
bool read_compiled_shader(const std::string& hash, std::string& bytes, std::string& resources);
// Startup inventory: accepts only complete cache entries with valid SPIR-V header,
// matching byte count and successful resource metadata. Does not start a compiler.
std::unordered_set<std::string> compiled_shader_hashes(std::stop_token stop = {});
std::unordered_set<std::string> compiled_shader_hashes(std::stop_token stop,
    const std::function<void(uint64_t,uint64_t)>& progress);
bool shader_compiler_available(std::string& error);
}
