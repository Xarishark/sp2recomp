#include <nx/mesh_failure_capture.h>
#include <nx/runtime.h>
#include "platform.h"
#include "nvn/nvn.h"
#include <algorithm>
#include <shared_mutex>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace nx {
#ifdef _WIN32
namespace {
namespace fs = std::filesystem;
std::atomic_flag captured = ATOMIC_FLAG_INIT;

void read(uint64_t address, void* out, size_t length) {
    SIZE_T copied = 0;
    if (!address || address > UINT64_MAX - length ||
        !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, length, &copied) ||
        copied != length) throw std::runtime_error("unreadable mesh diagnostic input");
}
template<class T, size_t N> T value(const std::array<uint8_t, N>& bytes, size_t offset) {
    T result;
    std::memcpy(&result, bytes.data() + offset, sizeof result);
    return result;
}
void plain(const fs::path& path) {
    for (auto p = path; !p.empty(); p = p.parent_path()) {
        const DWORD attributes = GetFileAttributesW(p.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("inaccessible or linked diagnostic path");
        if (p == p.parent_path()) break;
    }
}
void write(const fs::path& path, const void* data, size_t length) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot create exclusive diagnostic file");
    DWORD written = 0;
    const bool ok = length <= MAXDWORD && WriteFile(file, data, DWORD(length), &written, nullptr) &&
                    written == length && FlushFileBuffers(file);
    CloseHandle(file);
    if (!ok) throw std::runtime_error("cannot complete diagnostic file");
}

// Best-effort additions to the pinned fault snapshot. Validate the two exact
// caller return addresses before interpreting a saved register as a mesh object.
// No guest calls, register edits, blocking registry locks, or virtual-pool maps.
void capture_mesh_input(const fs::path& output, const CPU& cpu) noexcept {
    try {
        std::array<uint64_t, 2> allocator_frame{}, caller_frame{};
        read(cpu.x[29], allocator_frame.data(), sizeof allocator_frame);
        if (allocator_frame[1] != kModuleBase + 0x122094) return;
        read(allocator_frame[0], caller_frame.data(), sizeof caller_frame);
        if (caller_frame[1] != kModuleBase + 0x120af8 || allocator_frame[0] < 8) return;
        uint64_t object = 0;
        read(allocator_frame[0] - 8, &object, sizeof object); // saved x19 of main_00120264
        std::array<uint8_t, 0x500> mesh{};
        read(object, mesh.data(), mesh.size());
        if (value<uint32_t>(mesh, 0x4f0) != 128 || value<uint32_t>(mesh, 0x4f4) != 128) return;
        write(output / "mesh-object.bin", mesh.data(), mesh.size());
        const auto handle = value<uint64_t>(mesh, 0x10);
        const auto offset = value<uint32_t>(mesh, 0x18);
        const auto format = value<uint16_t>(mesh, 0x64);
        uint64_t memory = 0, size = 0;
        uint32_t flags = 0;
        std::vector<uint8_t> raw;
        std::string status = "registry busy";
        {
            std::shared_lock lock(nvn::objects_lock(), std::try_to_lock);
            if (lock.owns_lock()) {
                auto it = nvn::objects().find(handle);
                const auto* pool = it == nvn::objects().end() ? nullptr :
                    dynamic_cast<const nvn::MemoryPool*>(it->second.get());
                status = "physical pool unavailable";
                if (pool && pool->memory && offset < pool->size &&
                    pool->memory <= UINT64_MAX - offset) {
                    memory = pool->memory; size = pool->size; flags = pool->flags;
                    // Raw bytes, not an inferred format conversion or row layout.
                    raw.resize(size_t(std::min<uint64_t>(pool->size - offset, 65536)));
                    read(pool->memory + offset, raw.data(), raw.size());
                    status = "physical bytes captured";
                }
            }
        }
        if (!raw.empty()) write(output / "source-pool-bytes.bin", raw.data(), raw.size());
        std::ostringstream meta;
        meta << "{\n  \"mesh_address\": " << object << ",\n"
             << "  \"pool_handle\": " << handle << ", \"pool_offset\": " << offset << ",\n"
             << "  \"engine_format\": " << format << ",\n"
             << "  \"pool_memory\": " << memory << ", \"pool_size\": " << size << ",\n"
             << "  \"pool_flags\": " << flags << ", \"source_bytes\": " << raw.size() << ",\n"
             << "  \"status\": \"" << status << "\",\n"
             << "  \"layout_inferred\": false, \"guest_memory_modified\": false\n}\n";
        const auto result = meta.str();
        write(output / "mesh-input.json", result.data(), result.size());
    } catch (...) {
        // Optional input evidence cannot prevent the original field/CPU capture
        // or replace/suppress the original exception.
    }
}

}
#endif

