#include "kiln/render/renderer.hpp"

#include "kiln/core/assert.hpp"
#include "kiln/core/log.hpp"
#include "kiln/core/profile.hpp"
#include "kiln/render/gpu_context.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <limits>
#include <span>
#include <utility>

namespace kiln {
namespace {

// The groups passes are timed in: indices into Renderer::kGpuPassNames.
constexpr std::uint32_t kShadow = 0;
constexpr std::uint32_t kProbe = 1;
constexpr std::uint32_t kOcclusion = 2;
constexpr std::uint32_t kScene = 3;
constexpr std::uint32_t kTransparent = 4;
constexpr std::uint32_t kParticles = 5;
constexpr std::uint32_t kTonemap = 6;
constexpr std::uint32_t kOverlay = 7;
static_assert(Renderer::kGpuPassNames.size() == kOverlay + 1);
static_assert(Renderer::kGpuPassNames[kParticles] == "particles" && Renderer::kGpuPassNames[kOverlay] == "overlay");

// The viewport and scissor for drawing over a whole target.
void set_full_viewport(VkCommandBuffer cmd, VkExtent2D extent) noexcept
{
    const VkViewport viewport{.width = static_cast<float>(extent.width),
                              .height = static_cast<float>(extent.height),
                              .maxDepth = 1.0f};
    const VkRect2D scissor{.extent = extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
}

// Without the features whose needs are off.
RendererFeatures usable(RendererFeatures features) noexcept
{
    features.shadows = features.shadows && features.meshes;
    features.reflections = features.reflections && features.meshes && features.sky;
    features.occlusion = features.occlusion && features.meshes;
    return features;
}

} // namespace

std::expected<std::unique_ptr<Renderer>, std::string> Renderer::create(GpuContext& gpu, Window& window,
                                                                       const RendererDesc& desc)
{
    auto swapchain = Swapchain::create(gpu, window.pixel_size(), desc.present_mode);
    if (!swapchain) {
        return std::unexpected(std::move(swapchain.error()));
    }

    auto cache = PipelineCache::create(gpu, desc.pipeline_cache_path);
    if (!cache) {
        return std::unexpected(std::move(cache.error()));
    }

    std::unique_ptr<Renderer> renderer{new Renderer(gpu, window, std::move(*swapchain))};
    renderer->pipeline_cache_ = std::move(*cache);
    renderer->features_ = usable(desc.features);
    renderer->taa_samples_ = std::clamp(desc.taa_samples, 1u, kMaxTemporalSamples);
    if (auto slots = renderer->create_frame_slots(); !slots) {
        return std::unexpected(std::move(slots.error()));
    }
    if (auto tonemap = renderer->create_tonemap_pipeline(); !tonemap) {
        return std::unexpected(std::move(tonemap.error()));
    }
    if (auto features = renderer->create_features(desc); !features) {
        return std::unexpected(std::move(features.error()));
    }
    if (auto targets = renderer->create_targets(); !targets) {
        return std::unexpected(std::move(targets.error()));
    }
    if (auto semaphores = renderer->create_present_semaphores(); !semaphores) {
        return std::unexpected(std::move(semaphores.error()));
    }
    return renderer;
}

std::expected<void, std::string> Renderer::create_features(const RendererDesc& desc)
{
    // Moves a created part into its member, or passes its error on.
    const auto keep = [](auto& member, auto created) -> std::expected<void, std::string> {
        if (!created) {
            return std::unexpected(std::move(created.error()));
        }
        member = std::move(*created);
        return {};
    };
    std::expected<void, std::string> done;
    const auto add = [&](bool wanted, auto&& create) {
        if (done && wanted) {
            done = create();
        }
    };
    const bool temporal = taa_samples_ > 1;
    log::info("Temporal anti-aliasing: {}", temporal ? std::format("{} samples", taa_samples_) : "off");
    add(features_.sky, [&] {
        return keep(sky_, create_sky_pipeline(gpu_, pipeline_cache_, kHdrFormat, kDepthFormat, "sky"));
    });
    add(features_.meshes, [&] {
        return keep(lit_, create_lit_pipelines(gpu_, pipeline_cache_, kHdrFormat, kDepthFormat, "lit"));
    });
    add(features_.particles, [&] {
        return keep(particles_, create_particle_pipeline(gpu_, pipeline_cache_, kHdrFormat, kDepthFormat, "particles"));
    });
    add(temporal, [&] { return keep(temporal_, TemporalResolve::create(gpu_, pipeline_cache_, kHdrFormat)); });
    add(temporal && features_.meshes,
        [&] { return keep(motion_, MotionVectorPipelines::create(gpu_, pipeline_cache_, kDepthFormat)); });
    add(features_.scene_copy || features_.occlusion,
        [&] { return keep(scene_samplers_, SceneSamplers::create(gpu_)); });
    add(features_.occlusion,
        [&] { return keep(occlusion_, AmbientOcclusion::create(gpu_, pipeline_cache_, kDepthFormat)); });
    add(features_.meshes, [&] { return keep(meshes_, MeshPool::create(gpu_, desc.mesh_pool)); });
    add(features_.meshes,
        [&] { return keep(environment_, Environment::create(gpu_, pipeline_cache_, desc.environment)); });
    add(features_.meshes, [&] {
        auto created = keep(shadow_map_, features_.shadows ? ShadowMap::create(gpu_, pipeline_cache_, desc.shadow_map)
                                                           : ShadowMap::create_empty(gpu_));
        if (created) {
            shadow_ids_ = shadow_map_.add_to(graph_);
        }
        return created;
    });
    add(features_.reflections,
        [&] { return keep(reflection_probe_, ReflectionProbe::create(gpu_, desc.reflection_probe)); });
    return done;
}

std::expected<std::uint32_t, std::string> Renderer::add_material(const MaterialDesc& desc)
{
    if (!features_.meshes) {
        return std::unexpected(std::format("material '{}': the renderer was created without meshes", desc.debug_name));
    }
    MaterialDesc material = desc;
    if (!features_.shadows) {
        material.sun_transmittance_shader = {}; // drawn into the shadow maps only
    }
    return add_lit_material(gpu_, pipeline_cache_, lit_, material);
}

Renderer::Renderer(GpuContext& gpu, Window& window, Swapchain swapchain) noexcept
    : gpu_{gpu}, window_{window}, swapchain_{std::move(swapchain)}
{
}

Renderer::~Renderer()
{
    const VkDevice device = gpu_.device();
    drop_held_images();
    vkDeviceWaitIdle(device);
    // The cache save is best-effort persistence: contain its failures (including allocation failure in
    // PipelineCache::save) so cleanup below still runs and nothing throws out of this destructor.
    try {
        if (auto saved = pipeline_cache_.save(); !saved) {
            log::warn("Pipeline cache not saved: {}", saved.error());
        }
    } catch (...) {
        log::warn("Pipeline cache not saved: out of memory");
    }
    destroy_present_semaphores();
    for (FrameSlot& slot : slots_) {
        vkDestroySemaphore(device, slot.image_acquired, nullptr);
        vkDestroyFence(device, slot.in_flight, nullptr);
        vkDestroyCommandPool(device, slot.pool, nullptr);
    }
}

std::expected<void, std::string> Renderer::create_frame_slots()
{
    const VkDevice device = gpu_.device();
    for (FrameSlot& slot : slots_) {
        const VkCommandPoolCreateInfo pool_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = gpu_.graphics_family(),
        };
        if (const VkResult r = vkCreateCommandPool(device, &pool_info, nullptr, &slot.pool); r != VK_SUCCESS) {
            return std::unexpected(vk_error("vkCreateCommandPool", r));
        }

        const VkCommandBufferAllocateInfo alloc_info{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = slot.pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (const VkResult r = vkAllocateCommandBuffers(device, &alloc_info, &slot.cmd); r != VK_SUCCESS) {
            return std::unexpected(vk_error("vkAllocateCommandBuffers", r));
        }

        const VkFenceCreateInfo fence_info{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                           .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        if (const VkResult r = vkCreateFence(device, &fence_info, nullptr, &slot.in_flight); r != VK_SUCCESS) {
            return std::unexpected(vk_error("vkCreateFence", r));
        }

        const VkSemaphoreCreateInfo semaphore_info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (const VkResult r = vkCreateSemaphore(device, &semaphore_info, nullptr, &slot.image_acquired);
            r != VK_SUCCESS) {
            return std::unexpected(vk_error("vkCreateSemaphore", r));
        }

        auto frame_data = Buffer::create(gpu_, {.size = sizeof(FrameData),
                                                .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                .memory = MemoryUsage::Dynamic,
                                                .debug_name = "frame data"});
        if (!frame_data) {
            return std::unexpected(std::move(frame_data.error()));
        }
        slot.frame_data = std::move(*frame_data);
        if (features_.particles) {
            auto particles = Buffer::create(gpu_, {.size = VkDeviceSize{kMaxParticleSprites} * sizeof(ParticleSprite),
                                                   .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                   .memory = MemoryUsage::Dynamic,
                                                   .debug_name = "particles"});
            if (!particles) {
                return std::unexpected(std::move(particles.error()));
            }
            slot.particles = std::move(*particles);
        }

        auto timer = PassTimer::create(gpu_);
        if (!timer) {
            return std::unexpected(std::move(timer.error()));
        }
        slot.timer = std::move(*timer);
    }
    return {};
}

std::expected<void, std::string> Renderer::create_tonemap_pipeline()
{
    KILN_PROFILE_ZONE();
    auto vertex = ShaderModule::load(gpu_, "fullscreen.vert");
    if (!vertex) {
        return std::unexpected(std::move(vertex.error()));
    }
    auto fragment = ShaderModule::load(gpu_, "tonemap.frag");
    if (!fragment) {
        return std::unexpected(std::move(fragment.error()));
    }
    if (tonemap_inputs_.handle() == VK_NULL_HANDLE) {
        const VkDescriptorSetLayoutBinding hdr_binding{
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        };
        auto inputs = DescriptorSetLayout::create_push(gpu_, std::span{&hdr_binding, 1}, "tonemap inputs");
        if (!inputs) {
            return std::unexpected(std::move(inputs.error()));
        }
        tonemap_inputs_ = std::move(*inputs);
    }
    const VkFormat format = swapchain_.format();
    const VkDescriptorSetLayout set_layout = tonemap_inputs_.handle();
    auto tonemap = GraphicsPipeline::create(gpu_, pipeline_cache_,
                                            {.vertex = vertex->handle(),
                                             .fragment = fragment->handle(),
                                             .cull_mode = VK_CULL_MODE_NONE,
                                             .color_formats = std::span{&format, 1},
                                             .push_constant_size = sizeof(float), // exposure
                                             .set_layouts = std::span{&set_layout, 1},
                                             .debug_name = "tonemap"});
    if (!tonemap) {
        return std::unexpected(std::move(tonemap.error()));
    }
    tonemap_ = std::move(*tonemap);
    tonemap_format_ = format;
    return {};
}

std::expected<void, std::string> Renderer::create_targets()
{
    // Called at startup and from recreate_swapchain(), which has already released the old ones.
    const VkExtent2D extent = swapchain_.extent();
    auto hdr = Image::create(gpu_, {.format = kHdrFormat,
                                    .extent = extent,
                                    .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                             kSceneColorTargetUsage |
                                             VK_IMAGE_USAGE_TRANSFER_DST_BIT, // record_particle_pass()
                                    .debug_name = "HDR color"});
    if (!hdr) {
        return std::unexpected(std::move(hdr.error()));
    }
    auto depth = Image::create(gpu_, {.format = kDepthFormat,
                                      .extent = extent,
                                      .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | kSceneDepthTargetUsage |
                                               kTemporalDepthUsage | kAmbientOcclusionDepthUsage,
                                      .aspect = VK_IMAGE_ASPECT_DEPTH_BIT,
                                      .debug_name = "depth"});
    if (!depth) {
        return std::unexpected(std::move(depth.error()));
    }
    Image scene_color;
    Image scene_depth;
    if (features_.scene_copy) {
        auto color_copy = Image::create(gpu_, {.format = kHdrFormat,
                                               .extent = extent,
                                               .usage = kSceneColorCopyUsage,
                                               .debug_name = "scene color copy"});
        if (!color_copy) {
            return std::unexpected(std::move(color_copy.error()));
        }
        scene_color = std::move(*color_copy);
        auto depth_copy = Image::create(gpu_, {.format = kDepthFormat,
                                               .extent = extent,
                                               .usage = kSceneDepthCopyUsage,
                                               .aspect = VK_IMAGE_ASPECT_DEPTH_BIT,
                                               .debug_name = "scene depth copy"});
        if (!depth_copy) {
            return std::unexpected(std::move(depth_copy.error()));
        }
        scene_depth = std::move(*depth_copy);
    }
    AmbientOcclusionImages occlusion_images;
    if (features_.occlusion) {
        auto images = AmbientOcclusionImages::create(gpu_, extent);
        if (!images) {
            return std::unexpected(std::move(images.error()));
        }
        occlusion_images = std::move(*images);
    }
    std::array<Image, 2> history;
    std::array<Image, 2> motion;
    if (taa_samples_ > 1) {
        for (std::size_t i = 0; i < history.size(); ++i) {
            auto image = Image::create(gpu_, {.format = kHdrFormat,
                                              .extent = extent,
                                              .usage = kTemporalHistoryUsage,
                                              .debug_name = i == 0 ? "TAA history 0" : "TAA history 1"});
            if (!image) {
                return std::unexpected(std::move(image.error()));
            }
            history[i] = std::move(*image);
            if (!features_.meshes) {
                continue; // nothing with a motion of its own is drawn
            }
            auto motion_image = Image::create(gpu_, {.format = kMotionVectorFormat,
                                                     .extent = extent,
                                                     .usage = kMotionVectorUsage,
                                                     .debug_name = i == 0 ? "TAA motion 0" : "TAA motion 1"});
            if (!motion_image) {
                return std::unexpected(std::move(motion_image.error()));
            }
            motion[i] = std::move(*motion_image);
        }
    }
    hdr_ = std::move(*hdr);
    depth_ = std::move(*depth);
    scene_color_ = std::move(scene_color);
    scene_depth_ = std::move(scene_depth);
    occlusion_images_ = std::move(occlusion_images);
    history_ = std::move(history);
    motion_images_ = std::move(motion);
    graph_.bind(hdr_id_, hdr_);
    graph_.bind(depth_id_, depth_);
    graph_.bind(scene_color_id_, scene_color_);
    graph_.bind(scene_depth_id_, scene_depth_);
    graph_.bind(occlusion_half_id_, occlusion_images_.half);
    graph_.bind(occlusion_id_, occlusion_images_.visibility);
    for (std::size_t i = 0; i < history_.size(); ++i) {
        graph_.bind(history_ids_[i], history_[i]);
        graph_.bind(motion_ids_[i], motion_images_[i]);
    }
    // New images hold nothing: the first resolve writes one without reading the other.
    history_write_ = 0;
    history_valid_ = false;
    previous_motion_drawn_ = false;
    log::debug("Render targets: {}x{} HDR RGBA16F + D32{}", extent.width, extent.height,
               features_.scene_copy ? " + scene color and depth copies" : "");
    return {};
}

std::expected<void, std::string> Renderer::create_present_semaphores()
{
    // All or nothing: a partially filled list would hand null semaphores to submit/present.
    const VkSemaphoreCreateInfo info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    render_finished_.resize(swapchain_.image_count(), VK_NULL_HANDLE);
    for (VkSemaphore& semaphore : render_finished_) {
        if (const VkResult r = vkCreateSemaphore(gpu_.device(), &info, nullptr, &semaphore); r != VK_SUCCESS) {
            destroy_present_semaphores();
            return std::unexpected(vk_error("vkCreateSemaphore", r));
        }
    }
    return {};
}

void Renderer::destroy_present_semaphores() noexcept
{
    for (VkSemaphore semaphore : render_finished_) {
        vkDestroySemaphore(gpu_.device(), semaphore, nullptr);
    }
    render_finished_.clear();
}

bool Renderer::recreate_swapchain()
{
    KILN_PROFILE_ZONE();
    const Extent2D size = window_.pixel_size();
    if (size.width == 0 || size.height == 0) {
        return false; // minimized; try again later
    }

    // Pending until every resource is rebuilt: any failure below leaves it set, so the next frame retries.
    swapchain_dirty_ = true;

    // Resizes are rare: a full wait keeps this simple and guarantees no image or semaphore is in use.
    drop_held_images();
    if (failed_) {
        return false; // a held image's semaphore is still signalled: acquiring on it again would be invalid
    }
    vkDeviceWaitIdle(gpu_.device());
    // The targets have the old size and are idle: free them before the swapchain, so its allocation can use
    // their memory. Until create_targets() succeeds the swapchain stays dirty and no frame is rendered.
    hdr_ = {};
    depth_ = {};
    scene_color_ = {};
    scene_depth_ = {};
    occlusion_images_ = {};
    history_ = {};
    motion_images_ = {};
    if (auto rebuilt = swapchain_.recreate(size); !rebuilt) {
        log::error("{}", rebuilt.error());
        return false;
    }
    destroy_present_semaphores();
    if (auto semaphores = create_present_semaphores(); !semaphores) {
        log::error("{}", semaphores.error());
        return false;
    }
    if (swapchain_.format() != tonemap_format_) { // rare: the surface now offers a different sRGB format
        if (auto tonemap = create_tonemap_pipeline(); !tonemap) {
            // Retrying wouldn't help (missing shader, out of memory): stop, so the game exits with an error (A-018).
            log::error("{}", tonemap.error());
            fail("Recreating the tonemap pipeline for the new swapchain format", VK_ERROR_INITIALIZATION_FAILED);
            return false;
        }
    }
    if (auto targets = create_targets(); !targets) {
        log::error("{}", targets.error());
        return false;
    }
    swapchain_dirty_ = false;
    return true;
}

void Renderer::drop_held_images() noexcept
{
    for (FrameSlot& slot : slots_) {
        if (!slot.image_held) {
            continue;
        }
        const VkSemaphoreSubmitInfo wait_info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = slot.image_acquired,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        };
        const VkSubmitInfo2 submit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .waitSemaphoreInfoCount = 1,
            .pWaitSemaphoreInfos = &wait_info,
        };
        // Only fails on device loss or out-of-memory, which end rendering anyway; the image itself goes back when the
        // swapchain is rebuilt or destroyed.
        if (const VkResult r = vkQueueSubmit2(gpu_.graphics_queue(), 1, &submit, VK_NULL_HANDLE); r != VK_SUCCESS) {
            // The image stays held (its semaphore still signalled), so a rebuild stops on failed_ and nothing
            // acquires on it again; at destruction only the device-idle wait and the semaphore's destroy remain.
            fail("vkQueueSubmit2 (dropping an early-acquired image)", r);
            continue;
        }
        slot.image_held = false;
    }
}

bool Renderer::frame_ready() noexcept
{
    if (swapchain_.present_mode() != PresentMode::Fifo || failed_ || swapchain_dirty_ || window_.minimized()) {
        return true;
    }
    const Extent2D window_size = window_.pixel_size();
    const VkExtent2D extent = swapchain_.extent();
    if (window_size.width != extent.width || window_size.height != extent.height) {
        return true; // begin_frame() rebuilds first (or skips a zero-sized window)
    }
    FrameSlot& slot = slots_[slot_index_];
    if (slot.image_held) {
        return true;
    }
    const VkDevice device = gpu_.device();
    // The fence first: once it has signalled, the slot's last submit (the one that waited on image_acquired) is done,
    // so the semaphore can be handed to a new acquire.
    const VkResult fence = vkGetFenceStatus(device, slot.in_flight);
    if (fence == VK_NOT_READY) {
        return false;
    }
    if (fence != VK_SUCCESS) {
        return true; // device lost: begin_frame()'s wait reports it
    }
    std::uint32_t image_index = 0;
    const VkResult acquired =
        vkAcquireNextImageKHR(device, swapchain_.handle(), 0, slot.image_acquired, VK_NULL_HANDLE, &image_index);
    if (acquired == VK_NOT_READY || acquired == VK_TIMEOUT) {
        return false;
    }
    if (acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR) {
        slot.image_held = true;
        slot.held_suboptimal = acquired == VK_SUBOPTIMAL_KHR;
        slot.held_image = image_index;
        return true;
    }
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
        swapchain_dirty_ = true; // nothing was acquired; begin_frame() rebuilds
        return true;
    }
    // Any other result is fatal, as in begin_frame() (A-018): failing here keeps a later retry from hiding it.
    fail("vkAcquireNextImageKHR", acquired);
    return true; // begin_frame() sees failed() and draws nothing
}

