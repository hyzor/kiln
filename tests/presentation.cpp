// Presentation self test: a FIFO swapchain on the real window, driven the way the game loop drives it.

#include "topics.hpp"

#include "kiln/core/log.hpp"
#include "kiln/platform/events.hpp"
#include "kiln/platform/keyboard.hpp"
#include "kiln/platform/window.hpp"
#include "kiln/procgen/box.hpp"
#include "kiln/render/camera.hpp"
#include "kiln/render/gpu_context.hpp"
#include "kiln/render/mesh_draw.hpp"
#include "kiln/render/particles.hpp"
#include "kiln/render/renderer.hpp"
#include "kiln/render/test_support.hpp"
#include "kiln/render/upload.hpp"
#include "kiln/render/vulkan.hpp"

#include <glm/ext/matrix_transform.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <thread>

namespace kiln {
namespace {

using testing::Checker;
using Clock = std::chrono::steady_clock;

// The smallest complete frame: frame data, empty ambient occlusion and scene passes, tonemap and present. `begin_took` gets
// begin_frame()'s duration: after frame_ready() said yes it must not block either.
bool draw_empty_frame(Renderer& renderer, Clock::duration& begin_took)
{
    const Clock::time_point before = Clock::now();
    auto frame = renderer.begin_frame();
    begin_took = Clock::now() - before;
    if (!frame) {
        return false;
    }
    renderer.set_frame_data(*frame, FrameData{});
    renderer.draw_ambient_occlusion(*frame, {}); // its images must follow a swapchain rebuild too
    renderer.begin_scene(*frame, glm::vec4{0.1f, 0.2f, 0.3f, 1.0f});
    renderer.end_scene(*frame);
    renderer.end_frame(*frame);
    return !renderer.failed();
}

// Asks frame_ready() until it says yes, as the loop does (a short sleep between asks), timing every call. False if
// it never did within `limit`.
// Calls slower than this count as blocking: a blocking acquire waits for a vblank (≈ 16.7 ms at 60 Hz, 4.2 ms at
// 240 Hz, 1 ms only past 1000 Hz), while a non-blocking call takes a fraction of a millisecond (≈ 0.3 ms at most on
// the 780M).
constexpr Clock::duration kSlowCall = std::chrono::milliseconds{1};

struct ReadyStats {
    std::uint32_t calls = 0;
    std::uint32_t slow_calls = 0; // over kSlowCall
    std::uint32_t not_ready = 0;
    Clock::duration slowest{};
};

bool wait_until_ready(Renderer& renderer, Window& window, Keyboard& keyboard, Clock::duration limit,
                      ReadyStats& stats)
{
    const Clock::time_point give_up = Clock::now() + limit;
    while (Clock::now() < give_up) {
        pump_events(window, keyboard);
        const Clock::time_point before = Clock::now();
        const bool ready = renderer.frame_ready();
        const Clock::duration took = Clock::now() - before;
        ++stats.calls;
        stats.slow_calls += took > kSlowCall ? 1u : 0u;
        stats.slowest = std::max(stats.slowest, took);
        if (ready) {
            return true;
        }
        ++stats.not_ready;
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return false;
}

// The passes a frame may leave out, as bits of a combination.
constexpr std::uint32_t kWithShadows = 1;
constexpr std::uint32_t kWithOcclusion = 2;
constexpr std::uint32_t kWithSceneCopy = 4;
constexpr std::uint32_t kWithMotion = 8;
constexpr std::uint32_t kWithParticles = 16;
constexpr std::uint32_t kWithOverlay = 32;
constexpr std::uint32_t kWithReflections = 64;
constexpr std::uint32_t kCombinations = 128;

// An overlay that fills the image with pure red.
void fill_red(void* user, VkCommandBuffer cmd) noexcept
{
    const VkClearAttachment red{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                .clearValue = {.color = {.float32 = {1.0f, 0.0f, 0.0f, 1.0f}}}};
    const VkClearRect all{.rect = {.extent = *static_cast<const VkExtent2D*>(user)}, .layerCount = 1};
    vkCmdClearAttachments(cmd, 1, &red, 1, &all);
}

// Whether the middle of a captured image is the overlay's red.
bool is_red(const CapturedImage& image)
{
    const std::size_t at = (std::size_t{image.height} / 2 * image.width + image.width / 2) * 4;
    const auto red = std::to_integer<int>(image.pixels[at + (image.bgra ? 2 : 0)]);
    const auto green = std::to_integer<int>(image.pixels[at + 1]);
    return red == 255 && green == 0;
}

// Frames with every combination of optional passes, a screenshot of each (before the overlays in every other one) and a
// swapchain rebuild halfway. That each leaves the images as the next one needs them is checked by the validation layers
// (the run's summary must be clean); here, that the screenshot shows what it should and only recorded passes take time.
void test_pass_combinations(GpuContext& gpu, Window& window, std::uint32_t taa_samples, Checker& c)
{
    auto created = Renderer::create(gpu, window, {.present_mode = PresentMode::Mailbox, .taa_samples = taa_samples});
    std::unique_ptr<Renderer>* renderer_ptr = c.expect(created, "renderer created");
    if (renderer_ptr == nullptr) {
        return;
    }
    Renderer& renderer = **renderer_ptr;
    UploadBatch upload{gpu};
    auto mesh = renderer.meshes().add(upload, procgen::box(glm::vec3{1.0f}));
    auto uploaded = upload.submit();
    if (!c.expect(mesh, "box mesh added") || !c.expect(uploaded, "box mesh uploaded")) {
        return;
    }
    // Reads both scene copies, so it is drawn only after them.
    auto transparent = renderer.add_material({.fragment_shader = "scene_copy_test.frag",
                                              .debug_name = "self-test transparent",
                                              .pass = MaterialPass::Transparent});
    if (!c.expect(transparent, "transparent material added")) {
        return;
    }
    const std::array draws{MeshDraw{.mesh = *mesh, .dynamic = true},
                           MeshDraw{.model = glm::translate(glm::mat4{1.0f}, glm::vec3{0.0f, 0.0f, 2.0f}),
                                    .mesh = *mesh,
                                    .material = *transparent}};
    const std::array particles{ParticleSprite{.position = {0.0f, 2.0f, 0.0f}, .size = 0.2f, .color = glm::vec4{1.0f}}};
    const Camera camera{.position = {0.0f, 0.0f, 5.0f}};

    std::uint32_t drawn = 0;
    std::uint32_t captures = 0;
    std::uint32_t wrong_captures = 0;
    std::uint32_t timed = 0;
    std::uint32_t wrong_times = 0;
    std::uint32_t reflections = 0;
    const bool can_capture = renderer.request_capture();
    const auto before_overlays = [](std::uint32_t combination) { return combination % 2 == 1; };
    const auto collect = [&] {
        if (const auto image = renderer.take_capture()) {
            const auto of = static_cast<std::uint32_t>(image->tag);
            ++captures;
            wrong_captures += is_red(*image) != ((of & kWithOverlay) != 0 && !before_overlays(of)) ? 1u : 0u;
        }
        if (const auto times = renderer.take_gpu_times()) {
            const auto has = [&](std::uint32_t pass) { return (times->tag & pass) != 0; };
            const auto zero = [&](std::size_t pass) { return times->passes[pass] == 0.0; };
            ++timed;
            const bool wrong = (!has(kWithShadows) && !zero(0)) || (!has(kWithReflections) && !zero(1)) ||
                               (!has(kWithOcclusion) && !zero(2)) || (!has(kWithSceneCopy) && !zero(4)) ||
                               (!has(kWithParticles) && !zero(5)) || (!has(kWithOverlay) && !zero(7));
            wrong_times += wrong ? 1u : 0u;
        }
    };
    for (std::uint32_t i = 0; i < kCombinations; ++i) {
        if (i == kCombinations / 2) {
            renderer.request_swapchain_rebuild();
        }
        if (can_capture) {
            (void)renderer.request_capture(before_overlays(i) ? CaptureStage::BeforeOverlays : CaptureStage::Final);
        }
        auto frame = renderer.begin_frame(i);
        if (!frame) {
            break;
        }
        const auto with = [&](std::uint32_t pass) { return (i & pass) != 0; };
        const float aspect = static_cast<float>(frame->extent.width) / static_cast<float>(frame->extent.height);
        renderer.set_frame_data(*frame, make_frame_data(camera, aspect, SunLight{}, 0.0f));
        if (with(kWithShadows)) {
            renderer.draw_shadows(*frame, draws);
        }
        if (with(kWithReflections)) {
            reflections += renderer.capture_reflection_probe(*frame, draws, glm::vec3{0.0f, 3.0f, 0.0f}) ? 1u : 0u;
        }
        if (with(kWithOcclusion)) {
            renderer.draw_ambient_occlusion(*frame, draws);
        }
        renderer.begin_scene(*frame, glm::vec4{0.1f, 0.2f, 0.3f, 1.0f});
        renderer.draw_meshes(*frame, draws);
        if (with(kWithSceneCopy)) {
            renderer.capture_scene_color(*frame);
            renderer.draw_meshes(*frame, draws);
        }
        renderer.end_scene(*frame);
        if (with(kWithMotion)) {
            renderer.draw_motion_vectors(*frame, draws);
        }
        if (with(kWithParticles)) {
            renderer.draw_particles(*frame, particles);
        }
        const std::array overlays{OverlayDraw{.record = fill_red, .user = &frame->extent}};
        renderer.end_frame(*frame, std::span{overlays}.first(with(kWithOverlay) ? 1 : 0));
        if (renderer.failed()) {
            break;
        }
        ++drawn;
        collect();
    }
    c.check(drawn == kCombinations, std::format("{} of {} combinations of passes drawn, {} TAA sample(s)", drawn,
                                                kCombinations, taa_samples));
    c.check(reflections == kCombinations / 2, std::format("{} reflection captures recorded", reflections));
    c.check(!can_capture || (captures + Renderer::kFramesInFlight >= kCombinations && wrong_captures == 0),
            std::format("{} screenshots show the overlay only when taken after it ({} wrong)", captures, wrong_captures));
    c.check(gpu.timestamp_valid_bits() == 0 || (timed > 0 && wrong_times == 0),
            std::format("a pass that didn't run takes no time ({} of {} frames wrong)", wrong_times, timed));
}

} // namespace

bool run_presentation_self_test(GpuContext& gpu, Window& window)
{
    Checker c;
    log::info("Self test: presentation (FIFO, non-blocking frame start)");
    Keyboard keyboard;
    auto created = Renderer::create(gpu, window, {.present_mode = PresentMode::Fifo, .taa_samples = 1});
    std::unique_ptr<Renderer>* renderer_ptr = c.expect(created, "FIFO renderer created");
    if (renderer_ptr == nullptr) {
        return false;
    }
    Renderer& renderer = **renderer_ptr;
    c.check(renderer.swapchain().present_mode() == PresentMode::Fifo, "the swapchain presents with FIFO");

    // Enough frames that the queue fills: FIFO then frees an image only at vblank, so frame_ready() must say "not
    // yet" instead of blocking (on a display that never makes it wait, the timing check below still holds).
    constexpr std::uint32_t kFrames = 30;
    constexpr auto kLimit = std::chrono::seconds{2}; // per frame; far beyond any refresh interval
    ReadyStats stats;
    std::uint32_t drawn = 0;
    std::uint32_t slow_begins = 0; // begin_frame() over kSlowCall after frame_ready() said yes
    Clock::duration begin_took{};
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        if (!wait_until_ready(renderer, window, keyboard, kLimit, stats) || !draw_empty_frame(renderer, begin_took)) {
            break;
        }
        slow_begins += begin_took > kSlowCall ? 1u : 0u;
        ++drawn;
    }
    c.check(drawn == kFrames, std::format("{} of {} FIFO frames drawn after frame_ready()", drawn, kFrames));
    // A blocking acquire would be slow on nearly every call once the queue is full (each of the 30 frames waits for
    // a vblank); a descheduled test thread makes only the odd call slow, so a few are allowed.
    const double slowest_ms = std::chrono::duration<double, std::milli>{stats.slowest}.count();
    const std::uint32_t allowed_slow = std::max(3u, stats.calls / 20);
    c.check(stats.slow_calls <= allowed_slow,
            std::format("frame_ready() doesn't block: {} of {} calls over 1 ms (at most {}; slowest {:.2f} ms), {} "
                        "not-ready answers",
                        stats.slow_calls, stats.calls, allowed_slow, slowest_ms, stats.not_ready));
    // If frame_ready() said yes without holding an image, begin_frame() would do the blocking acquire itself.
    c.check(drawn == kFrames && slow_begins <= 3,
            std::format("begin_frame() after frame_ready() doesn't block: {} of {} over 1 ms (at most 3)", slow_begins,
                        drawn));

