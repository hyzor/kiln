# Kiln — Plan

**Goal** (user, 2027-01-02): a modern, cross-platform engine, fast and with a low footprint, with advanced rendering techniques. It is driven by procedurally
generated visual demos, and [Taw](https://github.com/hyzor/taw) is a first-class game on it. A program takes only the parts it wants, down to pure rendering.

> **Live document.** Status markers: ✅ done · 🚧 in progress · ⏳ planned. Decisions and findings are in [HANDBOOK.md](HANDBOOK.md), measurements in
> [PERF.md](PERF.md). What was done before 2027-01-02 is in [Taw's plan history](https://github.com/hyzor/taw/blob/main/docs/plan-history.md).

**Now:** first Taw has to switch to the submodule (its plan, step 23.2d); then step 1, the render graph.

## Approach
- **A small render graph:** a pass names the images and buffers it reads and writes; the graph places the barriers, shares memory between short-lived
  images and times each pass. Built once and again on resize or a settings change, so a frame allocates nothing. The existing passes move onto it, and a
  program adds its own. Without it every new technique adds barriers by hand to `renderer.cpp`.
- **Passes are optional:** one that isn't asked for creates no pipeline, image or shader file.
- **Techniques come when a demo needs them,** each with its GPU cost in PERF.md and a switch. Ray tracing stays optional: Kiln must run without it.

## Steps
- 1 ⏳ **The render graph,** with the existing passes on it. *Done when* Taw's benchmark views look the same, its GPU times are within the noise, and
  there are no validation messages or allocations per frame.
- 2 ⏳ **Passes of a program's own, and optional passes.** Fullscreen and compute passes, and shaders reloaded when saved (development builds only).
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

**Where the demos live:** in `demos/`, so an engine change and the demo that needs it are one PR.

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
