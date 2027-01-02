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
#include <string_view>
#include <thread>
#include <vector>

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
// The first combination again at the end, so that a frame without reflections also follows one with them.
constexpr std::uint32_t kCombinationFrames = kCombinations + 1;

// Where GpuTimes::passes has the time of a pass that can be left out. Motion vectors have none of their own.
struct OptionalPassTime {
    std::uint32_t combination_bit = 0;
    std::size_t time = 0;
};
constexpr std::array kOptionalPassTimes{
    OptionalPassTime{.combination_bit = kWithShadows, .time = 0},
    OptionalPassTime{.combination_bit = kWithReflections, .time = 1},
    OptionalPassTime{.combination_bit = kWithOcclusion, .time = 2},
    OptionalPassTime{.combination_bit = kWithSceneCopy, .time = 4},
    OptionalPassTime{.combination_bit = kWithParticles, .time = 5},
    OptionalPassTime{.combination_bit = kWithOverlay, .time = 7},
};

// An overlay that fills the image with pure red.
void fill_red(void* user, VkCommandBuffer cmd) noexcept
{
    const VkClearAttachment red{.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                .clearValue = {.color = {.float32 = {1.0f, 0.0f, 0.0f, 1.0f}}}};
    const VkClearRect all{.rect = {.extent = *static_cast<const VkExtent2D*>(user)}, .layerCount = 1};
    vkCmdClearAttachments(cmd, 1, &red, 1, &all);
}

// What the middle of a captured image shows: the overlay's red, the transparent box's green or the rest of the scene.
enum class Middle : std::uint8_t { Overlay, Transparent, Scene };

Middle middle_of(const CapturedImage& image)
{
    const std::size_t at = (std::size_t{image.height} / 2 * image.width + image.width / 2) * 4;
    const auto red = std::to_integer<int>(image.pixels[at + (image.bgra ? 2 : 0)]);
    const auto green = std::to_integer<int>(image.pixels[at + 1]);
    const auto blue = std::to_integer<int>(image.pixels[at + (image.bgra ? 0 : 2)]);
    if (red == 255 && green == 0) {
        return Middle::Overlay;
    }
    return green > 2 * std::max(red, blue) ? Middle::Transparent : Middle::Scene;
}

