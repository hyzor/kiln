// The render graph: the exact barriers it works out, and its timer. The barriers need no GPU; that they are enough for
// real passes is what the other topics check, with synchronization validation on.

#include "topics.hpp"

#include "kiln/core/log.hpp"
#include "kiln/render/gpu_context.hpp"
#include "kiln/render/render_graph.hpp"
#include "kiln/render/test_support.hpp"
#include "kiln/render/upload.hpp"
#include "kiln/render/vulkan.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace kiln::render_tests {
namespace {

constexpr VkPipelineStageFlags2 kNoStage = VK_PIPELINE_STAGE_2_NONE;
constexpr VkPipelineStageFlags2 kColorStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
constexpr VkPipelineStageFlags2 kDepthStages =
    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr VkPipelineStageFlags2 kFragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags2 kCopy = VK_PIPELINE_STAGE_2_COPY_BIT;

constexpr VkAccessFlags2 kNoAccess = VK_ACCESS_2_NONE;
constexpr VkAccessFlags2 kColorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
constexpr VkAccessFlags2 kColorBoth = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | kColorWrite;
constexpr VkAccessFlags2 kDepthRead = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
constexpr VkAccessFlags2 kDepthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
constexpr VkAccessFlags2 kSampledRead = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
constexpr VkAccessFlags2 kCopyRead = VK_ACCESS_2_TRANSFER_READ_BIT;
constexpr VkAccessFlags2 kCopyWrite = VK_ACCESS_2_TRANSFER_WRITE_BIT;

constexpr VkImageLayout kUndefined = VK_IMAGE_LAYOUT_UNDEFINED;
constexpr VkImageLayout kColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr VkImageLayout kDepthLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
constexpr VkImageLayout kDepthReadLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
constexpr VkImageLayout kSampledLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkImageLayout kCopyFromLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
constexpr VkImageLayout kCopyToLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

struct Expected {
    constexpr Expected(VkPipelineStageFlags2 from_stages, VkAccessFlags2 from_access, VkPipelineStageFlags2 to_stages,
                       VkAccessFlags2 to_access, VkImageLayout from_layout, VkImageLayout to_layout) noexcept
        : src_stages{from_stages}, src_access{from_access}, dst_stages{to_stages}, dst_access{to_access},
          from{from_layout}, to{to_layout}
    {
    }

    VkPipelineStageFlags2 src_stages;
    VkAccessFlags2 src_access;
    VkPipelineStageFlags2 dst_stages;
    VkAccessFlags2 dst_access;
    VkImageLayout from;
    VkImageLayout to;
};

bool equals(const VkImageMemoryBarrier2& barrier, const Expected& e)
{
    const bool same = barrier.srcStageMask == e.src_stages && barrier.srcAccessMask == e.src_access &&
                      barrier.dstStageMask == e.dst_stages && barrier.dstAccessMask == e.dst_access &&
                      barrier.oldLayout == e.from && barrier.newLayout == e.to;
    if (!same) {
        log::warn("barrier: stages {:#x} -> {:#x}, access {:#x} -> {:#x}, layout {} -> {}", barrier.srcStageMask,
                  barrier.dstStageMask, barrier.srcAccessMask, barrier.dstAccessMask,
                  static_cast<int>(barrier.oldLayout), static_cast<int>(barrier.newLayout));
    }
    return same;
}

// One image through a sequence of uses, each with the barrier it must take (none: no barrier).
struct Step {
    Step(ImageUse how, Contents old, const std::optional<Expected>& expected) noexcept
        : use{how}, contents{old}, barrier{expected}
    {
    }

    ImageUse use;
    Contents contents;
    std::optional<Expected> barrier;
};

void check_steps(Checker& c, std::string_view what, VkImageAspectFlags aspect, ImageState state,
                 std::span<const Step> steps)
{
    bool ok = true;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const auto barrier = next_barrier(state, steps[i].use, steps[i].contents, aspect);
        const std::optional<Expected>& expected = steps[i].barrier;
        const bool right = barrier && expected ? equals(*barrier, *expected) : !barrier && !expected;
        if (!right) {
            log::warn("{}: step {} is wrong", what, i);
        }
        ok = ok && right;
    }
    c.check(ok, what);
}