void Renderer::wait_idle() noexcept
{
    if (const VkResult r = vkDeviceWaitIdle(gpu_.device()); r != VK_SUCCESS) {
        fail("vkDeviceWaitIdle", r);
    }
}

void Renderer::fail(std::string_view what, VkResult result) noexcept
{
    if (!failed_) {
        // Same text as vk_error(), without building a std::string (which could throw in this noexcept function).
        log::error("Renderer stopped: {} failed: {}", what, to_string(result));
    }
    failed_ = true;
}

void Renderer::read_gpu_times(FrameSlot& slot) noexcept
{
    GpuFrameTimes times{.tag = slot.tag};
    if (const std::optional<double> total = slot.timer.read(times.passes)) { // the slot's fence has signalled
        times.total = *total;
        last_gpu_times_ = times;
    }
}

void Renderer::read_capture(FrameSlot& slot)
{
    if (!slot.capture) {
        return;
    }
    // The slot's fence has signalled: the copy is complete (end_frame()'s host barrier made it available).
    capture_work_ = true; // the pixel copy below allocates
    Buffer buffer = std::move(slot.capture); // freed at the end of this function, whatever happens
    if (const VkResult r = buffer.invalidate(); r != VK_SUCCESS) {
        log::warn("Screenshot: reading the capture failed: {}", to_string(r));
        return;
    }
    const std::span<const std::byte> mapped = buffer.mapped();
    capture_ = CapturedImage{.width = slot.capture_extent.width,
                             .height = slot.capture_extent.height,
                             .bgra = slot.capture_bgra,
                             .tag = slot.tag,
                             .pixels = {mapped.begin(), mapped.end()}};
}

