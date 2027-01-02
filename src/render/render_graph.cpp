#include "kiln/render/render_graph.hpp"

#include "kiln/core/assert.hpp"
#include "kiln/render/gpu_context.hpp"

#include <algorithm>
#include <utility>

namespace kiln {
namespace {

// What a use means to Vulkan. Every read-only use has stages of its own, so ImageState can tell from the stages alone
// which reads already wait for the last write.
struct UseInfo {
    VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 access = VK_ACCESS_2_NONE;
    VkAccessFlags2 write_access = VK_ACCESS_2_NONE; // the writes among `access`
};

constexpr UseInfo use_info(ImageUse use) noexcept
{
    constexpr VkPipelineStageFlags2 kDepthTests =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    switch (use) {
    case ImageUse::ColorTarget:
        return {.stages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                .access = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .write_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
    case ImageUse::DepthTarget:
        return {.stages = kDepthTests,
                .access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                .write_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case ImageUse::DepthTest:
        return {.stages = kDepthTests, .access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT};
    case ImageUse::Sampled:
        return {.stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, .access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    case ImageUse::CopyFrom:
        return {.stages = VK_PIPELINE_STAGE_2_COPY_BIT, .access = VK_ACCESS_2_TRANSFER_READ_BIT};
    case ImageUse::CopyTo:
        return {.stages = VK_PIPELINE_STAGE_2_COPY_BIT,
                .access = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .write_access = VK_ACCESS_2_TRANSFER_WRITE_BIT};
    case ImageUse::Present:
        return {}; // the semaphore the submit signals covers it
    }
    return {};
}

} // namespace

VkImageLayout image_layout(ImageUse use, VkImageAspectFlags aspect) noexcept
{
    switch (use) {
    case ImageUse::ColorTarget:
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case ImageUse::DepthTarget:
        return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    case ImageUse::DepthTest:
        return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    case ImageUse::Sampled:
        return (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0 ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case ImageUse::CopyFrom:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case ImageUse::CopyTo:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case ImageUse::Present:
        return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

std::optional<VkImageMemoryBarrier2> next_barrier(ImageState& state, ImageUse use, Contents contents,
                                                  VkImageAspectFlags aspect) noexcept
{
    const UseInfo info = use_info(use);
    const VkImageLayout layout = image_layout(use, aspect);
    const bool discard = contents == Contents::Discard;
    const bool writes = info.write_access != VK_ACCESS_2_NONE;
    const bool changes = discard || layout != state.layout; // a layout change writes the image, as a pass does

    if (!writes && !changes && (state.read_stages & info.stages) == info.stages) {
        return std::nullopt; // an earlier read at the same stages already waits for the last write
    }
    // A write comes after every read since the last write; those waited for it, so nothing is left to make available.
    // Without reads, and for a further read, it is the last write itself that has to be waited for.
    const bool after_reads = (writes || changes) && state.read_stages != VK_PIPELINE_STAGE_2_NONE;
    const VkImageMemoryBarrier2 barrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = after_reads ? state.read_stages : state.write_stages,
        .srcAccessMask = after_reads ? VK_ACCESS_2_NONE : state.write_access,
        .dstStageMask = info.stages,
        .dstAccessMask = info.access,
        .oldLayout = discard ? VK_IMAGE_LAYOUT_UNDEFINED : state.layout,
        .newLayout = layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = {.aspectMask = aspect, .levelCount = 1, .layerCount = 1},
    };
    if (writes) {
        state = {.layout = layout, .write_stages = info.stages, .write_access = info.write_access};
    } else if (changes) {
        state = {.layout = layout, .write_stages = info.stages, .read_stages = info.stages};
    } else {
        state.read_stages |= info.stages;
    }
    return barrier;
}

ImageState state_after(ImageUse use, VkImageAspectFlags aspect) noexcept
{
    ImageState state;
    (void)next_barrier(state, use, Contents::Discard, aspect);
    return state;
}

std::expected<PassTimer, std::string> PassTimer::create(const GpuContext& gpu)
{
    PassTimer timer;
    const std::uint32_t bits = gpu.timestamp_valid_bits();
    if (bits == 0) {
        return timer;
    }
    timer.tick_mask_ = bits >= 64 ? ~0ull : (1ull << bits) - 1ull;
    timer.seconds_per_tick_ = static_cast<double>(gpu.timestamp_period()) * 1e-9;
    timer.device_ = gpu.device();
    const VkQueryPoolCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = kMaxMarks,
    };
    if (const VkResult r = vkCreateQueryPool(timer.device_, &info, nullptr, &timer.pool_); r != VK_SUCCESS) {
        return std::unexpected(vk_error("vkCreateQueryPool", r));
    }
    return timer;
}

PassTimer::PassTimer(PassTimer&& other) noexcept
    : device_{std::exchange(other.device_, VK_NULL_HANDLE)}, pool_{std::exchange(other.pool_, VK_NULL_HANDLE)},
      seconds_per_tick_{other.seconds_per_tick_}, tick_mask_{other.tick_mask_}, groups_{other.groups_},
      count_{std::exchange(other.count_, 0u)}
{
}

PassTimer& PassTimer::operator=(PassTimer&& other) noexcept
{
    if (this != &other) {
        destroy();
        device_ = std::exchange(other.device_, VK_NULL_HANDLE);
        pool_ = std::exchange(other.pool_, VK_NULL_HANDLE);
        seconds_per_tick_ = other.seconds_per_tick_;
        tick_mask_ = other.tick_mask_;
        groups_ = other.groups_;
        count_ = std::exchange(other.count_, 0u);
    }
    return *this;
}

PassTimer::~PassTimer()
{
    destroy();
}

void PassTimer::destroy() noexcept
{
    if (pool_ != VK_NULL_HANDLE) {
        vkDestroyQueryPool(device_, pool_, nullptr);
        pool_ = VK_NULL_HANDLE;
    }
}

void PassTimer::begin(VkCommandBuffer cmd) noexcept
{
    if (pool_ == VK_NULL_HANDLE) {
        return;
    }
    vkCmdResetQueryPool(cmd, pool_, 0, kMaxMarks);
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool_, 0);
    count_ = 1;
}

void PassTimer::mark(VkCommandBuffer cmd, std::uint32_t group) noexcept
{
    if (pool_ == VK_NULL_HANDLE || count_ == 0) {
        return;
    }
    KILN_ASSERT(count_ < kMaxMarks, "more marks in one frame than a PassTimer holds");
    if (count_ >= kMaxMarks) {
        return;
    }
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool_, count_);
    groups_[count_] = group;
    ++count_;
}

std::optional<double> PassTimer::read(std::span<double> groups) noexcept
{
    const std::uint32_t count = std::exchange(count_, 0u);
    if (count < 2) {
        return std::nullopt;
    }
    std::array<std::uint64_t, kMaxMarks> ticks{};
    if (vkGetQueryPoolResults(device_, pool_, 0, count, sizeof(ticks), ticks.data(), sizeof(std::uint64_t),
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
        return std::nullopt;
    }
    const auto seconds = [&](std::uint32_t from, std::uint32_t to) {
        const std::uint64_t elapsed = ((ticks[to] & tick_mask_) - (ticks[from] & tick_mask_)) & tick_mask_;
        return static_cast<double>(elapsed) * seconds_per_tick_;
    };
    for (std::uint32_t i = 1; i < count; ++i) {
        KILN_ASSERT(groups_[i] < groups.size(), "a mark names a group the caller has no room for");
        if (groups_[i] < groups.size()) {
            groups[groups_[i]] += seconds(i - 1, i);
        }
    }
    return seconds(0, count - 1);
}

ImageId RenderGraph::add_image(std::string_view name) noexcept
{
    KILN_ASSERT(image_count_ < kMaxImages, "the render graph has no room for another image");
    if (image_count_ >= kMaxImages) {
        return kNoImage;
    }
    images_[image_count_].name = name;
    return static_cast<ImageId>(image_count_++);
}

void RenderGraph::bind(ImageId id, const Image& image, const ImageState& state) noexcept
{
    bind(id,
         {.handle = image.handle(),
          .view = image.view(),
          .extent = image.extent(),
          .format = image.format(),
          .aspect = image.aspect(),
          .mip_levels = image.mip_levels(),
          .array_layers = image.array_layers()},
         state);
}

void RenderGraph::bind(ImageId id, const GraphImage& image, const ImageState& state) noexcept
{
    const auto index = static_cast<std::size_t>(id);
    KILN_ASSERT(index < image_count_, "an image id that isn't this graph's");
    if (index < image_count_) {
        images_[index].image = image;
        images_[index].state = state;
    }
}

const GraphImage& RenderGraph::image(ImageId id) const noexcept
{
    const auto index = static_cast<std::size_t>(id);
    KILN_ASSERT(index < image_count_, "an image id that isn't this graph's");
    return images_[std::min(index, kMaxImages - 1)].image;
}

std::span<const VkImageMemoryBarrier2> RenderGraph::plan_pass([[maybe_unused]] std::string_view pass,
                                                              std::span<const ImageAccess> uses) noexcept
{
    KILN_ASSERT(uses.size() <= kMaxPassImages, pass);
    std::size_t count = 0;
    for (std::size_t i = 0; i < std::min(uses.size(), kMaxPassImages); ++i) {
        const ImageAccess& access = uses[i];
        if (access.image == kNoImage) {
            continue;
        }
        const auto index = static_cast<std::size_t>(access.image);
        KILN_ASSERT(index < image_count_, pass);
        // The barriers of one command aren't ordered among themselves, so an image can take only one of them.
        KILN_ASSERT(std::ranges::all_of(uses.first(i), [&](const ImageAccess& other) {
            return other.image != access.image || (other.use == ImageUse::Sampled && access.use == ImageUse::Sampled);
        }), pass);
        if (index >= image_count_) {
            continue;
        }
        Entry& entry = images_[index];
        KILN_ASSERT(access.contents == Contents::Discard || entry.state.layout != VK_IMAGE_LAYOUT_UNDEFINED,
                    entry.name); // keeps or reads contents nobody wrote
        if (auto barrier = next_barrier(entry.state, access.use, access.contents, entry.image.aspect)) {
            barrier->image = entry.image.handle;
            barrier->subresourceRange.levelCount = entry.image.mip_levels;
            barrier->subresourceRange.layerCount = entry.image.array_layers;
            barriers_[count++] = *barrier;
        }
    }
    return std::span{barriers_}.first(count);
}

void RenderGraph::begin_pass(VkCommandBuffer cmd, std::string_view pass, std::span<const ImageAccess> uses) noexcept
{
    const std::span<const VkImageMemoryBarrier2> barriers = plan_pass(pass, uses);
    if (barriers.empty()) {
        return;
    }
    const VkDependencyInfo dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = static_cast<std::uint32_t>(barriers.size()),
        .pImageMemoryBarriers = barriers.data(),
    };
    vkCmdPipelineBarrier2(cmd, &dependency);
}

void RenderGraph::begin_timing(VkCommandBuffer cmd, PassTimer& timer) noexcept
{
    timer_ = &timer;
    timer.begin(cmd);
}

void RenderGraph::mark(VkCommandBuffer cmd, std::uint32_t group) noexcept
{
    if (timer_ != nullptr) {
        timer_->mark(cmd, group);
    }
}

} // namespace kiln
