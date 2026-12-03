#include "nvn_pipeline_library.h"
#include <cstring>
#include <vector>

namespace nx::nvn {
using namespace nx::vk;
namespace {

// Keys contain values, never C-structure padding, transient pNext/array pointers
// or unconsumed pipeline state. The renderer supplies stable identities for its
// actual patched variants; native shader handles may be destroyed and recycled.
struct Key {
    std::string bytes;
    template<class T> void add(const T& value) {
        bytes.append(reinterpret_cast<const char*>(&value), sizeof value);
    }
    template<class... T> void values(const T&... value) { (add(value), ...); }
};

void multisample(Key& k, const VkPipelineMultisampleStateCreateInfo& s) {
    k.values(s.flags, s.rasterizationSamples, s.sampleShadingEnable, s.minSampleShading,
             s.alphaToCoverageEnable, s.alphaToOneEnable);
}
void stencil(Key& k, const VkStencilOpState& s,bool enabled) {
    // The supported encoder declares masks/reference dynamic. Disabled stencil
    // ops are not consumed either, so neither can create a shader-library variant.
    k.values(enabled?s.failOp:VK_STENCIL_OP_KEEP,enabled?s.passOp:VK_STENCIL_OP_KEEP,
        enabled?s.depthFailOp:VK_STENCIL_OP_KEEP,enabled?s.compareOp:VK_COMPARE_OP_ALWAYS);
}

struct Parts {
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkPipelineRenderingCreateInfo shader_rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineLibraryCreateInfoEXT subset[4]{};
    VkGraphicsPipelineCreateInfo info[4]{};
    VkPipelineShaderStageCreateInfo vertex{}, fragment{};
    const VkPipelineCreationFeedbackCreateInfo* feedback = nullptr;
    std::array<Key, 4> key;

    bool prepare(const VkGraphicsPipelineCreateInfo& full, GraphicsPipelineLibraries::ShaderIdentity identity) {
        // Deliberately limited to the existing single-sample dynamic-rendering
        // encoder. New/unknown extensions and legacy render passes keep the
        // proven monolithic path rather than silently losing any state.
        if (full.flags || full.renderPass || full.subpass || full.pTessellationState ||
            !full.layout || full.stageCount < 1 || full.stageCount > 2 || !full.pStages ||
            !full.pVertexInputState || !full.pInputAssemblyState || !full.pViewportState ||
            !full.pRasterizationState || !full.pMultisampleState || !full.pDepthStencilState ||
            !full.pColorBlendState || !full.pDynamicState) return false;
        bool found_rendering = false;
        for (auto next = static_cast<const VkBaseInStructure*>(full.pNext); next; next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                if (found_rendering) return false;
                rendering = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(next);
                rendering.pNext = nullptr;
                found_rendering = true;
            } else if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO) {
                if (feedback) return false;
                feedback = reinterpret_cast<const VkPipelineCreationFeedbackCreateInfo*>(next);
            } else return false;
        }
        if (!found_rendering || rendering.colorAttachmentCount > 8 ||
            (rendering.colorAttachmentCount && !rendering.pColorAttachmentFormats)) return false;
        const auto& vi = *full.pVertexInputState;
        const auto& ia = *full.pInputAssemblyState;
        const auto& vp = *full.pViewportState;
        const auto& rs = *full.pRasterizationState;
        const auto& ms = *full.pMultisampleState;
        const auto& ds = *full.pDepthStencilState;
        const auto& cb = *full.pColorBlendState;
        const auto& dy = *full.pDynamicState;
        if (vi.pNext || ia.pNext || rs.pNext || ms.pNext || ds.pNext || cb.pNext || dy.pNext ||
            vi.vertexBindingDescriptionCount > 16 || vi.vertexAttributeDescriptionCount > 16 ||
            (vi.vertexBindingDescriptionCount && !vi.pVertexBindingDescriptions) ||
            (vi.vertexAttributeDescriptionCount && !vi.pVertexAttributeDescriptions) ||
            vp.viewportCount != 1 || vp.scissorCount != 1 || rs.rasterizerDiscardEnable ||
            ms.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT || ms.sampleShadingEnable ||
            ms.alphaToOneEnable || ms.pSampleMask ||
            cb.attachmentCount != rendering.colorAttachmentCount ||
            (cb.attachmentCount && !cb.pAttachments) ||
            dy.dynamicStateCount != 7 || !dy.pDynamicStates) return false;
        const VkDynamicState expected[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS};
        for (size_t n = 0; n < 7; ++n) if (dy.pDynamicStates[n] != expected[n]) return false;
        VkBool32 negative_one = VK_FALSE;
        if (vp.pNext) {
            auto clip = static_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(vp.pNext);
            if (clip->sType != VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT || clip->pNext)
                return false;
            negative_one = clip->negativeOneToOne;
        }
        for (uint32_t n = 0; n < full.stageCount; ++n) {
            const auto& s = full.pStages[n];
            if (s.pNext || s.pSpecializationInfo || !s.module || !s.pName || std::strcmp(s.pName, "main")) return false;
            if (s.stage == VK_SHADER_STAGE_VERTEX_BIT && !vertex.module) vertex = s;
            else if (s.stage == VK_SHADER_STAGE_FRAGMENT_BIT && !fragment.module) fragment = s;
            else return false;
        }
        if (!vertex.module) return false;
        auto shader_id = [identity](VkShaderModule module) {
            uint64_t id = 0;
            if (identity) return module ? identity(module) : id;
            static_assert(sizeof module <= sizeof id);
            std::memcpy(&id, &module, sizeof module);
            return id;
        };
        const uint64_t vertex_id = shader_id(vertex.module), fragment_id = shader_id(fragment.module);
        // An unregistered native handle must not collide with absent/old shaders.
        if (!vertex_id || (fragment.module && !fragment_id)) return false;