bool Renderer::request_capture(CaptureStage stage) noexcept
{
    if (!swapchain_.readable()) {
        return false;
    }
    capture_requested_ = true;
    capture_stage_ = stage;
    return true;
}

bool Renderer::create_capture_buffer(const Frame& frame, FrameSlot& slot)
{
    if (!std::exchange(capture_requested_, false) || !swapchain_.readable()) {
        return false;
    }
    capture_work_ = true; // creating the readback buffer allocates
    const VkDeviceSize size = VkDeviceSize{frame.extent.width} * frame.extent.height * 4;
    auto buffer = Buffer::create(gpu_, {.size = size,
                                        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                        .memory = MemoryUsage::Readback,
                                        .debug_name = "screenshot readback"});
    if (!buffer) {
        log::warn("Screenshot: {}", buffer.error());
        return false;
    }
    slot.capture = std::move(*buffer);
    slot.capture_extent = frame.extent;
    slot.capture_bgra = swapchain_.format() == VK_FORMAT_B8G8R8A8_SRGB;
    return true;
}

void Renderer::record_capture(const Frame& frame, const FrameSlot& slot) noexcept
{
    graph_.begin_pass(frame.cmd, "capture", std::array{ImageAccess{swapchain_id_, ImageUse::CopyFrom}});
    const VkBufferImageCopy region{
        .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
        .imageExtent = {.width = frame.extent.width, .height = frame.extent.height, .depth = 1},
    };
    vkCmdCopyImageToBuffer(frame.cmd, graph_.image(swapchain_id_).handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           slot.capture.handle(), 1, &region);
    // Makes the copy visible to the host for read_capture(); the graph has no buffers.
    const VkMemoryBarrier2 to_host{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    };
    const VkDependencyInfo dependency{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_host,
    };
    vkCmdPipelineBarrier2(frame.cmd, &dependency);
}

