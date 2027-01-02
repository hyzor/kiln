#include "kiln/render/temporal_resolve.hpp"

#include "kiln/core/assert.hpp"

#include <array>
#include <span>
#include <utility>

namespace kiln {
namespace {

struct ResolvePush {
    VkDeviceAddress frame_data = 0;
    float history_weight = 0.0f;
    std::uint32_t flags = 0; // kMotionNow | kMotionBefore
};

// taa_resolve.frag's flags: which motion bindings hold a frame's motion vectors.
constexpr std::uint32_t kMotionNow = 1;
constexpr std::uint32_t kMotionBefore = 2;
constexpr std::uint32_t kResolveBindings = 5;
static_assert(sizeof(ResolvePush) == 16, "ResolvePush must match taa_resolve.frag's push constants");

} // namespace

std::expected<TemporalResolve, std::string> TemporalResolve::create(const GpuContext& gpu, PipelineCache& cache,
                                                                    VkFormat format)
{
    auto vertex = ShaderModule::load(gpu, "fullscreen.vert");
    if (!vertex) {
        return std::unexpected(std::move(vertex.error()));
    }
    auto fragment = ShaderModule::load(gpu, "taa_resolve.frag");
    if (!fragment) {
        return std::unexpected(std::move(fragment.error()));
    }
    std::array<VkDescriptorSetLayoutBinding, kResolveBindings> bindings{};
    for (std::uint32_t i = 0; i < bindings.size(); ++i) {
        bindings[i] = {.binding = i,
                       .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                       .descriptorCount = 1,
                       .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    }
    auto inputs = DescriptorSetLayout::create_push(gpu, bindings, "temporal resolve inputs");
    if (!inputs) {
        return std::unexpected(std::move(inputs.error()));
    }
    const VkDescriptorSetLayout set_layout = inputs->handle();
    auto pipeline = GraphicsPipeline::create(gpu, cache,
                                             {.vertex = vertex->handle(),
                                              .fragment = fragment->handle(),
                                              .cull_mode = VK_CULL_MODE_NONE,
                                              .color_formats = std::span{&format, 1},
                                              .push_constant_size = sizeof(ResolvePush),
                                              .set_layouts = std::span{&set_layout, 1},
                                              .debug_name = "temporal resolve"});
    if (!pipeline) {
        return std::unexpected(std::move(pipeline.error()));
    }
    auto samplers = SceneSamplers::create(gpu);
    if (!samplers) {
        return std::unexpected(std::move(samplers.error()));
    }
    return TemporalResolve{.inputs = std::move(*inputs),
                           .pipeline = std::move(*pipeline),
                           .samplers = std::move(*samplers)};
}

void record_temporal_resolve(VkCommandBuffer cmd, RenderGraph& graph, const TemporalResolve& resolve,
                             const TemporalResolveImages& images, VkDeviceAddress frame_data,
                             float history_weight) noexcept
{
    KILN_ASSERT(images.color != kNoImage && images.depth != kNoImage && images.output != kNoImage,
                "the resolve needs the scene, its depth and an output");
    graph.begin_pass(cmd, "temporal resolve",
                     std::array{
                         ImageAccess{images.color, ImageUse::Sampled},
                         ImageAccess{images.depth, ImageUse::Sampled},
                         ImageAccess{images.history, ImageUse::Sampled},
                         ImageAccess{images.motion, ImageUse::Sampled},
                         ImageAccess{images.previous_motion, ImageUse::Sampled},
                         ImageAccess{images.output, ImageUse::ColorTarget, Contents::Discard},
                     });
    const GraphImage& color = graph.image(images.color);
    const GraphImage& output = graph.image(images.output);
    const VkExtent2D extent = output.extent;
    // A missing image's binding gets `color` instead: valid and readable, and never read, as its flag or weight is 0.
    const auto input = [&](ImageId id) {
        const GraphImage& image = id == kNoImage ? color : graph.image(id);
        KILN_ASSERT(image.extent.width == extent.width && image.extent.height == extent.height,
                    "the resolve's images must have the same extent");
        return VkDescriptorImageInfo{.sampler = resolve.samplers.depth.handle(), // unfiltered, clamped
                                     .imageView = image.view,
                                     .imageLayout = image_layout(ImageUse::Sampled, image.aspect)};
    };

    const VkRenderingAttachmentInfo attachment{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                               .imageView = output.view,
                                               .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                               .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                               .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                    .renderArea = {.extent = extent},
                                    .layerCount = 1,
                                    .colorAttachmentCount = 1,
                                    .pColorAttachments = &attachment};
    vkCmdBeginRendering(cmd, &rendering);
    const VkViewport viewport{.width = static_cast<float>(extent.width),
                              .height = static_cast<float>(extent.height),
                              .maxDepth = 1.0f};
    const VkRect2D scissor{.extent = extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, resolve.pipeline.handle());

    std::array inputs{input(images.color), input(images.depth), input(images.history), input(images.motion),
                      input(images.previous_motion)};
    static_assert(inputs.size() == kResolveBindings);
    inputs[2].sampler = resolve.samplers.color.handle(); // the history is filtered
    std::array<VkWriteDescriptorSet, kResolveBindings> writes{};
    for (std::uint32_t i = 0; i < writes.size(); ++i) {
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                     .dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                     .pImageInfo = &inputs[i]};
    }
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, resolve.pipeline.layout(), 0,
                              static_cast<std::uint32_t>(writes.size()), writes.data());
    const ResolvePush push{.frame_data = frame_data,
                           .history_weight = images.history != kNoImage ? history_weight : 0.0f,
                           .flags = (images.motion != kNoImage ? kMotionNow : 0u) |
                                    (images.previous_motion != kNoImage ? kMotionBefore : 0u)};
    vkCmdPushConstants(cmd, resolve.pipeline.layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(push), &push);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

} // namespace kiln
