// The 1x1 stand-in images sampled where a texture has no usable image (nvn_pipeline.h). Split from nvn_pipeline.cpp
// (700-line rule).
#include <cstdlib>
#include <map>
#include <utility>

#include "nvn_pipeline.h"

namespace nx::nvn {

using namespace nx::vk;

// Keyed by view type AND depth: the format follows shape.depth (D32_SFLOAT for a depth use), so one map entry per
// view type handed a colour dummy to a binding that samples with a depth comparison (the same shape of defect as
// VUID-vkCmdDrawIndexed-None-06479, through the dummy).
std::map<std::pair<VkImageViewType, bool>, GpuImage>& dummies() {
    static std::map<std::pair<VkImageViewType, bool>, GpuImage> d;
    return d;
}

std::pair<VkImageViewType, bool> dummy_key(const ImageShape& shape) { return {view_type(shape), shape.depth}; }

bool dummy_ready(const ImageShape& shape) {
    auto it = dummies().find(dummy_key(shape));
    return it != dummies().end() && it->second.image;
}

VkImageView dummy_view(VkCommandBuffer cb, const ImageShape& shape) {
    VkImageViewType type = view_type(shape);
    auto& d = dummies()[dummy_key(shape)];
    if (d.image) return d.view;
    bool cube = type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D
                   : (type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY) ? VK_IMAGE_TYPE_1D
                                                                                            : VK_IMAGE_TYPE_2D;
    ci.format = shape.depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {1, 1, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = cube ? 6 : 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    p_vkCreateImage(vk_device(), &ci, nullptr, &d.image);
    VkMemoryRequirements req{};
    p_vkGetImageMemoryRequirements(vk_device(), d.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    p_vkAllocateMemory(vk_device(), &ai, nullptr, &d.memory);
    p_vkBindImageMemory(vk_device(), d.image, d.memory, 0);
    d.format = ci.format;
    d.aspect = shape.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    d.layers = ci.arrayLayers;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = d.image;
    vi.viewType = type;
    vi.format = ci.format;
    vi.subresourceRange = {d.aspect, 0, 1, 0, ci.arrayLayers};
    p_vkCreateImageView(vk_device(), &vi, nullptr, &d.view);
    transition(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageSubresourceRange r{d.aspect, 0, 1, 0, ci.arrayLayers};
    if (shape.depth) {
        VkClearDepthStencilValue v{1.0f, 0};
        p_vkCmdClearDepthStencilImage(cb, d.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    } else {
        VkClearColorValue v{};
        if (std::getenv("NX_DUMMY_MAGENTA")) v = {{1.0f, 0.0f, 1.0f, 1.0f}};  // debug: where the dummy is sampled
        p_vkCmdClearColorImage(cb, d.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    }
    transition(cb, d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return d.view;
}

GpuImage* attachment_dummy(VkCommandBuffer cb, VkExtent2D extent, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) format = VK_FORMAT_R8G8B8A8_UNORM;  // render pass objects: nothing to match
    static std::vector<GpuImage*> made;  // never freed: a submitted command buffer may reference a view here
    uint32_t w = std::max(1u, extent.width), h = std::max(1u, extent.height);
    GpuImage* best = nullptr;
    for (GpuImage* d : made)
        if (d->format == format && d->width >= w && d->height >= h && (!best || d->width < best->width)) best = d;
    if (!best) {
        const uint32_t gw = std::max(256u, (w + 255) & ~255u), gh = std::max(256u, (h + 255) & ~255u);
        GpuImage* d = new GpuImage;
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = format;
        ci.extent = {gw, gh, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (p_vkCreateImage(vk_device(), &ci, nullptr, &d->image) != VK_SUCCESS) return nullptr;
        VkMemoryRequirements req{};
        p_vkGetImageMemoryRequirements(vk_device(), d->image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (p_vkAllocateMemory(vk_device(), &ai, nullptr, &d->memory) != VK_SUCCESS) return nullptr;
        p_vkBindImageMemory(vk_device(), d->image, d->memory, 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = d->image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (p_vkCreateImageView(vk_device(), &vi, nullptr, &d->view) != VK_SUCCESS) return nullptr;
        d->format = format, d->aspect = VK_IMAGE_ASPECT_COLOR_BIT, d->width = gw, d->height = gh;
        log("nvn/vk: attachment dummy %ux%u format %d for image-less colour slots", gw, gh, int(format));
        made.push_back(d);
        best = d;
    }
    transition(cb, *best, VK_IMAGE_LAYOUT_GENERAL);
    return best;
}

}  // namespace nx::nvn