std::optional<Frame> Renderer::begin_frame(std::uint64_t tag)
{
    KILN_PROFILE_ZONE();
    const Extent2D window_size = window_.pixel_size();
    if (failed_ || window_.minimized() || window_size.width == 0 || window_size.height == 0) {
        return std::nullopt;
    }
    const VkExtent2D extent = swapchain_.extent();
    const bool size_changed = window_size.width != extent.width || window_size.height != extent.height;
    if ((swapchain_dirty_ || size_changed) && !recreate_swapchain()) {
        return std::nullopt;
    }

    FrameSlot& slot = slots_[slot_index_];
    const VkDevice device = gpu_.device();
    {
        KILN_PROFILE_ZONE_N("Wait for frame slot");
        const VkResult waited =
            vkWaitForFences(device, 1, &slot.in_flight, VK_TRUE, std::numeric_limits<std::uint64_t>::max());
        if (waited != VK_SUCCESS) {
            fail("vkWaitForFences", waited);
            return std::nullopt;
        }
    }
    read_gpu_times(slot);
    read_capture(slot);

    std::uint32_t image_index = 0;
    VkResult acquired = VK_SUCCESS;
    if (slot.image_held) { // frame_ready() acquired it without blocking
        slot.image_held = false;
        image_index = slot.held_image;
        acquired = slot.held_suboptimal ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
    } else {
        acquired = vkAcquireNextImageKHR(device, swapchain_.handle(), std::numeric_limits<std::uint64_t>::max(),
                                         slot.image_acquired, VK_NULL_HANDLE, &image_index);
    }
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
        swapchain_dirty_ = true;
        return std::nullopt;
    }
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) {
        fail("vkAcquireNextImageKHR", acquired);
        return std::nullopt;
    }
    if (acquired == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty_ = true; // still usable this frame; rebuild next frame
    }

    // Only reset the fence once work is guaranteed to be submitted for this slot.
    vkResetFences(device, 1, &slot.in_flight);
    vkResetCommandPool(device, slot.pool, 0);

    const VkCommandBufferBeginInfo begin_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(slot.cmd, &begin_info);

    slot.tag = tag;
    graph_.begin_timing(slot.cmd, slot.timer);

    scene_recorded_ = false;
    scene_pass_ = MaterialPass::Opaque;
    shadows_recorded_ = false;
    probe_recorded_ = false;
    occlusion_recorded_ = false;
    frame_data_written_ = false;
    motion_drawn_ = false;
    motion_recorded_ = false;
    particle_count_ = 0;
    return Frame{.cmd = slot.cmd,
                 .extent = swapchain_.extent(),
                 .image_index = image_index,
                 .frame_data = slot.frame_data.device_address()};
}

