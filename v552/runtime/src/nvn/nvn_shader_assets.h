// Bounded, read-only asset parsing. No guest execution, extraction paths or Vulkan.
#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>

namespace nx::nvn {
using AssetShader = std::function<void(std::span<const uint8_t>, std::span<const uint8_t>)>;
struct ShaderAssetStats { uint64_t stages = 0, unsupported = 0, errors = 0; };
// Controls delivered to the callback are normalized to the runtime's 0x880 bytes;
// shorter on-disk control records are checked then zero-padded, never overread.
ShaderAssetStats scan_shader_asset(std::span<const uint8_t> data, const AssetShader& stage,
                                  std::stop_token stop,
                                  const std::function<void(const std::string&)>& warning);
} // namespace nx::nvn
