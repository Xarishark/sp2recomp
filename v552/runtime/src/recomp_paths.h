#pragma once
#include <cstdlib>
#include <filesystem>
#include <string>
#include "platform.h"

namespace nx::plat {
// One portable-data setting. No migrations or writes happen merely by reading it.
inline std::string cache_root() {
    const char* data = std::getenv("RECOMPLAUNCHER_DATA");
    return data && *data ? std::string(data) + "/cache" : data_root();
}
inline std::string save_root() {
    const char* data = std::getenv("RECOMPLAUNCHER_DATA");
    return data && *data ? std::string(data) + "/saves" : data_root() + "/user/save";
}
inline std::filesystem::path shader_tools_root() {
    const char* tools = std::getenv("NX_SHADER_COMPILER_ROOT");
    return std::filesystem::u8path(tools && *tools ? std::string(tools) : data_root() + "/shader-compiler");
}
}