void Renderer::draw_shadows(const Frame& frame, std::span<const MeshDraw> draws) noexcept
{
    KILN_ASSERT(!in_scene_ && !scene_recorded_ && !shadows_recorded_ && !probe_recorded_ && !occlusion_recorded_,
                "draw_shadows must come once, before the probe capture, the ambient occlusion and begin_scene");
    KILN_ASSERT(frame_data_written_ || failed_, "draw_shadows before set_frame_data");
    KILN_ASSERT(features_.shadows, "draw_shadows with shadows off");
    if (!features_.shadows) {
        return;
    }
    if (!frame_data_written_) {
        return; // the write failed: the renderer has stopped, and the shader would read stale data
    }
    // Only for the measured time: the pass starts, vertex shading included, when all earlier work is done, which is when
    // the frame's first timestamp is written. The maps' own barriers wait for nothing but the last reads of the maps.
    const VkMemoryBarrier2 after_timestamp{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                           .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
                                                           VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                      .memoryBarrierCount = 1,
                                      .pMemoryBarriers = &after_timestamp};
    vkCmdPipelineBarrier2(frame.cmd, &dependency);
    record_shadow_pass(frame.cmd, graph_, shadow_map_, shadow_ids_, lit_, meshes_, frame.frame_data, draws);
    graph_.mark(frame.cmd, kShadow);
    shadows_recorded_ = true;
}

