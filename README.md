# LearningGraphicsAPIs

A minimal, runnable side-by-side study of **Direct3D 12** and **Vulkan**: one shader, one picture.
Every topic is a pair of demos (`d3d12_<demo>` / `vulkan_<demo>`) built from the same HLSL and the same command line, so the two APIs can be read line for line.

## Demos

15 demo pairs (30 executables), both backends implemented. Reading order: [docs/learning-path.md](docs/learning-path.md).
Gate: `VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS` — full baseline in [docs/verification.md](docs/verification.md).

| Directory | Description |
| --- | --- |
| `source/min_triangle/` | Minimal triangle: root signature/pipeline layout → PSO → draw |
| `source/resource_binding/` | Resource binding: vertex buffer, per-frame constants, descriptor table/set |
| `source/depth_test/` | Depth test: rotating cube with depth buffer and MVP constants |
| `source/texture_sampling/` | Texture sampling: procedural texture, staging upload, SRV/image view, sampler |
| `source/instancing/` | Instancing: 125 cubes in one draw call |
| `source/render_to_texture/` | Render to texture: offscreen pass, then a fullscreen triangle presents it |
| `source/compute_shader/` | Compute shader: compute pass fills a texture, then it is sampled on screen |
| `source/blending_msaa/` | Blending + MSAA: opaque cube + semi-transparent quads, 4x resolve |
| `source/resize_swapchain_rebuild/` | Swap-chain resize: rebuild RTV/depth buffer or swap chain on resize |
| `source/compute_buffer_readback/` | Compute buffer readback: GPU computes, CPU reads back and verifies |
| `source/shadow_map/` | Shadow map: depth pass + 3x3 PCF sampling in the main pass |
| `source/gpu_timing/` | GPU timing: hardware timestamp queries, prints `[TIMING]` ms per frame |
| `source/deferred_mrt/` | Deferred MRT: G-buffer (albedo/normal/depth), then fullscreen lighting |
| `source/cubemap_skybox/` | Cubemap skybox: procedural cube map for sky and reflections |
| `source/resource_states/` | Resource state cycle: render target → sampled → copy → UAV → sampled → render target |

Shared code is in `source/common/` (window, log, shader loading, `DemoRunner.h` loop), shaders in `shaders/`, third-party libraries (GLFW, volk) in `ThirdParty/`, and notes in `docs/` (start with [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) and [verification.md](docs/verification.md)). See [ThirdPartyNotices.md](ThirdPartyNotices.md) for third-party licenses.

## Requirements

- Windows 10/11 x64, Visual Studio 2026 (MSVC v145 + Windows SDK), CMake 3.25+, Ninja
- Vulkan SDK 1.4.x with `VULKAN_SDK` set (the build uses its `dxc.exe`)
- A GPU driver supporting D3D12 and Vulkan 1.1+

Third-party libraries are vendored in `ThirdParty/`, so configuring and building **needs no network**.

## Build and run

```powershell
.\build.bat                    # Debug -> out/debug/bin/
.\build.bat release            # Release -> out/release/bin/
.\build.bat clean orion        # optional tag: isolated tree out/orion/debug for parallel builds

.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # exits after 120 frames
```

Every executable accepts `--frames N`, `--screenshot <file.ppm>`, `--self-test` and `--freeze-time <s>`. Press ESC or close the window to exit.

Verify: `pwsh scripts/verify.ps1` (optionally `-BuildTag <tag>`); repository checks: `pwsh scripts/ci-check.ps1 -Branch both`.

## Notes

- No `.sln` / `.vcxproj` is kept; edit `CMakeLists.txt` to change the build (Ninja generator, exports `compile_commands.json` for clice/clangd; Debug also copies it to the repo root).
- `glfw3.dll` must sit next to the executables (CMake copies it automatically).
- The window is fixed at 1280x720 except for `resize_swapchain_rebuild`.
- The version comes from `vcalc` (`vcalc list` / `vcalc write`), stored in `VERSION`.
- `out/` and the root `compile_commands.json` are build artifacts; do not commit them.

## License

MIT, see [LICENSE.txt](LICENSE.txt).