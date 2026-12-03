// Native, validated Maxwell translation for the development shader cache.
#pragma once
#include <cstdint>
#include <memory>
#include <stop_token>
#include <string>
#include <unordered_set>

namespace nx::nvn {
struct ShaderInfo;
struct ShaderCompileJob {
    std::string hash, directory;
};
// Copy guest bytes now: the game may recycle its shader pool before the worker runs.
bool capture_shader_compile(const uint8_t* code, const uint8_t* control,
                            ShaderCompileJob& job, std::string& error);
std::unique_ptr<ShaderInfo> compile_shader(const ShaderCompileJob& job,
                                         std::stop_token stop, std::string& error);
// Runtime bundles are atomically committed SPIR-V + resource records, separate
// from the legacy offline results.tsv, so concurrent offline writers cannot lose rows.
bool read_compiled_shader(const std::string& hash, std::string& bytes, std::string& resources);
// Startup inventory: accepts only complete cache entries with valid SPIR-V header,
// matching byte count and successful resource metadata. Does not start a compiler.
std::unordered_set<std::string> compiled_shader_hashes(std::stop_token stop = {});
bool shader_compiler_available(std::string& error);
}