    // An image frame_ready() acquired early, then a rebuild before any frame uses it: the held image's acquire
    // semaphore must be consumed, or the next acquire on it is invalid (validation reports it at exit). A true answer
    // can also mean a resize or a rebuild is due, with nothing held, so the hold itself is checked.
    const bool held = wait_until_ready(renderer, window, keyboard, kLimit, stats) && renderer.holds_early_image();
    c.check(held, "frame_ready() holds an image before the rebuild");
    renderer.request_swapchain_rebuild();
    c.check(held && draw_empty_frame(renderer, begin_took) && draw_empty_frame(renderer, begin_took),
            "frames render after a swapchain rebuild with an early-acquired image");

    // Shutdown while holding one: the destructor gives it back (drop_held_images()) before waiting for the device.
    // Called here first so its result is checked; the destructor then finds nothing held. The semaphore's state at
    // destruction is checked by the run's validation summary (required clean in Debug, cmake/run_check.cmake).
    c.check(wait_until_ready(renderer, window, keyboard, kLimit, stats) && renderer.holds_early_image(),
            "frame_ready() holds an image before shutdown");
    renderer.drop_held_images();
    c.check(!renderer.failed() && !renderer.holds_early_image(), "an early-acquired image is given back at shutdown");
    created = std::unexpected(std::string{"destroyed"});

    log::info("Self test: every combination of passes");
    test_pass_combinations(gpu, window, 1, c);
    test_pass_combinations(gpu, window, 4, c);

    if (c.failures() == 0) {
        log::info("Self test: presentation passed");
    } else {
        log::error("Self test: presentation: {} check(s) failed", c.failures());
    }
    return c.failures() == 0;
}

} // namespace kiln