bool capture_mesh_failure(const CPU& cpu, uint64_t fault_address) noexcept {
#ifdef _WIN32
    const char* option = std::getenv("NX_CAPTURE_MESH_FAILURE");
    if (!option || std::strcmp(option, "1") || fault_address >= 0x1000 || cpu.x[23] != 0 ||
        cpu.x[30] != kModuleBase + 0x121250) return false;
    try {
        std::array<uint8_t, 0x100> pool{};
        read(cpu.x[26], pool.data(), pool.size());
        const auto used = value<uint32_t>(pool, 0x18), capacity = value<uint32_t>(pool, 0x30);
        const auto width = value<uint32_t>(pool, 0xf0), height = value<uint32_t>(pool, 0xf4);
        const auto count = value<uint32_t>(pool, 0xa8);
        if (capacity != 49152 || used < capacity || width != 128 || height != 128 || count != 16384)
            return false;
        std::array<float, 128 * 128> field{};
        std::array<uint8_t, 0x80> globals{};
        read(value<uint64_t>(pool, 0xb0), field.data(), sizeof field);
        read(kModuleBase + 0x2d5f280, globals.data(), globals.size());
        if (captured.test_and_set()) return false;

        const auto input = fs::u8path(plat::data_root());
        for (const auto& part : input)
            if (part == "..") throw std::runtime_error("parent traversal in diagnostic root");
        const auto root = fs::absolute(input);
        plain(root);
        if (!fs::is_directory(root)) throw std::runtime_error("diagnostic data root is not a directory");
        const auto parent = root.parent_path() / "logs";
        fs::create_directory(parent);
        plain(parent);
        fs::path output;
        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        for (unsigned n = 0; n < 100; ++n) {
            auto candidate = parent / ("mesh-failure-" + std::to_string(stamp) + "-" + std::to_string(n));
            if (fs::create_directory(candidate)) { output = candidate; break; }
        }
        if (output.empty()) throw std::runtime_error("cannot create exclusive diagnostic directory");
        plain(output);
        write(output / "field.f32", field.data(), sizeof field);
        write(output / "pool.bin", pool.data(), pool.size());
        write(output / "mesh-globals.bin", globals.data(), globals.size());
        write(output / "cpu.bin", &cpu, sizeof cpu);
        capture_mesh_input(output, cpu);
        std::ostringstream json;
        json << "{\n  \"main_build_id\": \"592c7051a4e620563d0296096d8f0ac500000000000000000000000000000000\",\n"
             << "  \"width\": " << width << ", \"height\": " << height << ",\n"
             << "  \"used\": " << used << ", \"capacity\": " << capacity << ",\n"
             << "  \"edge_pointers\": " << value<uint32_t>(pool, 0x78) << ",\n"
             << "  \"pool_address\": " << cpu.x[26] << ", \"guest_lr\": " << cpu.x[30] << ",\n"
             << "  \"field_format\": \"16384 little-endian float32 samples after actual CPU sampling\",\n"
             << "  \"cpu_bytes\": " << sizeof cpu << ",\n"
             << "  \"guest_memory_modified\": false, \"exception_suppressed\": false\n}\n";
        const auto text = json.str();
        // Completion marker is last and flushed before the original exception exits.
        write(output / "manifest.json", text.data(), text.size());
        const auto encoded = output.u8string();
        log("mesh diagnostic: captured failing field: %s (original exception is not suppressed)",
            std::string(encoded.begin(), encoded.end()).c_str());
        return true;
    } catch (const std::exception& error) {
        log("mesh diagnostic: capture failed: %s (original exception is not suppressed)", error.what());
    } catch (...) {
        log("mesh diagnostic: capture failed (original exception is not suppressed)");
    }
#else
    (void)cpu; (void)fault_address;
#endif
    return false;
}
}