// Frames with every combination of optional passes, a screenshot of each (before the overlays in every other one) and a
// swapchain rebuild on the way. That each leaves the images as the next one needs them is checked by the validation
// layers (the run's summary must be clean); here, that the screenshot shows what it should and only recorded passes take time.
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
                                    .material = *transparent,
                                    .params = {0.0f, 1.0f, 0.0f, 1.0f}}}; // its marker colour: green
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
            const Middle below = (of & kWithSceneCopy) != 0 ? Middle::Transparent : Middle::Scene;
            const Middle expected = (of & kWithOverlay) != 0 && !before_overlays(of) ? Middle::Overlay : below;
            wrong_captures += middle_of(*image) != expected ? 1u : 0u;
        }
        if (const auto times = renderer.take_gpu_times()) {
            ++timed;
            const bool wrong = std::ranges::any_of(kOptionalPassTimes, [&](const OptionalPassTime& pass) {
                return (times->tag & pass.combination_bit) == 0 && times->passes[pass.time] != 0.0;
            });
            wrong_times += wrong ? 1u : 0u;
        }
    };
    for (std::uint32_t frame_index = 0; frame_index < kCombinationFrames; ++frame_index) {
        const std::uint32_t i = frame_index % kCombinations;
        // Not where the reflections start: a rebuild waits for the GPU, which would hide a missing barrier there.
        if (frame_index == kCombinations / 4) {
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
    c.check(drawn == kCombinationFrames,
            std::format("{} of {} frames with every combination of passes, {} TAA sample(s)", drawn, kCombinationFrames,
                        taa_samples));
    c.check(reflections == kCombinations / 2, std::format("{} reflection captures recorded", reflections));
    c.check(!can_capture || (captures + Renderer::kFramesInFlight >= kCombinationFrames && wrong_captures == 0),
            std::format("{} screenshots show the overlay and the transparent box only when drawn ({} wrong)", captures, wrong_captures));
    c.check(gpu.timestamp_valid_bits() == 0 || (timed > 0 && wrong_times == 0),
            std::format("a pass that didn't run takes no time ({} of {} frames wrong)", wrong_times, timed));
}

// A renderer without some of its features, and every pass it still has: nothing that is left may need what is off. What
// the frames bind and use is checked by the validation layers, as above.
void test_features(GpuContext& gpu, Window& window, std::string_view name, const RendererFeatures& wanted, Checker& c)
{
    auto created =
        Renderer::create(gpu, window, {.present_mode = PresentMode::Mailbox, .features = wanted, .taa_samples = 4});
    std::unique_ptr<Renderer>* renderer_ptr = c.expect(created, std::format("renderer created: {}", name));
    if (renderer_ptr == nullptr) {
        return;
    }
    Renderer& renderer = **renderer_ptr;
    const RendererFeatures& has = renderer.features();
    const auto off = [](bool asked, bool got) { return asked || !got; };
    c.check(off(wanted.meshes, has.meshes) && off(wanted.sky, has.sky) && off(wanted.shadows, has.shadows) &&
                off(wanted.reflections, has.reflections) && off(wanted.occlusion, has.occlusion) &&
                off(wanted.scene_copy, has.scene_copy) && off(wanted.particles, has.particles),
            std::format("{}: what was switched off is off", name));
    c.check((has.meshes || (!has.shadows && !has.reflections && !has.occlusion)) && (has.sky || !has.reflections),
            std::format("{}: what needs a feature that is off is off too", name));

    std::vector<MeshDraw> draws;
    const MaterialDesc transparent{.fragment_shader = "scene_copy_test.frag",
                                   .debug_name = "self-test transparent",
                                   .pass = MaterialPass::Transparent,
                                   .sun_transmittance_shader = "sun_transmittance_test.frag"};
    auto material = renderer.add_material(transparent);
    c.check(material.has_value() == has.meshes, std::format("{}: materials only with meshes", name));
    if (has.meshes && material) {
        UploadBatch upload{gpu};
        auto mesh = renderer.meshes().add(upload, procgen::box(glm::vec3{1.0f}));
        auto uploaded = upload.submit();
        if (!c.expect(mesh, "box mesh added") || !c.expect(uploaded, "box mesh uploaded")) {
            return;
        }
        draws = {MeshDraw{.mesh = *mesh, .dynamic = true},
                 MeshDraw{.model = glm::translate(glm::mat4{1.0f}, glm::vec3{0.0f, 0.0f, 2.0f}),
                          .mesh = *mesh,
                          .material = *material,
                          .params = {0.0f, 1.0f, 0.0f, 1.0f}, // its marker colour: green
                          .casts_shadow = false}};
    }
    const std::array particles{ParticleSprite{.position = {0.0f, 2.0f, 0.0f}, .size = 0.2f, .color = glm::vec4{1.0f}}};
    const Camera camera{.position = {0.0f, 0.0f, 5.0f}};
    constexpr std::uint32_t kFrames = 6;
    std::uint32_t drawn = 0;
    std::uint32_t captures = 0;
    std::uint32_t wrong_captures = 0;
    const bool can_capture = renderer.request_capture();
    const Middle expected = has.meshes && has.scene_copy ? Middle::Transparent : Middle::Scene;
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        if (i == kFrames / 2) {
            renderer.request_swapchain_rebuild();
        }
        (void)renderer.request_capture();
        auto frame = renderer.begin_frame(i);
        if (!frame) {
            break;
        }
        const float aspect = static_cast<float>(frame->extent.width) / static_cast<float>(frame->extent.height);
        renderer.set_frame_data(*frame, make_frame_data(camera, aspect, SunLight{}, 0.0f));
        if (has.shadows) {
            renderer.draw_shadows(*frame, draws);
        }
        if (has.reflections) {
            (void)renderer.capture_reflection_probe(*frame, draws, glm::vec3{0.0f, 3.0f, 0.0f});
        }
        if (has.occlusion) {
            renderer.draw_ambient_occlusion(*frame, draws);
        }
        renderer.begin_scene(*frame, glm::vec4{0.1f, 0.2f, 0.3f, 1.0f});
        if (has.sky) {
            renderer.draw_sky(*frame);
        }
        renderer.draw_meshes(*frame, draws);
        if (has.scene_copy) {
            renderer.capture_scene_color(*frame);
            renderer.draw_meshes(*frame, draws);
        }
        renderer.end_scene(*frame);
        renderer.draw_motion_vectors(*frame, draws);
        if (has.particles) {
            renderer.draw_particles(*frame, particles);
        }
        renderer.end_frame(*frame);
        if (renderer.failed()) {
            break;
        }
        ++drawn;
        if (const auto image = renderer.take_capture()) {
            ++captures;
            wrong_captures += middle_of(*image) != expected ? 1u : 0u;
        }
    }
    c.check(drawn == kFrames && (!can_capture || (captures > 0 && wrong_captures == 0)),
            std::format("{}: {} of {} frames drawn, {} of {} screenshots wrong", name, drawn, kFrames, wrong_captures,
                        captures));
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

    log::info("Self test: renderers without some features");
    test_features(gpu, window, "nothing optional",
                  {.meshes = false, .sky = false, .scene_copy = false, .particles = false}, c);
    test_features(gpu, window, "no meshes", {.meshes = false}, c);
    test_features(gpu, window, "no sky", {.sky = false}, c);
    test_features(gpu, window, "no shadows", {.shadows = false}, c);
    test_features(gpu, window, "no reflections", {.reflections = false}, c);
    test_features(gpu, window, "no occlusion", {.occlusion = false}, c);
    test_features(gpu, window, "no scene copies", {.scene_copy = false}, c);
    test_features(gpu, window, "no particles", {.particles = false}, c);

    if (c.failures() == 0) {
        log::info("Self test: presentation passed");
    } else {
        log::error("Self test: presentation: {} check(s) failed", c.failures());
    }
    return c.failures() == 0;
}

} // namespace kiln
