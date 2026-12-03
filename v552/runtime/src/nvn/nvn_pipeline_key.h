#pragma once
#include "nvn_pipeline.h"
#include <algorithm>
namespace nx::nvn {
// DepthStencilInfo carries one alignment gap after its three byte flags. NVN
// state records can copy arbitrary stack padding into it; padding is not state.
inline ByteKey<sizeof(PipelineKey)> canonical_pipeline_key(const PipelineKey& key) {
    // PATCH-PIPELINE-EFFECTIVE-STATE: key the state consumed below, rather than
    // stale bindings left by preceding draws. Keep the caller's state untouched.
    PipelineKey effective = key;
    bool attributes_used[16] = {}, streams_used[16] = {};
    effective.attrib_count = 0;
    if (key.vs)
        for (const ShaderIo& input : key.vs->refl.inputs) {
            if (input.location >= 16 || input.location >= key.attrib_count) continue;
            attributes_used[input.location] = true;
            effective.attrib_count = std::max(effective.attrib_count, input.location + 1);
            const auto& attribute = key.attribs[input.location];
            if (attribute.stream < 15 && vk_vertex_format(attribute.format) != VK_FORMAT_UNDEFINED)
                streams_used[attribute.stream] = true;
        }
    for (size_t i = 0; i < 16; ++i) {
        if (!attributes_used[i]) effective.attribs[i] = {};
        if (!streams_used[i]) effective.streams[i] = {};
        else effective.streams[i].divisor = effective.streams[i].divisor ? 1 : 0;
    }
    // stream_count is not consulted: bindings are selected by the attributes.
    effective.stream_count = 0;
    // The current Vulkan encoder has neither an alpha test nor a logic op.
    effective.color.alpha_test = effective.color.logic_op = 0;
    effective.depth.depth_test=key.depth.depth_test?1:0;
    effective.depth.depth_write=key.depth.depth_write?1:0;
    effective.depth.stencil_test=key.depth.stencil_test?1:0;
    if(!key.depth.stencil_test || key.depth_format==VK_FORMAT_UNDEFINED){
        for(unsigned face=0;face<2;++face){
            effective.depth.stencil_func[face]=effective.depth.stencil_fail[face]=0;
            effective.depth.depth_fail[face]=effective.depth.depth_pass[face]=0;
        }
    }
    // Preserve flags that select the renderer's inert-depth cull rule. Also
    // preserve compare state whenever the diagnostic/Metal slack uses it.
    if(!key.depth.depth_test&&!equal_slack_pass(key.depth))effective.depth.depth_func=0;
    effective.polygon.front=key.polygon.front?1:0;
    effective.polygon.mode=key.polygon.mode<=1?key.polygon.mode:2;
    const uint32_t offset_bit=1u<<effective.polygon.mode;
    effective.polygon.offset_enables=key.polygon.offset_enables&offset_bit;
    effective.depth_clamp=key.depth_clamp&&vk_features().depthClamp?1:0;
    effective.alpha_to_coverage=key.alpha_to_coverage?1:0;
    for (size_t i = 0; i < 8; ++i) {
        effective.blend[i].target = 0; // array position selects the attachment
        if (i >= key.color_count) {
            effective.blend[i] = {};
            effective.color.blend_enable[i] = 0;
            effective.mask.mask[i] = 0;
            effective.color_formats[i] = VK_FORMAT_UNDEFINED;
            effective.ufloat_colors &= ~(1u << i);
        } else {
            effective.mask.mask[i] &= 0xF;
            effective.color.blend_enable[i] = effective.color.blend_enable[i] ? 1 : 0;
            if (!effective.color.blend_enable[i]) {
                effective.blend[i] = {};
                effective.ufloat_colors &= ~(1u << i);
            }
        }
    }
    ByteKey<sizeof(PipelineKey)> result;
    std::memcpy(result.b, &effective, sizeof effective);
    constexpr size_t padding_begin = offsetof(DepthStencilInfo, stencil_test) + sizeof(key.depth.stencil_test);
    constexpr size_t padding_end = offsetof(DepthStencilInfo, depth_func);
    static_assert(padding_begin <= padding_end);
    std::memset(result.b + offsetof(PipelineKey, depth) + padding_begin, 0, padding_end - padding_begin);
    return result;
}

}