        constexpr VkGraphicsPipelineLibraryFlagsEXT flags[] = {
            VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
            VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
            VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
        shader_rendering.viewMask = rendering.viewMask; // formats belong ONLY to fragment output
        for (size_t n = 0; n < 4; ++n) {
            subset[n] = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
            subset[n].flags = flags[n];
            info[n] = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            info[n].flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            info[n].pNext = &subset[n];
        }
        info[0].pVertexInputState = &vi;
        info[0].pInputAssemblyState = &ia;
        info[1].stageCount = 1;
        info[1].pStages = &vertex;
        info[1].layout = full.layout;
        info[1].pViewportState = &vp;
        info[1].pRasterizationState = &rs;
        info[1].pDynamicState = &dy;
        subset[1].pNext = &shader_rendering;
        info[2].stageCount = fragment.module ? 1 : 0;
        info[2].pStages = fragment.module ? &fragment : nullptr;
        info[2].layout = full.layout;
        info[2].pDepthStencilState = &ds;
        info[2].pMultisampleState = &ms;
        info[2].pDynamicState = &dy;
        subset[2].pNext = &shader_rendering;
        info[3].pColorBlendState = &cb;
        info[3].pMultisampleState = &ms;
        info[3].pDynamicState = &dy;
        subset[3].pNext = &rendering;

        auto& v = key[0];
        v.values(vi.flags, vi.vertexBindingDescriptionCount, vi.vertexAttributeDescriptionCount);
        for (uint32_t n = 0; n < vi.vertexBindingDescriptionCount; ++n) {
            const auto& b = vi.pVertexBindingDescriptions[n]; v.values(b.binding, b.stride, b.inputRate);
        }
        for (uint32_t n = 0; n < vi.vertexAttributeDescriptionCount; ++n) {
            const auto& a = vi.pVertexAttributeDescriptions[n]; v.values(a.location, a.binding, a.format, a.offset);
        }
        v.values(ia.flags, ia.topology, ia.primitiveRestartEnable);
        auto& p = key[1];
        p.values(vertex.flags, vertex_id, full.layout, shader_rendering.viewMask, vp.flags,
            vp.viewportCount, vp.scissorCount, negative_one, rs.flags, rs.depthClampEnable,
            rs.rasterizerDiscardEnable, rs.polygonMode, rs.cullMode, rs.frontFace, rs.depthBiasEnable,
            rs.lineWidth); // depth-bias values are dynamic in every accepted pipeline
        auto& f = key[2];
        f.values(fragment.flags, fragment_id, full.layout, shader_rendering.viewMask, ds.flags,
            ds.depthTestEnable, ds.depthTestEnable?ds.depthWriteEnable:VK_FALSE,
            ds.depthTestEnable?ds.depthCompareOp:VK_COMPARE_OP_ALWAYS,ds.depthBoundsTestEnable,
            ds.stencilTestEnable, ds.depthBoundsTestEnable?ds.minDepthBounds:0.0f,
            ds.depthBoundsTestEnable?ds.maxDepthBounds:1.0f);
        stencil(f, ds.front,ds.stencilTestEnable); stencil(f, ds.back,ds.stencilTestEnable);
        // Multisample state belongs to both fragment subsets. Keep coverage
        // variants distinct while reusing vertex/pre-raster libraries.
        multisample(f, ms);
        auto& o = key[3];
        o.values(rendering.colorAttachmentCount, rendering.depthAttachmentFormat, rendering.stencilAttachmentFormat,
            cb.flags, cb.logicOpEnable, cb.logicOp, cb.attachmentCount);
        for (uint32_t n = 0; n < rendering.colorAttachmentCount; ++n) o.add(rendering.pColorAttachmentFormats[n]);
        for (uint32_t n = 0; n < cb.attachmentCount; ++n) {
            const auto& b = cb.pAttachments[n];
            o.values(b.blendEnable,b.blendEnable?b.srcColorBlendFactor:VK_BLEND_FACTOR_ZERO,
                b.blendEnable?b.dstColorBlendFactor:VK_BLEND_FACTOR_ZERO,b.blendEnable?b.colorBlendOp:VK_BLEND_OP_ADD,
                b.blendEnable?b.srcAlphaBlendFactor:VK_BLEND_FACTOR_ZERO,
                b.blendEnable?b.dstAlphaBlendFactor:VK_BLEND_FACTOR_ZERO,b.blendEnable?b.alphaBlendOp:VK_BLEND_OP_ADD,b.colorWriteMask);
        }
        // Blend constants are dynamic in the exact seven-state scheme checked above.
        multisample(o, ms);
        return true;
    }
};
} // namespace