void test_barriers(Checker& c)
{
    log::info("Self test: render graph barriers");
    constexpr Contents kKeep = Contents::Keep;
    constexpr Contents kDiscard = Contents::Discard;
    check_steps(c, "a target is cleared, drawn over, sampled twice, and cleared again by the next frame",
                VK_IMAGE_ASPECT_COLOR_BIT, {},
                std::array{
                    Step{ImageUse::ColorTarget, kDiscard,
                         Expected{kNoStage, kNoAccess, kColorStage, kColorBoth, kUndefined, kColorLayout}},
                    Step{ImageUse::ColorTarget, kKeep,
                         Expected{kColorStage, kColorWrite, kColorStage, kColorBoth, kColorLayout, kColorLayout}},
                    Step{ImageUse::Sampled, kKeep,
                         Expected{kColorStage, kColorWrite, kFragment, kSampledRead, kColorLayout, kSampledLayout}},
                    Step{ImageUse::Sampled, kKeep, std::nullopt},
                    Step{ImageUse::ColorTarget, kDiscard,
                         Expected{kFragment, kNoAccess, kColorStage, kColorBoth, kUndefined, kColorLayout}},
                });
    // The last step waits for both kinds of read: only the later one would let the clear overtake the sampling.
    check_steps(c, "depth is drawn, sampled, tested in the same layout, and cleared after both",
                VK_IMAGE_ASPECT_DEPTH_BIT, {},
                std::array{
                    Step{ImageUse::DepthTarget, kDiscard,
                         Expected{kNoStage, kNoAccess, kDepthStages, kDepthRead | kDepthWrite, kUndefined,
                                  kDepthLayout}},
                    Step{ImageUse::Sampled, kKeep,
                         Expected{kDepthStages, kDepthWrite, kFragment, kSampledRead, kDepthLayout, kDepthReadLayout}},
                    Step{ImageUse::DepthTest, kKeep,
                         Expected{kFragment, kNoAccess, kDepthStages, kDepthRead, kDepthReadLayout, kDepthReadLayout}},
                    Step{ImageUse::Sampled, kKeep, std::nullopt},
                    Step{ImageUse::DepthTest, kKeep, std::nullopt},
                    Step{ImageUse::DepthTarget, kDiscard,
                         Expected{kFragment | kDepthStages, kNoAccess, kDepthStages, kDepthRead | kDepthWrite,
                                  kUndefined, kDepthLayout}},
                });
    check_steps(c, "an image is copied to, drawn over, copied from, and sampled",
                VK_IMAGE_ASPECT_COLOR_BIT, {},
                std::array{
                    Step{ImageUse::CopyTo, kDiscard,
                         Expected{kNoStage, kNoAccess, kCopy, kCopyWrite, kUndefined, kCopyToLayout}},
                    Step{ImageUse::ColorTarget, kKeep,
                         Expected{kCopy, kCopyWrite, kColorStage, kColorBoth, kCopyToLayout, kColorLayout}},
                    Step{ImageUse::CopyFrom, kKeep,
                         Expected{kColorStage, kColorWrite, kCopy, kCopyRead, kColorLayout, kCopyFromLayout}},
                    Step{ImageUse::Sampled, kKeep,
                         Expected{kCopy, kNoAccess, kFragment, kSampledRead, kCopyFromLayout, kSampledLayout}},
                });
    // Acquired: the submit waits for the semaphore at the color attachment stage, so the first barrier chains on that.
    check_steps(c, "a swapchain image is drawn, drawn over, and presented", VK_IMAGE_ASPECT_COLOR_BIT,
                {.write_stages = kColorStage},
                std::array{
                    Step{ImageUse::ColorTarget, kDiscard,
                         Expected{kColorStage, kNoAccess, kColorStage, kColorBoth, kUndefined, kColorLayout}},
                    Step{ImageUse::ColorTarget, kKeep,
                         Expected{kColorStage, kColorWrite, kColorStage, kColorBoth, kColorLayout, kColorLayout}},
                    Step{ImageUse::Present, kKeep,
                         Expected{kColorStage, kColorWrite, kNoStage, kNoAccess, kColorLayout,
                                  VK_IMAGE_LAYOUT_PRESENT_SRC_KHR}},
                });
}

