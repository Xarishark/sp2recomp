// Extracted local add-on content only; absent directories never imply ownership.
#pragma once
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nx::aoc {
namespace fs = std::filesystem;

// Component-wise containment, including existing symlinks/junctions. Reject
// Windows drive/stream syntax even when tests run on a Unix host.
inline fs::path contained(const fs::path& root, std::string relative) {
    std::replace(relative.begin(), relative.end(), '\\', '/');
    if (relative.find(':') != std::string::npos || relative.find('\0') != std::string::npos) return {};
    fs::path rel;
    try { rel = fs::u8path(relative); }
    catch (const fs::filesystem_error&) { return {}; }
    if (rel.is_absolute() || rel.has_root_name()) return {};
    for (const auto& part : rel) {
        if (part == "..") return {};
        // Win32 trims trailing dots/spaces: ".. " must not become a parent
        // traversal after the filesystem containment check has succeeded.
        const auto& name = part.native();
        if (part != "." && !name.empty() && (name.back() == '.' || name.back() == ' ')) return {};
    }
    std::error_code ec;
    fs::path base = fs::weakly_canonical(root, ec);
    if (ec || base.empty()) return {};
    fs::path target = fs::weakly_canonical(base / rel, ec);
    if (ec || target.empty()) return {};
    auto b = base.begin(), t = target.begin();
    for (; b != base.end(); ++b, ++t)
        if (t == target.end() || *t != *b) return {};
    return target;
}

inline fs::path romfs(const fs::path& data, int32_t index) {
    if (index < 0) return {};
    fs::path path = contained(data / "aoc", std::to_string(index) + "/romfs");
    std::error_code ec;
    if (path.empty() || !fs::is_directory(path, ec) || ec) return {};
    fs::directory_iterator entries(path, ec);
    return !ec && entries != fs::directory_iterator{} ? path : fs::path{};
}

inline std::vector<int32_t> list(const fs::path& data) {
    std::vector<int32_t> result;
    std::error_code ec;
    fs::directory_iterator it(data / "aoc", ec), end;
    while (!ec && it != end) {
        std::string name;
        const auto filename = it->path().filename().native();
        for (auto ch : filename) {
            if (ch < '0' || ch > '9') { name.clear(); break; }
            name.push_back(static_cast<char>(ch));
        }
        int32_t index = -1;
        auto [last, error] = std::from_chars(name.data(), name.data() + name.size(), index);
        if (error == std::errc{} && last == name.data() + name.size() && index >= 0 &&
                std::to_string(index) == name && !romfs(data, index).empty())
            result.push_back(index);
        it.increment(ec);
    }
    std::sort(result.begin(), result.end());
    return result;
}
}  // namespace nx::aoc
