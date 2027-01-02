# Kiln — Plan

**Goal** (user, 2027-01-02): a modern, cross-platform engine, fast and with a low footprint, with advanced rendering techniques. It is driven by procedurally
generated visual demos, and [Taw](https://github.com/hyzor/taw) is a first-class game on it. A program takes only the parts it wants, down to pure rendering.

> **Live document.** Status markers: ✅ done · 🚧 in progress · ⏳ planned. Decisions and findings are in [HANDBOOK.md](HANDBOOK.md), measurements in
> [PERF.md](PERF.md). What was done before 2027-01-02 is in [Taw's plan history](https://github.com/hyzor/taw/blob/main/docs/plan-history.md).

**Now:** step 2, passes of a program's own and optional passes (plan below, approved 2027-01-02): 2.1 is done, 2.2 is next. Step 1, the render graph, is done.

## Approach
- **A small render graph:** a pass names the images it uses while it is recorded; the graph places the barriers and times each pass. Its images are
  registered once and its storage is fixed, so a frame allocates nothing. The existing passes move onto it, and a program adds its own (step 2). Without it
  every new technique adds barriers by hand to `renderer.cpp`.
- **Passes are optional:** one that isn't asked for creates no pipeline, image or shader file.
- **Techniques come when a demo needs them,** each with its GPU cost in PERF.md and a switch. Ray tracing stays optional: Kiln must run without it.

## Steps
- 1 ✅ done (2027-01-02) **The render graph,** with the existing passes on it (plan below). *Done when* Taw's benchmark views look the same, its GPU times are within the noise, and
  there are no validation messages or allocations per frame.
- 2 🚧 **Passes of a program's own, and optional passes.** Fullscreen and compute passes, and shaders reloaded when saved (development builds only).
  *Done when* `minimal` draws a raymarched scene that hides and is hidden by a mesh, and creates none of the unused passes.
- 3 ⏳ **The first demos: single scenes,** each one place with a fixed or slowly circling camera (user, 2027-01-02). The first is a raymarched landscape with
  fog, and brings bloom. Each later scene adds one or two techniques, order open: volumetric light and clouds; depth of field; GPU particles in the
  millions; meshes generated on the GPU, drawn indirectly; global illumination; ray-traced shadows and reflections.
  *Done when* the user likes the first scene and it runs at 60 fps at 1080p on the laptop.
- 4 ⏳ **A scripted camera and a timeline:** camera paths, cuts and values over time, motion blur, and a fixed-step mode that writes frames for video.
  *Done when* a demo plays from start to end and every run draws the same frames.
- 5 ⏳ **Skeletal animation:** joints, poses blended and made in code (walk cycles, inverse kinematics), skinned on the GPU, with motion vectors for TAA.
  *Done when* a generated creature walks through a scene.
- 6 ⏳ **Physics in the demos,** on `kiln::physics`: many bodies drawn instanced, then ragdolls on step 5's skeletons.

### Step 1 in detail: the render graph
**Before this step** seven files in `src/render/` each had their own barrier helper, and every barrier spelled out what came before it. That knowledge was spread
out: the particle pass had to know whether the resolve ran to name the depth image's layout, and a new pass meant re-checking its neighbours.

**Approach:**
- **The graph knows each image's state** (layout, last write, reads since), and keeps it from frame to frame. A pass says what it does with an image:
  `ColorTarget`, `DepthTarget`, `DepthTest`, `Sampled`, `CopyFrom`, `CopyTo`, `Present`, and whether the old contents can go. One table turns a use into layout,
  stages and access, and the graph records one barrier command before the pass.
- **Worked out while recording, not ahead of time.** The probe, the scene copy, motion vectors, particles and screenshots only run in some frames, so barriers
  fixed in advance would need a version for each combination. Looking up a few images per pass costs next to nothing and can't go stale.
- **The renderer's calls stay as they are** (`draw_shadows()`, `begin_scene()`, ...), each now running its passes through the graph, so Taw only moves its pin.
  Turned down: callbacks for every pass. That would rewrite how Taw draws, to gain reordering that nothing needs yet.
- **Timing belongs to the graph,** which replaces the numbered timestamps and the "this pass didn't run" bookkeeping. The eight names stay, so that Taw's
  benchmark and the older rows in PERF.md remain comparable.
- **Frames in flight and the two history images** need nothing special: an image's state outlives the frame, and the history swap picks which image a pass names.

**Left by hand:** barriers outside a frame (uploads, the environment, creation), and the probe's cubes. Their barriers work face by face and mip by mip within
a capture, and outside one they are only ever sampled, so the graph doesn't know them.

**Not in this step:**
- **Sharing memory between images.** At 1080p the screen-size images take about 115 MB, and only the 2 MB half-size occlusion image could share with
  another. It comes with the first technique that needs several short-lived images (bloom, step 3). Not creating the images of unused passes (step 2) saves far more: about 63 MB
  without TAA.
- Reordering passes, a second GPU queue, and passes of a program's own (step 2).

**Steps,** each leaving everything working:
- 1.1 ✅ done (2027-01-02) **The graph and its tests.** `render_graph.hpp/.cpp`. Working out the barriers is a function without a GPU, so its tests compare them directly: write
  then read, read then write, two reads in a row (no second barrier), discarded contents, a skipped pass, the next frame, swapped history. Reading an image nobody wrote is an assertion.
- 1.2 ✅ done (2027-01-02) **The passes after the scene:** resolve, motion vectors, particles, tonemap, overlays, screenshots, present. The first PR: 1.1 and 1.2.
- 1.3 ✅ done (2027-01-02) **The passes up to the scene:** shadows, occlusion, what a probe capture reads, the opaque scene, its copy and the transparent pass. Their barrier
  helpers are gone. The second PR.
- 1.4 ✅ done (2027-01-02) **Taw moves its pin** (hyzor/taw#208): the same views, and GPU times within the noise (PERF.md).

**Checks,** besides the verify wrapper (synchronization validation is on in Debug):
- Each of Taw's benchmark views, old against new, differs no more than two runs of the same build do; several runs of each, as the views vary.
- GPU times, old and new run in turns on the laptop: total within 2 %. CPU time for recording a frame doesn't grow measurably, and a frame still allocates nothing.
- Resizing, minimizing, TAA off, no occlusion, no particles, and screenshots with and without overlays, each run once.
- `minimal`'s size goes in PERF.md.

**Risks:** a barrier that is too weak can look right on one GPU, so the tests compare exact barriers, and lavapipe and the laptop's GPU both run with synchronization
validation. One that is too strong only shows as time, hence the 2 % limit. The tests that call passes directly (motion vectors, resolve, shadows, occlusion,
scene copy) have to go through the graph too.

**Where the demos live:** in `demos/`, so an engine change and the demo that needs it are one PR.

### Step 2 in detail: a program's own passes, and optional passes
**Now** the renderer creates everything it knows at startup: shadow maps, environment, reflection probe, occlusion, scene copies, particles. `minimal` pays for
all of them to draw a box. And a program can only add materials on meshes: a raymarched landscape or a bloom pass would have to be written into `renderer.cpp`.

**Approach:**
- **Features are chosen at creation:** `RendererDesc::features`, a switch each for meshes (with their lighting environment), the sky, sun shadows, reflections, occlusion,
  scene copies and particles. All are on by default, so Taw and the examples keep working unchanged. One that is off creates no pipeline and loads no shader; its
  images aren't created, except a 1x1 stand-in where a shader needs something bound. Calling its function is an assertion, and does nothing in Release.
  Turned down: creating a feature on its first use, which would stall in the middle of a demo.
- **A program's pass is an object it owns:** `FullscreenPass` (a fragment shader) or `ComputePass`, each made from a shader name, the images it reads and writes,
  and the size of its push constants. The renderer records it where the program calls it, through the graph, and it is timed under its own name.
- **Two places for a fullscreen pass.** *In the scene*, between `begin_scene()` and `end_scene()`: it writes HDR color and depth, so raymarched shapes and meshes hide
  each other, and the sky and TAA (for a moving camera) work with them. *After the scene*: it reads the scene and writes an image of the program's.
- **Images of a program's own,** in the graph: a fixed size, or a fraction of the screen and then recreated with it. New uses in the graph for compute: `StorageRead`
  and `StorageWrite`, and sampling in a compute shader.
- **Shaders reload when saved,** in development builds only (`KILN_SHADER_RELOAD`, on in the `debug` and `release` presets, off in `minimal`). The program notices the saved
  file, has CMake rebuild the shaders in the background and swaps the pipeline between frames. A shader that doesn't compile is logged, and the old one stays.
  Turned down: a shader compiler inside the program, a large dependency for something only developers use.

**Not in this step:** bloom and fog (step 3, built with this), shadows or reflections *of* raymarched shapes, motion vectors for raymarched things that move by
themselves, and reloading the engine's own shaders.

**Steps,** each leaving everything working:
- 2.1 ✅ done (2027-01-02) **Optional features.** A feature whose needs are off is off too. Tested all off and one off at a time; the numbers are in PERF.md: without
  any, the renderer has one pipeline and 11.4 MiB at 1280x720, against 13 and 88.5 MiB.
- 2.2 ⏳ **Fullscreen passes and a program's images.** `minimal` becomes a raymarched scene with the turning box in it. A test draws a raymarched sphere halfway into a box
  and checks which one shows, pixel by pixel. 2.1 and 2.2: two PRs.
- 2.3 ⏳ **Shaders reload when saved.** Tested with a good and a broken shader. Before compute, as the first demo needs it more (user, 2027-01-02).
- 2.4 ⏳ **Compute passes,** with a test that writes an image in compute and reads it in a fullscreen pass. 2.3 and 2.4: one PR each.

**Checks,** besides the verify wrapper: Taw's views and GPU times don't change, as in step 1; no allocations per frame with a program's passes in it.

**Risks:** each feature that can be off doubles the combinations, so only all on, all off and one off at a time are tested. Starting a build from the program is platform
code: it goes through SDL's process functions in `src/platform/`, and has to be tried on Windows too.

**What decides in the demos:** visual fidelity first, within a budget each demo states before it is built (frame time on the laptop, program size); both
are measured and go in PERF.md.

**Not in it:** an editor, a scripting language (camera scripts are C++ data), a scene file format, networking, other graphics APIs, and asset import (glTF):
models and animations are generated, which keeps programs small. Reconsider import if generated characters don't look good enough (step 5).

**Risks:** step 1 touches every pass Taw draws, so Taw's benchmark views are compared before and after it. Each technique costs upkeep; one no demo uses is removed.

## Toolchain (checked 2026-12-10)

All current: GCC 16.2, clang/lld 23.1, CMake 4.5, Ninja 1.13, shaderc/glslc 2026.4, SPIRV-Tools 1.4.363,
Vulkan loader/headers/validation layers 1.4.363, Mesa RADV 26.3, SDL3 3.4.22, gdb 18.1, RenderDoc 1.46, ccache 4.14.

On Windows (checked 2026-12-13): clang-cl/lld-link/clang-tidy 23.1.7 (LLVM), Ninja 1.13.2, CMake 4.4.4,
Vulkan SDK 1.4.363.0 (glslc shaderc 2026.4, validation layers 1.4.363), Visual Studio 2026 with MSVC
14.52.37025 STL and Windows SDK (for clang-cl), Git + GitHub CLI 2.106. The LLVM installer does not add
`C:\Program Files\LLVM\bin` to `PATH`; the Vulkan SDK installer sets `VULKAN_SDK` (machine).