// Whole passes: which images get a barrier when a pass is skipped, and the two history images trading places.
void test_passes(Checker& c)
{
    log::info("Self test: render graph passes");
    RenderGraph graph;
    const ImageId scene = graph.add_image("scene");
    const std::array history{graph.add_image("history 0"), graph.add_image("history 1")};
    // Made-up handles: nothing here is recorded, so Vulkan never sees them.
    const auto scene_handle = std::bit_cast<VkImage>(std::uintptr_t{0x10});
    const auto depth_handle = std::bit_cast<VkImage>(std::uintptr_t{0x20});
    const ImageId depth = graph.add_image("depth");
    graph.bind(scene, GraphImage{.handle = scene_handle, .array_layers = 2}, {});
    graph.bind(depth, GraphImage{.handle = depth_handle, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT, .mip_levels = 3}, {});
    graph.bind(history[0], GraphImage{}, {});
    graph.bind(history[1], GraphImage{}, {});
    const auto draw_scene = [&] {
        return graph.plan_pass("scene", std::array{ImageAccess{scene, ImageUse::ColorTarget, Contents::Discard}});
    };
    const auto resolve = [&](ImageId output, ImageId previous) {
        return graph.plan_pass("resolve", std::array{ImageAccess{scene, ImageUse::Sampled},
                                                     ImageAccess{output, ImageUse::ColorTarget, Contents::Discard},
                                                     ImageAccess{previous, ImageUse::Sampled}});
    };
    const auto show = [&](ImageId image) {
        return graph.plan_pass("show", std::array{ImageAccess{image, ImageUse::Sampled}});
    };
    const auto both =
        graph.plan_pass("targets", std::array{ImageAccess{scene, ImageUse::ColorTarget, Contents::Discard},
                                              ImageAccess{depth, ImageUse::DepthTarget, Contents::Discard}});
    c.check(both.size() == 2 && both[0].image == scene_handle && both[1].image == depth_handle &&
                both[0].subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
                both[1].subresourceRange.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT &&
                both[1].subresourceRange.levelCount == 3,
            "each barrier is for its own image, with that image's aspect and mip levels");
    const auto first = draw_scene();
    c.check(first.size() == 1 && first[0].subresourceRange.layerCount == 2,
            "a barrier covers every layer of its image");
    c.check(resolve(history[0], kNoImage).size() == 2, "a pass without its optional image takes no barrier for it");
    c.check(show(history[0]).size() == 1, "the resolved image is made readable");
    (void)draw_scene();
    c.check(graph.plan_pass("twice", std::array{ImageAccess{scene, ImageUse::Sampled},
                                                ImageAccess{scene, ImageUse::Sampled}}).size() == 1,
            "an image sampled under two names takes one barrier");

    (void)draw_scene(); // the second frame: history 0 was sampled last, and is sampled again
    const auto second = resolve(history[1], history[0]);
    c.check(second.size() == 2 && equals(second[0], {kColorStage, kColorWrite, kFragment, kSampledRead, kColorLayout,
                                                     kSampledLayout}),
            "the history read by the last frame is read again without a barrier");
    (void)show(history[1]);
    (void)draw_scene(); // the third: history 0 is written again, after the second frame's read of it
    const auto third = resolve(history[0], history[1]);
    c.check(third.size() == 2 &&
                equals(third[1], {kFragment, kNoAccess, kColorStage, kColorBoth, kUndefined, kColorLayout}),
            "a history image is written only after the previous frame's read of it");

    // A frame without the resolve: the scene is shown directly, and the next one's clear waits for that.
    (void)show(history[0]);
    (void)draw_scene();
    c.check(show(scene).size() == 1, "with the resolve skipped, the next pass waits for the scene itself");
    const auto after = draw_scene();
    c.check(after.size() == 1 &&
                equals(after[0], {kFragment, kNoAccess, kColorStage, kColorBoth, kUndefined, kColorLayout}),
            "the next frame's scene waits for whichever pass read it last");
    graph.bind(scene, GraphImage{}, {});
    const auto rebound = draw_scene();
    c.check(rebound.size() == 1 && rebound[0].srcStageMask == kNoStage && rebound[0].subresourceRange.layerCount == 1,
            "a newly bound image waits for nothing");
}

void test_timer(const GpuContext& gpu, Checker& c)
{
    log::info("Self test: render graph timer");
    auto timer = PassTimer::create(gpu);
    auto commands = OneShotCommands::begin(gpu);
    if (!c.expect(timer, "pass timer created") || !c.expect(commands, "one-shot command buffer begun")) {
        return;
    }
    std::array<double, 3> groups{};
    c.check(!timer->read(groups), "a timer that timed nothing has no result");
    RenderGraph graph;
    graph.begin_timing(commands->cmd(), *timer);
    graph.mark(commands->cmd(), 2);
    graph.mark(commands->cmd(), 0);
    graph.mark(commands->cmd(), 2);
    if (!c.expect(commands->submit_and_wait(), "timed commands submitted")) {
        return;
    }
    const std::optional<double> total = timer->read(groups);
    if (gpu.timestamp_valid_bits() == 0) {
        c.check(!total, "without timestamps there is no result");
        return;
    }
    const double sum = groups[0] + groups[1] + groups[2];
    c.check(total && *total >= 0.0 && *total < 1.0 && groups[1] == 0.0 && sum > *total - 1e-9 && sum < *total + 1e-9,
            "every mark counts for its group, the groups add up to the total, and a group without marks is 0");
    c.check(!timer->read(groups), "a frame's times are returned once");
}

} // namespace

void graph_tests(const GpuContext& gpu, Checker& c)
{
    test_barriers(c);
    test_passes(c);
    test_timer(gpu, c);
}

} // namespace kiln::render_tests
