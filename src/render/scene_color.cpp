#include "kiln/render/scene_color.hpp"

#include "kiln/core/assert.hpp"

#include <array>
#include <utility>

namespace kiln {
std::expected<SceneSamplers, std::string> SceneSamplers::create(const GpuContext& gpu)
{
    auto color = Sampler::create(gpu, {.filter = VK_FILTER_LINEAR,
                                       .mipmap = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                       .debug_name = "scene color"});
    if (!color) {
        return std::unexpected(std::move(color.error()));
    }
    auto depth = Sampler::create(gpu, {.filter = VK_FILTER_NEAREST,
                                       .mipmap = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                       .debug_name = "scene depth"});
    if (!depth) {
        return std::unexpected(std::move(depth.error()));
    }
    return SceneSamplers{.color = std::move(*color), .depth = std::move(*depth)};
}

void record_scene_color_capture(VkCommandBuffer cmd, RenderGraph& graph, const SceneCopyImages& images) noexcept
{
    const GraphImage& color = graph.image(images.color);
    const GraphImage& depth = graph.image(images.depth);
    const GraphImage& color_copy = graph.image(images.color_copy);
    const GraphImage& depth_copy = graph.image(images.depth_copy);
    const VkExtent2D extent = color.extent;
    KILN_ASSERT(color_copy.extent.width == extent.width && color_copy.extent.height == extent.height &&
                    depth.extent.width == extent.width && depth.extent.height == extent.height &&
                    depth_copy.extent.width == extent.width && depth_copy.extent.height == extent.height &&
                    color_copy.format == color.format && depth_copy.format == depth.format,
                "the scene copies must match the color and depth targets");
    vkCmdEndRendering(cmd);
    graph.begin_pass(cmd, "scene copy",
                     std::array{ImageAccess{images.color, ImageUse::CopyFrom},
                                ImageAccess{images.depth, ImageUse::CopyFrom},
                                ImageAccess{images.color_copy, ImageUse::CopyTo, Contents::Discard},
                                ImageAccess{images.depth_copy, ImageUse::CopyTo, Contents::Discard}});

    const VkImageCopy color_region{
        .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .extent = {.width = extent.width, .height = extent.height, .depth = 1},
    };
    vkCmdCopyImage(cmd, color.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, color_copy.handle,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &color_region);
    const VkImageCopy depth_region{
        .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .layerCount = 1},
        .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT, .layerCount = 1},
        .extent = {.width = extent.width, .height = extent.height, .depth = 1},
    };
    vkCmdCopyImage(cmd, depth.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depth_copy.handle,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &depth_region);

    graph.begin_pass(cmd, "scene, resumed",
                     std::array{ImageAccess{images.color, ImageUse::ColorTarget},
                                ImageAccess{images.depth, ImageUse::DepthTarget},
                                ImageAccess{images.color_copy, ImageUse::Sampled},
                                ImageAccess{images.depth_copy, ImageUse::Sampled}});
    const VkRenderingAttachmentInfo color_attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = color.view,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingAttachmentInfo depth_attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth.view,
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingInfo rendering{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {.extent = extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_attachment,
        .pDepthAttachment = &depth_attachment,
    };
    vkCmdBeginRendering(cmd, &rendering);
    const VkViewport viewport{.width = static_cast<float>(extent.width),
                              .height = static_cast<float>(extent.height),
                              .maxDepth = 1.0f};
    const VkRect2D scissor{.extent = extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
}

} // namespace kiln
