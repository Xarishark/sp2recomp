// Four standard VK_EXT_graphics_pipeline_library subsets. Called under gpu_lock;
// no guest pointers, renderer state, compiler workers or independently synced cache.
#pragma once

#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include "pipeline_lru.h"
#include "vk_gen.h"

namespace nx::nvn {

struct PipelineLibraryStats {
    uint64_t built = 0, reused = 0, linked = 0, fallback = 0, failed = 0;
    uint64_t retained_reused = 0;
};

class GraphicsPipelineLibraries {
public:
    using ShaderIdentity = uint64_t (*)(VkShaderModule);
private:
    struct Library;
    using LiveIndex = std::unordered_map<std::string, std::weak_ptr<Library>>;
    struct Library {
        VkDevice device;
        VkPipeline handle;
        LiveIndex& live;
        std::string key;
        Library(VkDevice d, VkPipeline p, LiveIndex& index, const std::string& k)
            : device(d), handle(p), live(index), key(k) {}
        Library(const Library&) = delete;
        Library& operator=(const Library&) = delete;
        ~Library();
    };
    using Libraries = std::array<std::shared_ptr<Library>, 4>;
    using Cache = PipelineLru<std::string, std::shared_ptr<Library>, std::hash<std::string>>;
    ShaderIdentity identity_;
    VkDevice device_;
    bool enabled_;
    // Non-owning lookup also finds libraries retained by linked executables
    // after LRU eviction. Declared before owners so it outlives every Library.
    std::array<LiveIndex, 4> live_;
    std::array<Cache, 4> cache_{{Cache(256), Cache(512), Cache(512), Cache(256)}};
    // Cache eviction drops reuse ownership. Each executable keeps its libraries
    // alive until destroy() is called AFTER the executable's GPU retirement.
    std::unordered_map<VkPipeline, Libraries> executables_;
    PipelineLibraryStats stats_;
    void clear();
public:
    GraphicsPipelineLibraries(VkDevice device, bool enabled, ShaderIdentity identity = nullptr)
        : identity_(identity), device_(device), enabled_(enabled) {}
    ~GraphicsPipelineLibraries();
    GraphicsPipelineLibraries(const GraphicsPipelineLibraries&) = delete;
    GraphicsPipelineLibraries& operator=(const GraphicsPipelineLibraries&) = delete;
    // Unsupported state, library creation or fast-link failure uses the ORIGINAL
    // full create info. Device loss is returned, never retried or concealed.
    VkResult create(VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& full, VkPipeline* pipeline);
    // Handles returned by create() belong to this owner. Never destroy them via
    // vkDestroyPipeline directly: the executable must die before its libraries.
    void destroy(VkPipeline pipeline);
    const PipelineLibraryStats& stats() const { return stats_; }
};

} // namespace nx::nvn