bool Renderer::capture_reflection_probe(const Frame& frame, std::span<const MeshDraw> draws,
                                        glm::vec3 position) noexcept
{
    KILN_ASSERT(!in_scene_ && !scene_recorded_ && !probe_recorded_ && !occlusion_recorded_,
                "capture_reflection_probe must come once, before the ambient occlusion and begin_scene");
    KILN_ASSERT(frame_data_written_ || failed_, "capture_reflection_probe before set_frame_data");
    KILN_ASSERT(features_.reflections, "capture_reflection_probe with reflections off");
    if (!features_.reflections || !frame_data_written_ || in_scene_ || scene_recorded_ || probe_recorded_ ||
        occlusion_recorded_) {
        return false;
    }
    graph_.begin_pass(frame.cmd, "probe capture",
                      std::array{ImageAccess{shadow_ids_.map, ImageUse::Sampled},
                                 ImageAccess{shadow_ids_.transmittance, ImageUse::Sampled}});
    if (!record_reflection_probe_capture(frame.cmd, reflection_probe_, lit_, meshes_, environment_, shadow_map_,
                                         sky_, frame_data_, position, draws, slot_index_)) {
        return false; // skipped: no capture was recorded, and it may be retried
    }
    // The main view samples the capture just recorded (draw_meshes binds it), so its frame data must carry this
    // capture's anchor with enabled set, whatever the caller set for the previous cube. Capturing is not set here:
    // the main view has scene copies. The slot's fence was waited in begin_frame(), so rewriting the mapped buffer
    // before submission is safe, as in set_frame_data().
    frame_data_.probe_position = glm::vec4{position, kProbeFlagEnabled};
    if (const VkResult r = slots_[slot_index_].frame_data.write(std::as_bytes(std::span{&frame_data_, 1}));
        r != VK_SUCCESS) {
        // Publication failed: the renderer has stopped (fail()), and reporting success would let the caller
        // clear its forced-recapture state for a capture the main view never sampled from its anchor.
        // Report failure like a skipped capture.
        fail("frame data write", r);
        return false;
    }
    graph_.mark(frame.cmd, kProbe);
    probe_recorded_ = true;
    return true;
}

void Renderer::draw_ambient_occlusion(const Frame& frame, std::span<const MeshDraw> draws) noexcept
{
    KILN_ASSERT(!in_scene_ && !scene_recorded_ && !occlusion_recorded_,
                "draw_ambient_occlusion must come once, before begin_scene");
    KILN_ASSERT(frame_data_written_ || failed_, "draw_ambient_occlusion before set_frame_data");
    KILN_ASSERT(features_.occlusion, "draw_ambient_occlusion with occlusion off");
    if (!features_.occlusion || !frame_data_written_ || in_scene_ || scene_recorded_ || occlusion_recorded_) {
        return;
    }
    record_ambient_occlusion(frame.cmd, graph_, occlusion_,
                             {.half = occlusion_half_id_, .visibility = occlusion_id_, .depth = depth_id_}, lit_,
                             meshes_, frame.frame_data, draws);
    graph_.mark(frame.cmd, kOcclusion);
    occlusion_recorded_ = true;
    // Tells the scene's shaders to read it. Rewriting the mapped buffer before submission is safe, as in
    // capture_reflection_probe(), whose own views have copies of the frame data without the flag.
    frame_data_.shadow.z = 1.0f;
    if (const VkResult r = slots_[slot_index_].frame_data.write(std::as_bytes(std::span{&frame_data_, 1}));
        r != VK_SUCCESS) {
        fail("frame data write", r);
    }
}

