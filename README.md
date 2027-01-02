<p align="center">
  <img src="docs/kiln-logo.jpg" alt="Kiln" width="640">
</p>

# Kiln

A small engine for games and visual demos, in C++23 on Vulkan 1.3, for Linux and Windows.

Kiln grows with visual demos made in this repository ([plan](docs/PLAN.md)). The first game on it is [Taw](https://github.com/hyzor/taw), where it was
developed until January 2027.

**Status:** early. There are no releases, and the API changes without notice: pin a commit.

## What it has

| Module | Contents |
|---|---|
| `render` | Forward renderer: physically based materials, image-based lighting, sun shadows, glass spheres with caustics, a reflection probe, ambient occlusion, temporal anti-aliasing, particles |
| `physics` | Rigid bodies on Jolt Physics |
| `ui`, `debug_ui` | Text, plates and pictures for the player; Dear ImGui for debug panels |
| `audio`, `platform` | Sound; window, keyboard, mouse, controllers and files, on SDL3 |
| `procgen`, `scene` | Generated meshes; entities and transforms |
| `core` | Fixed-tick game loop, logging, frame statistics, allocation tracking |

## Building

You need clang 23 or GCC 16 (on Windows clang-cl 23), CMake 4 and Ninja, `glslc` (shaderc), the Vulkan validation layers for
debug builds, and a GPU with Vulkan 1.3 and `VK_KHR_push_descriptor`. CMake downloads the other libraries.

```sh
cmake --workflow --preset debug      # Windows: windows-debug
ctest --preset debug                 # the self tests and a short run of the example
./build/debug/falling-boxes
```

## Making a game with it

Start from [`examples/falling_boxes`](examples/falling_boxes/main.cpp): a window, physics, a lit scene and some text in one
file. With Kiln in a folder `kiln/` of your project, for example as a git submodule:

```cmake
cmake_minimum_required(VERSION 4.0)
project(my_game LANGUAGES C CXX)

include(kiln/cmake/KilnOptions.cmake) # first: compiler, linker and sanitizer settings for every target
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}) # programs find their shaders next to them
add_subdirectory(kiln)

add_executable(my-game main.cpp)
target_link_libraries(my-game PRIVATE kiln::kiln)
kiln_configure_executable(my-game)
```

`kiln::kiln` is every part. To take less, link the parts you use and turn the others off before `add_subdirectory(kiln)`, so their
libraries aren't downloaded:

| Target | Contents | Option (on by default) |
|---|---|---|
| `kiln::core` | `core`, `platform` | always built |
| `kiln::render` | `render`, `procgen`, `scene` | always built |
| `kiln::physics` | `physics` | `KILN_PHYSICS` |
| `kiln::audio` | `audio` | `KILN_AUDIO` |
| `kiln::ui` | `ui` | `KILN_UI` |
| `kiln::debug_ui` | `debug_ui` | `KILN_DEBUG_UI` |

[`examples/minimal`](examples/minimal/main.cpp) draws with `kiln::render` alone; `cmake --workflow --preset minimal` builds just that.

The example loads `fonts/Roboto-Medium.ttf` from beside the program; [`examples/CMakeLists.txt`](examples/CMakeLists.txt) shows how to
copy a font there.

`kiln_add_shaders()` ([`cmake/KilnShaders.cmake`](cmake/KilnShaders.cmake)) compiles your own GLSL, and
`kiln_add_run_test()` ([`cmake/KilnTesting.cmake`](cmake/KilnTesting.cmake)) checks a run for errors and leaks.

Decisions and findings are in the [handbook](docs/HANDBOOK.md). Comments that cite entries like A-048 or F-052 mean
[Taw's](https://github.com/hyzor/taw/blob/main/docs/HANDBOOK.md), from before Kiln had its own.

## Working on Kiln

[AGENTS.md](AGENTS.md) has the rules, for people and agents alike. `tools/verify.sh` (Windows: `tools\verify.ps1`) runs the builds, clang-tidy and the tests; AGENTS.md
lists what else a change needs.

## Licence

[MIT](LICENSE).