GraphicsPipelineLibraries::Library::~Library() {
    p_vkDestroyPipeline(device, handle, nullptr);
    const auto found = live.find(key);
    if (found != live.end() && found->second.expired()) live.erase(found);
}
void GraphicsPipelineLibraries::clear() {
    for (auto& cache : cache_) cache.clear([](const auto&) {});
}
void GraphicsPipelineLibraries::destroy(VkPipeline pipeline) {
    if (!pipeline) return;
    auto found = executables_.find(pipeline);
    if (found == executables_.end()) return;
    p_vkDestroyPipeline(device_, pipeline, nullptr);
    executables_.erase(found); // release dependencies ONLY after destroying the executable
}
GraphicsPipelineLibraries::~GraphicsPipelineLibraries() {
    while (!executables_.empty()) destroy(executables_.begin()->first);
    clear();
}

VkResult GraphicsPipelineLibraries::create(VkPipelineCache cache, const VkGraphicsPipelineCreateInfo& full,
                                           VkPipeline* pipeline) {
    *pipeline = VK_NULL_HANDLE;
    Parts parts;
    if (enabled_ && parts.prepare(full, identity_)) {
        Libraries dependencies;
        VkPipeline libraries[4]{};
        VkResult result = VK_SUCCESS;
        for (size_t n = 0; n < 4; ++n) {
            if (const auto* found = cache_[n].find(parts.key[n].bytes)) {
                dependencies[n] = *found;
                ++stats_.reused;
            } else {
                const auto retained = live_[n].find(parts.key[n].bytes);
                if (retained != live_[n].end()) dependencies[n] = retained->second.lock();
                if (dependencies[n]) {
                    ++stats_.reused;
                    ++stats_.retained_reused;
                } else {
                    result = p_vkCreateGraphicsPipelines(device_, cache, 1, &parts.info[n], nullptr, &libraries[n]);
                    if (result != VK_SUCCESS || !libraries[n]) {
                        if (libraries[n]) p_vkDestroyPipeline(device_, libraries[n], nullptr);
                        libraries[n] = VK_NULL_HANDLE;
                        break;
                    }
                    ++stats_.built;
                    dependencies[n] = std::make_shared<Library>(device_, libraries[n], live_[n], parts.key[n].bytes);
                    live_[n][parts.key[n].bytes] = dependencies[n];
                }
                cache_[n].insert(parts.key[n].bytes, dependencies[n], [](const auto&) {});
            }
            libraries[n] = dependencies[n]->handle;
        }
        if (result == VK_SUCCESS && libraries[0] && libraries[1] && libraries[2] && libraries[3]) {
            VkPipelineLibraryCreateInfoKHR link{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
            link.pNext = &parts.rendering;
            VkPipelineCreationFeedbackCreateInfo feedback{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
            if (parts.feedback) {
                // Linked shaders come from libraries: stageCount is zero. Keep
                // pipeline feedback, but do not claim two inline stage results.
                feedback = *parts.feedback;
                feedback.pipelineStageCreationFeedbackCount = 0;
                feedback.pPipelineStageCreationFeedbacks = nullptr;
                feedback.pNext = link.pNext;
                link.pNext = &feedback;
            }
            link.libraryCount = 4;
            link.pLibraries = libraries;
            VkGraphicsPipelineCreateInfo final{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            final.pNext = &link;
            final.layout = full.layout;
            result = p_vkCreateGraphicsPipelines(device_, cache, 1, &final, nullptr, pipeline);
            if (result == VK_SUCCESS && *pipeline) {
                executables_.emplace(*pipeline, std::move(dependencies));
                ++stats_.linked;
                return result;
            }
            if (*pipeline) p_vkDestroyPipeline(device_, *pipeline, nullptr);
            *pipeline = VK_NULL_HANDLE;
        }
        ++stats_.failed;
        enabled_ = false; // one failure, not a retry/compile storm on every draw
        clear();
        if (result == VK_ERROR_DEVICE_LOST) return result;
    }
    ++stats_.fallback;
    auto result = p_vkCreateGraphicsPipelines(device_, cache, 1, &full, nullptr, pipeline);
    if (result == VK_SUCCESS && *pipeline) executables_.emplace(*pipeline, Libraries{});
    else if (*pipeline) {
        p_vkDestroyPipeline(device_, *pipeline, nullptr);
        *pipeline = VK_NULL_HANDLE;
    }
    return result;
}
} // namespace nx::nvn