void Renderer::begin_scene(const Frame& frame, const glm::vec4& clear_color) noexcept
{
    KILN_ASSERT(!in_scene_ && !scene_recorded_, "begin_scene called twice in one frame");
    graph_.begin_pass(frame.cmd, "scene",
                      std::array{ImageAccess{hdr_id_, ImageUse::ColorTarget, Contents::Discard},
                                 ImageAccess{depth_id_, ImageUse::DepthTarget, Contents::Discard},
                                 ImageAccess{shadow_ids_.map, ImageUse::Sampled},
                                 ImageAccess{shadow_ids_.transmittance, ImageUse::Sampled},
                                 ImageAccess{occlusion_recorded_ ? occlusion_id_ : kNoImage, ImageUse::Sampled}});
    const VkRenderingAttachmentInfo color{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = hdr_.view(),
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue = {.color = {.float32 = {clear_color.r, clear_color.g, clear_color.b, clear_color.a}}},
    };
    const VkRenderingAttachmentInfo depth{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth_.view(),
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        // Stored: a capture_scene_color() ends this pass and resumes with depth loaded (negligible on desktop GPUs).
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .clearValue = {.depthStencil = {.depth = 0.0f}}, // reverse-Z: 0 is the far plane
    };
    const VkRenderingInfo rendering{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {.extent = frame.extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
        .pDepthAttachment = &depth,
    };
    vkCmdBeginRendering(frame.cmd, &rendering);
    set_full_viewport(frame.cmd, frame.extent);
    in_scene_ = true;
}

void Renderer::end_scene(const Frame& frame) noexcept
{
    KILN_ASSERT(in_scene_, "end_scene without begin_scene");
    vkCmdEndRendering(frame.cmd);
    graph_.mark(frame.cmd, scene_pass_ == MaterialPass::Opaque ? kScene : kTransparent);
    in_scene_ = false;
    scene_recorded_ = true;
}

void Renderer::set_frame_data([[maybe_unused]] const Frame& frame, const FrameData& data) noexcept
{
    FrameSlot& slot = slots_[slot_index_];
    KILN_ASSERT(frame.cmd == slot.cmd, "set_frame_data with a frame that isn't the current one");
    // begin_frame() waited for this slot's fence, so the GPU no longer reads the buffer; the submit in
    // end_frame() makes the host write visible to the GPU.
    if (const VkResult r = slot.frame_data.write(std::as_bytes(std::span{&data, 1})); r != VK_SUCCESS) {
        fail("frame data write", r);
        return;
    }
    frame_data_ = data;
    frame_data_written_ = true;
}

void Renderer::draw_sky(const Frame& frame) noexcept
{
    KILN_ASSERT(in_scene_, "draw_sky outside begin_scene/end_scene");
    KILN_ASSERT(frame_data_written_ || failed_, "draw_sky before set_frame_data");
    KILN_ASSERT(features_.sky, "draw_sky with the sky off");
    if (!features_.sky || !frame_data_written_) {
        return; // the write failed: the renderer has stopped, and the shader would read stale data
    }
    record_sky(frame.cmd, sky_, frame.frame_data);
}

void Renderer::draw_meshes(const Frame& frame, std::span<const MeshDraw> draws) noexcept
{
    KILN_ASSERT(in_scene_, "draw_meshes outside begin_scene/end_scene");
    KILN_ASSERT(frame_data_written_ || failed_, "draw_meshes before set_frame_data");
    KILN_ASSERT(features_.meshes || draws.empty(), "draw_meshes with meshes off");
    if (!features_.meshes || draws.empty() || !frame_data_written_) {
        return;
    }
    // Binding 7: the latest probe capture, or the environment specular cube before the first one. Whether
    // shaders sample it as a probe is the frame data's enabled flag, which the game sets with the anchor.
    const ProbeInput probe = reflection_probe_.input();
    const AmbientOcclusionInput occlusion =
        occlusion_recorded_ ? AmbientOcclusionInput{.visibility = occlusion_images_.visibility.view(),
                                                    .sampler = scene_samplers_.depth.handle()}
                            : AmbientOcclusionInput{};
    if (scene_pass_ == MaterialPass::Opaque) {
        record_mesh_draws(frame.cmd, lit_, meshes_, environment_, shadow_map_, frame.frame_data, draws,
                          MaterialPass::Opaque, {}, false, probe, occlusion);
        return;
    }
    record_mesh_draws(frame.cmd, lit_, meshes_, environment_, shadow_map_, frame.frame_data, draws, scene_pass_,
                      scene_samplers_.inputs(scene_color_, scene_depth_), false, probe, occlusion);
}

void Renderer::capture_scene_color(const Frame& frame) noexcept
{
    KILN_ASSERT(in_scene_ && scene_pass_ == MaterialPass::Opaque,
                "capture_scene_color: at most once per frame, between begin_scene/end_scene");
    KILN_ASSERT(features_.scene_copy, "capture_scene_color with the scene copies off");
    if (!features_.scene_copy || !in_scene_ || scene_pass_ != MaterialPass::Opaque) {
        return;
    }
    graph_.mark(frame.cmd, kScene); // inside the rendering pass: the opaque scene ends here
    record_scene_color_capture(frame.cmd, graph_,
                               {.color = hdr_id_,
                                .depth = depth_id_,
                                .color_copy = scene_color_id_,
                                .depth_copy = scene_depth_id_});
    scene_pass_ = MaterialPass::Transparent;
}

void Renderer::draw_motion_vectors(const Frame& frame, std::span<const MeshDraw> draws) noexcept
{
    KILN_ASSERT(scene_recorded_ && !in_scene_ && !motion_recorded_,
                "draw_motion_vectors: once per frame, between end_scene and end_frame");
    if (!scene_recorded_ || in_scene_ || motion_recorded_) {
        return;
    }
    motion_recorded_ = true;
    if (taa_samples_ <= 1 || !features_.meshes || !frame_data_written_) {
        return; // no resolve to use it, nothing that moves, or no frame data to project with (the renderer has stopped)
    }
    motion_drawn_ = record_motion_vectors(frame.cmd, graph_, motion_, meshes_, motion_ids_[history_write_], depth_id_,
                                          frame.frame_data, draws);
}

void Renderer::draw_particles([[maybe_unused]] const Frame& frame, std::span<const ParticleSprite> sprites) noexcept
{
    KILN_ASSERT(scene_recorded_ && !in_scene_, "draw_particles: between end_scene and end_frame");
    KILN_ASSERT(features_.particles || sprites.empty(), "draw_particles with particles off");
    if (!features_.particles) {
        return;
    }
    const std::size_t count = std::min<std::size_t>(sprites.size(), kMaxParticleSprites - particle_count_);
    if (count == 0 || !frame_data_written_) {
        return;
    }
    // begin_frame() waited for this slot's fence, so the GPU no longer reads the buffer.
    if (const VkResult r = slots_[slot_index_].particles.write(std::as_bytes(sprites.first(count)),
                                                              VkDeviceSize{particle_count_} * sizeof(ParticleSprite));
        r != VK_SUCCESS) {
        fail("particle write", r);
        return;
    }
    particle_count_ += static_cast<std::uint32_t>(count);
}

ImageId Renderer::record_particle_pass(const Frame& frame, ImageId scene) noexcept
{
    if (particle_count_ == 0) {
        return scene;
    }
    if (scene != hdr_id_) {
        // The resolve has read the HDR target, so its contents can go.
        graph_.begin_pass(frame.cmd, "particle background",
                          std::array{ImageAccess{scene, ImageUse::CopyFrom},
                                     ImageAccess{hdr_id_, ImageUse::CopyTo, Contents::Discard}});
        const VkImageSubresourceLayers layers{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1};
        const VkImageCopy region{
            .srcSubresource = layers,
            .dstSubresource = layers,
            .extent = {.width = frame.extent.width, .height = frame.extent.height, .depth = 1},
        };
        vkCmdCopyImage(frame.cmd, graph_.image(scene).handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hdr_.handle(),
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    graph_.begin_pass(frame.cmd, "particles",
                      std::array{ImageAccess{hdr_id_, ImageUse::ColorTarget},
                                 ImageAccess{depth_id_, ImageUse::DepthTest}});
    const VkRenderingAttachmentInfo color{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = hdr_.view(),
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingAttachmentInfo depth{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = depth_.view(),
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_NONE, // only tested: STORE would count as a write
    };
    const VkRenderingInfo rendering{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {.extent = frame.extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color,
        .pDepthAttachment = &depth,
    };
    vkCmdBeginRendering(frame.cmd, &rendering);
    set_full_viewport(frame.cmd, frame.extent);
    record_particles(frame.cmd, particles_, frame.frame_data, slots_[slot_index_].particles.device_address(),
                     particle_count_, frame.extent.height);
    vkCmdEndRendering(frame.cmd);
    graph_.mark(frame.cmd, kParticles);
    return hdr_id_;
}

void Renderer::record_tonemap(const Frame& frame, ImageId source) noexcept
{
    graph_.begin_pass(frame.cmd, "tonemap",
                      std::array{ImageAccess{source, ImageUse::Sampled},
                                 ImageAccess{swapchain_id_, ImageUse::ColorTarget, Contents::Discard}});

    const VkRenderingAttachmentInfo attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = graph_.image(swapchain_id_).view,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, // the fullscreen triangle covers every pixel
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingInfo rendering{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {.extent = frame.extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    };
    vkCmdBeginRendering(frame.cmd, &rendering);
    set_full_viewport(frame.cmd, frame.extent);
    vkCmdBindPipeline(frame.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemap_.handle());

    const VkDescriptorImageInfo hdr_info{.imageView = graph_.image(source).view,
                                         .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        .pImageInfo = &hdr_info,
    };
    vkCmdPushDescriptorSetKHR(frame.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemap_.layout(), 0, 1, &write);
    vkCmdPushConstants(frame.cmd, tonemap_.layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(exposure_), &exposure_);
    vkCmdDraw(frame.cmd, 3, 1, 0, 0);
    vkCmdEndRendering(frame.cmd);
    graph_.mark(frame.cmd, kTonemap);
}

void Renderer::record_overlays(const Frame& frame, std::span<const OverlayDraw> overlays) noexcept
{
    if (overlays.empty()) {
        return;
    }
    graph_.begin_pass(frame.cmd, "overlays", std::array{ImageAccess{swapchain_id_, ImageUse::ColorTarget}});
    const VkRenderingAttachmentInfo attachment{
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = graph_.image(swapchain_id_).view,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    const VkRenderingInfo rendering{
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = {.extent = frame.extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    };
    vkCmdBeginRendering(frame.cmd, &rendering);
    for (const OverlayDraw& overlay : overlays) {
        if (overlay.record != nullptr) {
            set_full_viewport(frame.cmd, frame.extent); // each overlay starts from the documented state
            overlay.record(overlay.user, frame.cmd);
        }
    }
    vkCmdEndRendering(frame.cmd);
    graph_.mark(frame.cmd, kOverlay);
}

void Renderer::end_frame(const Frame& frame, std::span<const OverlayDraw> overlays)
{
    KILN_PROFILE_ZONE();
    FrameSlot& slot = slots_[slot_index_];

    KILN_ASSERT(scene_recorded_ && !in_scene_, "end_frame needs a complete begin_scene/end_scene pass");
    ImageId image = hdr_id_;
    if (taa_samples_ > 1) {
        const std::uint32_t previous = history_write_ ^ 1u;
        // Without this frame's data (its write failed: the renderer has stopped) the reprojection would be stale.
        const bool reproject = history_valid_ && frame_data_written_;
        record_temporal_resolve(frame.cmd, graph_, temporal_,
                                {.color = hdr_id_,
                                 .depth = depth_id_,
                                 .history = reproject ? history_ids_[previous] : kNoImage,
                                 .output = history_ids_[history_write_],
                                 .motion = motion_drawn_ ? motion_ids_[history_write_] : kNoImage,
                                 .previous_motion = previous_motion_drawn_ ? motion_ids_[previous] : kNoImage},
                                frame.frame_data, temporal_history_weight(taa_samples_));
        graph_.mark(frame.cmd, kTonemap); // the delta to --samples 1 is the resolve
        image = history_ids_[history_write_];
        history_write_ = previous;
        history_valid_ = true;
        previous_motion_drawn_ = motion_drawn_;
    }
    image = record_particle_pass(frame, image);
    // The submit waits for the image's acquire semaphore at the color attachment stage; its contents don't matter.
    graph_.bind(swapchain_id_,
                {.handle = swapchain_.images()[frame.image_index],
                 .view = swapchain_.image_views()[frame.image_index],
                 .extent = frame.extent},
                {.write_stages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT});
    record_tonemap(frame, image);
    const bool capture = create_capture_buffer(frame, slot);
    if (capture && capture_stage_ == CaptureStage::BeforeOverlays) {
        record_capture(frame, slot);
    }
    record_overlays(frame, overlays);
    if (capture && capture_stage_ == CaptureStage::Final) {
        record_capture(frame, slot);
    }
    graph_.begin_pass(frame.cmd, "present", std::array{ImageAccess{swapchain_id_, ImageUse::Present}});
    vkEndCommandBuffer(frame.cmd);

    const VkSemaphore render_finished = render_finished_[frame.image_index];
    const VkSemaphoreSubmitInfo wait_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = slot.image_acquired,
        .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
    };
    const VkSemaphoreSubmitInfo signal_info{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = render_finished,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };
    const VkCommandBufferSubmitInfo cmd_info{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = frame.cmd,
    };
    const VkSubmitInfo2 submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = 1,
        .pWaitSemaphoreInfos = &wait_info,
        .commandBufferInfoCount = 1,
        .pCommandBufferInfos = &cmd_info,
        .signalSemaphoreInfoCount = 1,
        .pSignalSemaphoreInfos = &signal_info,
    };
    if (const VkResult r = vkQueueSubmit2(gpu_.graphics_queue(), 1, &submit, slot.in_flight); r != VK_SUCCESS) {
        // Nothing will signal render_finished or the slot fence: presenting or reusing the slot would hang or
        // misuse the semaphores. Submit only fails on device loss or out-of-memory, so stop rendering.
        fail("vkQueueSubmit2", r);
        return;
    }

    const VkSwapchainKHR swapchain = swapchain_.handle();
    const VkPresentInfoKHR present{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &render_finished,
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &frame.image_index,
    };
    const VkResult presented = vkQueuePresentKHR(gpu_.present_queue(), &present);
    if (presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty_ = true;
    } else if (presented != VK_SUCCESS) {
        fail("vkQueuePresentKHR", presented);
    }

    slot_index_ = (slot_index_ + 1) % kFramesInFlight;
}

} // namespace kiln
