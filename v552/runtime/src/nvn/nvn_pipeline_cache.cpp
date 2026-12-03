// A VkPipelineCache kept on disk (<data root>/pipelines_<vendor>_<device>.bin), and the cost of what the replay
// creates on the fly. Pipelines are compiled the first time a draw needs them, inside the replay: the course's
// stutters when new objects come in (16-42 ms replays on the RTX 3050). The driver checks the cache header itself
// (vendor, device, driver build). Incompatible files are rejected before creation.
// Saved on normal shutdown after pipeline-cache requests, including same-size updates.
// NX_PIPELINE_CACHE=0: no cache (bisecting, or to measure first-run stutter).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

#include "nvn_stats.h"
#include "nvn_vk.h"
#include "platform.h"
#include "recomp_paths.h"

namespace nx::nvn {

using namespace nx::vk;

namespace {

VkPipelineCache g_cache = VK_NULL_HANDLE;
bool g_tried = false;
uint64_t g_cache_revision = 0, g_saved_revision = 0;
std::string g_path;
uint64_t g_pipelines = 0, g_pipeline_ns = 0, g_astc = 0, g_astc_ns = 0;
uint64_t g_total_pipelines = 0, g_total_pipeline_ns = 0;

}  // namespace

static bool compatible_pipeline_cache(const std::vector<uint8_t>& data, const VkPhysicalDeviceProperties& properties) {
    if (data.size() < sizeof(VkPipelineCacheHeaderVersionOne)) return false;
    VkPipelineCacheHeaderVersionOne header{};
    std::memcpy(&header, data.data(), sizeof header);
    return header.headerSize >= sizeof header && header.headerSize <= data.size() &&
           header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header.vendorID == properties.vendorID && header.deviceID == properties.deviceID &&
           std::memcmp(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

VkPipelineCache pipeline_cache() {
    // Both graphics and compute creation request this cache immediately before the
    // driver can change it. A serialized cache can change without changing length.
    ++g_cache_revision;
    if (g_tried) return g_cache;
    g_tried = true;
    if (const char* e = std::getenv("NX_PIPELINE_CACHE"); e && e[0] == '0') return VK_NULL_HANDLE;
    VkPhysicalDeviceProperties p{};
    p_vkGetPhysicalDeviceProperties(vk_physical(), &p);
    char name[64];
    std::snprintf(name, sizeof name, "/pipelines_%04x_%04x.bin", p.vendorID, p.deviceID);
    g_path = plat::cache_root() + name;
    std::vector<uint8_t> data;
    if (FILE* f = plat::fopen_utf8(g_path, "rb")) {
        plat::fseek64(f, 0, SEEK_END);
        int64_t n = plat::ftell64(f);
        plat::fseek64(f, 0, SEEK_SET);
        if (n > 0) data.resize(size_t(n)), data.resize(std::fread(data.data(), 1, data.size(), f));
        std::fclose(f);
    }
    if (!data.empty() && !compatible_pipeline_cache(data, p)) {
        log("nvn/vk: pipeline cache %s is incompatible with this device/driver; starting empty", g_path.c_str());
        data.clear();
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    if (p_vkCreatePipelineCache(vk_device(), &ci, nullptr, &g_cache) != VK_SUCCESS) {
        data.clear();
        ci.initialDataSize = 0, ci.pInitialData = nullptr;  // a cache the driver refuses: start empty
        g_cache = VK_NULL_HANDLE;
        if (p_vkCreatePipelineCache(vk_device(), &ci, nullptr, &g_cache) != VK_SUCCESS) g_cache = VK_NULL_HANDLE;
    }
    log("nvn/vk: pipeline cache %s (%zu bytes loaded)", g_path.c_str(), data.size());
    return g_cache;
}

void pipeline_cache_save() {
    if (!g_cache || g_cache_revision == g_saved_revision) return;
    size_t n = 0;
    if (p_vkGetPipelineCacheData(vk_device(), g_cache, &n, nullptr) != VK_SUCCESS || !n) return;
    std::vector<uint8_t> data(n);
    if (p_vkGetPipelineCacheData(vk_device(), g_cache, &n, data.data()) != VK_SUCCESS) return;
    std::string tmp = g_path + ".tmp";
    if (FILE* f = plat::fopen_utf8(tmp, "wb")) {
        bool ok = std::fwrite(data.data(), 1, n, f) == n;
        ok = std::fclose(f) == 0 && ok;
        // Replace only after the complete temporary file is closed successfully.
        // filesystem::rename replaces an existing file on Windows too, using UTF-8 paths.
        if (ok) {
            std::error_code error;
            std::filesystem::rename(std::filesystem::u8path(tmp), std::filesystem::u8path(g_path), error);
            if (!error) g_saved_revision = g_cache_revision;
        }
    }
}

void note_pipeline_created(uint64_t ns) {
    g_pipelines++, g_pipeline_ns += ns;
    ++g_total_pipelines;
    g_total_pipeline_ns += ns;
    if (host_stats_on()) {
        g_host_stats.pipe_builds.fetch_add(1, std::memory_order_relaxed);
        g_host_stats.pipe_build_ns.fetch_add(ns, std::memory_order_relaxed);
    }
}
// Called under the GPU lock, like pipeline creation and the frame-time CSV writer.
// Lifetime totals survive creation_log's timing-window resets.
void pipeline_compile_totals(uint64_t& count, uint64_t& ns) {
    count = g_total_pipelines;
    ns = g_total_pipeline_ns;
}

void note_astc_decoded(uint64_t ns) { g_astc++, g_astc_ns += ns; }

// One line per timing window (nvn_vk.cpp log_timing): what the replay created, and the time it took.
void creation_log(uint64_t frames) {
    static const bool verbose = [] {
        const char* env = std::getenv("NX_RENDER_STATS");
        return env && std::atoi(env) != 0;
    }();
    if (verbose) {
        if (g_pipelines || g_astc)
            log("nvn/vk: created over %llu frames: %llu pipelines (%.1f ms), %llu ASTC textures decoded (%.1f ms)",
                (unsigned long long)frames, (unsigned long long)g_pipelines, double(g_pipeline_ns) / 1e6,
                (unsigned long long)g_astc, double(g_astc_ns) / 1e6);
        log("nvn/vk: images live: %llu (%llu MB), pipelines live: %llu", (unsigned long long)g_image_live_count.load(),
            (unsigned long long)(g_image_live_bytes.load() >> 20), (unsigned long long)g_pipelines_alive.load());
        image_stats_log();
        image_holder_log();
    }
    g_pipelines = g_pipeline_ns = g_astc = g_astc_ns = 0;
    // Serializing hundreds of MB on the render thread is a visible periodic hitch.
    // Normal shutdown saves the cache; timed checkpoints are an explicit recovery diagnostic.
    static const uint64_t save_interval = [] {
        const char* env = std::getenv("NX_PIPELINE_CACHE_SAVE_INTERVAL");
        return env ? std::strtoull(env, nullptr, 10) : 0ull;
    }();
    static uint64_t elapsed = 0;
    elapsed += frames;
    if (save_interval && elapsed >= save_interval) {
        pipeline_cache_save();
        elapsed = 0;
    }
}

}  // namespace nx::nvn
