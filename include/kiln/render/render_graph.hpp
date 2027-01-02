#pragma once

// The render graph: it knows the state of every image a frame works with, so a pass only says what it does with each
// (ImageUse), and the graph records the barriers that takes. It also times the passes.
//
//   const ImageId hdr = graph.add_image("HDR color");         // once
//   graph.bind(hdr, image);                                   // when the image is created, and again after a resize
//   ...
//   const std::array uses{ImageAccess{hdr, ImageUse::Sampled},
//                         ImageAccess{output, ImageUse::ColorTarget, Contents::Discard}};
//   graph.begin_pass(cmd, "tonemap", uses);                   // the barriers, in one command, outside rendering
//   ...                                                       // the pass itself, with the layouts of image_layout()
//   graph.mark(cmd, kTonemapTime);                            // what was recorded since the last mark counts as this
//
// Barriers are worked out while recording, because which passes run differs from frame to frame. An image's state
// outlives the frame: frames in flight share their images and one queue, so the next frame waits for this one's use of
// them in the same way. Nothing here allocates.
// Whole images only (every mip level and layer in one state), and no buffers.

#include "kiln/render/gpu_memory.hpp"
#include "kiln/render/vulkan.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace kiln {

class GpuContext;

// What a pass does with an image. All shader reads are in fragment shaders.
enum class ImageUse : std::uint8_t {
    ColorTarget, // rendered into, blended with what is there unless it is discarded
    DepthTarget, // depth-tested and written
    DepthTest,   // depth-tested only (store op NONE)
    Sampled,
    CopyFrom,
    CopyTo,
    Present, // handed to the presentation engine, after the last pass
};

// Whether a pass needs what the image holds. Discard when it clears or covers all of it.
enum class Contents : std::uint8_t { Keep, Discard };

// The layout an image is in during a pass that uses it so, for attachments and descriptors.
[[nodiscard]] VkImageLayout image_layout(ImageUse use, VkImageAspectFlags aspect) noexcept;

// What the GPU last did with an image, as far as the next barrier needs to know.
struct ImageState {
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // The last write; after a read that changed the layout, that read's stages (the change is a write before them).
    VkPipelineStageFlags2 write_stages = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 write_access = VK_ACCESS_2_NONE;
    VkPipelineStageFlags2 read_stages = VK_PIPELINE_STAGE_2_NONE; // the reads since, all of which waited for it
};

// Moves `state` on to `use` and returns the barrier that takes, if any, without its image (the caller fills in
// `image`, and the mip levels and layers).
[[nodiscard]] std::optional<VkImageMemoryBarrier2> next_barrier(ImageState& state, ImageUse use, Contents contents,
                                                                VkImageAspectFlags aspect) noexcept;
// The state of an image last used as `use` by commands outside the graph (its creation), to bind it with.
[[nodiscard]] ImageState state_after(ImageUse use, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) noexcept;

enum class ImageId : std::uint8_t {};
inline constexpr ImageId kNoImage{0xFF}; // for the optional inputs of a pass

struct ImageAccess {
    // A constructor, so that a pass's list of these stays short.
    constexpr ImageAccess(ImageId used, ImageUse how, Contents old = Contents::Keep) noexcept
        : image{used}, use{how}, contents{old}
    {
    }

    ImageId image;
    ImageUse use;
    Contents contents;
};

// An image of the graph: what passes need to attach, bind or copy it.
struct GraphImage {
    VkImage handle = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    std::uint32_t mip_levels = 1;
    std::uint32_t array_layers = 1;
};

// The GPU timestamps of one frame in flight: begin(), then mark() after each piece of work, naming the group it counts
// for. Move-only; the GPU must be done with it when it is destroyed or read.
class PassTimer {
public:
    static constexpr std::uint32_t kMaxMarks = 16; // of one frame, begin() included

    // Without timestamp support on the graphics queue, a timer that records nothing and never has a result.
    [[nodiscard]] static std::expected<PassTimer, std::string> create(const GpuContext& gpu);

    PassTimer() = default;
    PassTimer(PassTimer&& other) noexcept;
    PassTimer& operator=(PassTimer&& other) noexcept;
    PassTimer(const PassTimer&) = delete;
    PassTimer& operator=(const PassTimer&) = delete;
    ~PassTimer();

    void begin(VkCommandBuffer cmd) noexcept;
    void mark(VkCommandBuffer cmd, std::uint32_t group) noexcept;
    // Once the GPU has finished the frame: adds each piece's seconds to its group and returns the total, from begin()
    // to the last mark. Each frame is returned once; empty if there is none.
    [[nodiscard]] std::optional<double> read(std::span<double> groups) noexcept;

private:
    void destroy() noexcept;

    VkDevice device_ = VK_NULL_HANDLE;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    double seconds_per_tick_ = 0.0;
    std::uint64_t tick_mask_ = 0;
    std::array<std::uint32_t, kMaxMarks> groups_{};
    std::uint32_t count_ = 0;
};

class RenderGraph {
public:
    static constexpr std::size_t kMaxImages = 32;
    static constexpr std::size_t kMaxPassImages = 8;

    // `name` must outlive the graph (a literal): it is for messages about wrong use.
    [[nodiscard]] ImageId add_image(std::string_view name) noexcept;
    // The image behind `id` from now on, with undefined contents unless something else has already used it (`state`).
    // `image` must outlive its use in passes.
    void bind(ImageId id, const Image& image, const ImageState& state = {}) noexcept;
    // The same for an image that isn't a kiln::Image (the swapchain's).
    void bind(ImageId id, const GraphImage& image, const ImageState& state) noexcept;
    [[nodiscard]] const GraphImage& image(ImageId id) const noexcept;

    // Records the barriers a pass with these uses needs, in one command. Call outside rendering, right before the pass.
    // An image has one use in a pass, though it may be Sampled under two names; uses of kNoImage are skipped. Keeping
    // contents nobody wrote is a programmer error.
    void begin_pass(VkCommandBuffer cmd, std::string_view pass, std::span<const ImageAccess> uses) noexcept;
    // begin_pass() without recording: the barriers, valid until the next call. For the self tests.
    [[nodiscard]] std::span<const VkImageMemoryBarrier2> plan_pass(std::string_view pass,
                                                                   std::span<const ImageAccess> uses) noexcept;

    // Starts timing a frame with `timer`, which must stay valid until the frame's last mark().
    void begin_timing(VkCommandBuffer cmd, PassTimer& timer) noexcept;
    // The work recorded since the previous mark (or begin_timing()) counts for `group`.
    void mark(VkCommandBuffer cmd, std::uint32_t group) noexcept;

private:
    struct Entry {
        std::string_view name;
        GraphImage image;
        ImageState state;
    };

    std::array<Entry, kMaxImages> images_{};
    std::size_t image_count_ = 0;
    std::array<VkImageMemoryBarrier2, kMaxPassImages> barriers_{};
    PassTimer* timer_ = nullptr;
};

} // namespace kiln
