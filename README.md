# LearningGraphicsAPIs

A minimal, runnable side-by-side study of **Direct3D 12** and **Vulkan**: one shader, one picture.
Every topic is a pair of demos — `d3d12_<demo>` and `vulkan_<demo>` — that do the same thing from the
same HLSL and the same command line, so the two APIs can be read line for line. The set currently
covers the minimal triangle, resource binding, depth testing, texture sampling, instancing,
render-to-texture, a compute-shader pass, blending with MSAA, swap-chain resizing,
compute-buffer readback validation, shadow mapping, GPU frame timing with timestamp queries,
and a two-pass deferred G-buffer with multiple render targets, a procedural cube-map skybox with
environment reflections, and a resource-state cycle on one texture (render target → sampled → copy
source → UAV → sampled → render target) with an in-place compute tint step.

## Contents

Every demo below ships as a **pair** of executables — `d3d12_<demo>.exe` and `vulkan_<demo>.exe` —
built from the same HLSL shader and driven by the same command line. The order matches the reading
order in [docs/learning-path.md](docs/learning-path.md); that page also says which demos are still
in progress.

Current gate (as of the `resource_states` docs commit, measured 2026-12-29): `VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS` — 30 targets = 15 demo pairs × 2 backends, 13 pixel pairs, 3 checks (resize counted once per demo + the `compute_buffer_readback` negative control + the `gpu_timing` structural timing check); full baseline in [docs/verification.md](docs/verification.md).

| Directory | Docs page | Description |
| --- | --- | --- |
| `source/common/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | Platform-independent shared code (GLFW window, logging, HRESULT assertions, shader loading, command-line parsing, `DemoRunner.h` main loop, `CommonMath.h`/`Vertex.h`, `--screenshot`/`--self-test`/`--freeze-time`) + shared constants |
| `source/common/d3d12/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | D3D12 foundation: debug layer, device, command queue, swap chain, RTVs, frame slots and synchronization |
| `source/common/vulkan/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | Vulkan foundation: instance, validation layers, surface, device, swap chain, render pass, command buffers, synchronization |
| `source/min_triangle/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | Minimal triangle: `TriangleDemo.h` + a thin `main.cpp` each under `d3d12/` and `vulkan/` (root signature/pipeline layout -> PSO -> draw; the shared loop is in `common/DemoRunner.h`) — **D3D12 + Vulkan** |
| `source/resource_binding/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | Resource binding: vertex buffer + per-frame constants + descriptor table/descriptor set; `ResourceBindingDemo.h` owns the pipeline, `main.cpp` is a thin entry point, `ShaderBinding.*` owns the resources — **D3D12 + Vulkan** |
| `source/depth_test/` | [depth_test.md](docs/depth_test.md) | Depth test: rotating 3D cube with a D32_FLOAT depth buffer, back-face culling and MVP constants — **D3D12 + Vulkan** |
| `source/texture_sampling/` | [texture_sampling.md](docs/texture_sampling.md) | Texture sampling: rotating textured cube with a procedural 64x64 RGBA8 texture, staging upload, SRV/image view and a LINEAR+WRAP sampler — **D3D12 + Vulkan** |
| `source/instancing/` | [instancing.md](docs/instancing.md) | Instancing: 5x5x5 grid of 125 cubes in ONE `DrawIndexedInstanced(36, 125)` / `vkCmdDrawIndexed(36, 125)` call; per-instance float4x4 model + colour in an 80-byte-step instance buffer bound as input slot 1, with one shared RotateY matrix per frame — **D3D12 + Vulkan** |
| `source/render_to_texture/` | [render_to_texture.md](docs/render_to_texture.md) | Render-to-texture: pass 1 draws the cube into an offscreen RGBA8_UNORM texture with its own D32_FLOAT depth, pass 2 presents it with a `SV_VertexID` fullscreen triangle sampling the offscreen SRV (render-target -> shader-resource -> render-target barriers / `initialLayout`-`finalLayout`) — **D3D12 + Vulkan** |
| `source/compute_shader/` | [compute_shader.md](docs/compute_shader.md) | Compute shader: `compute_plasma.hlsl` (`[numthreads(8,8,1)]`, `Dispatch` / `vkCmdDispatch` 160x90x1) fills an RGBA8_UNORM UAV/storage-image with animated plasma + coordinate rulers, then the unmodified `render_to_texture_present.hlsl` samples it as an SRV (UAV -> shader-resource -> UAV barriers) — **D3D12 + Vulkan** |
| `source/blending_msaa/` | [blending_msaa.md](docs/blending_msaa.md) | Blending + MSAA: opaque rotating cube (blend OFF, depth write ALL) then 5 semi-transparent view-aligned quads drawn far->near (SRC_ALPHA/INV_SRC_ALPHA + ADD, depth write ZERO, shared `blending_msaa.hlsl`), all rendered into 4x MSAA RGBA8_UNORM + D32_FLOAT targets and resolved to the single-sampled back buffer (ResolveSubresource with explicit barriers; Vulkan: `vkCmdResolveImage` after a multisampled render pass) — **D3D12 + Vulkan** |
| `source/resize_swapchain_rebuild/` | [resize_swapchain_rebuild.md](docs/resize_swapchain_rebuild.md) | Swap-chain resize: resizable window (`WM_ENTERSIZEMOVE` defers, `WM_SIZE` remembers, `WM_EXITSIZEMOVE` commits once; minimized 0x0 skipped); D3D12 `Resize()` waits for the GPU, releases RTVs + back buffers, calls `ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)`, rebuilds RTVs and the D32_FLOAT depth/DSV, then updates viewport/scissor/projection; PSO, root signature and shaders are reused from `depth_test.hlsl` unchanged. Vulkan `Resize()`/`RebuildSwapChain` waits (`vkDeviceWaitIdle`), recreates the `VkSwapchainKHR` with `oldSwapchain` handover, rebuilds image views, framebuffers, per-image semaphores and the D32_SFLOAT depth target, uses dynamic viewport/scissor and reuses the `VkRenderPass`, pipeline, pipeline layout and vertex/index buffers; OUT_OF_DATE/SUBOPTIMAL go through the same rebuild core. `--resize-test` scripts 1280x720 -> 960x540 -> 1600x900 -> 1280x720 (10 frames each) with per-size back-buffer capture/self-test; `--resize-out-dir <dir>` saves one PPM per size — **D3D12 + Vulkan** |
| `source/compute_buffer_readback/` | [compute_buffer_readback.md](docs/compute_buffer_readback.md) | Compute buffer readback: deterministic 1024 x float4 input in an UPLOAD StructuredBuffer -> compute shader (`compute_readback.hlsl`, `[numthreads(64,1,1)]`, 8 elements/thread, `Dispatch(2,1,1)`, `out = in * 2 + float4(1,2,3,4)`) -> DEFAULT UAV StructuredBuffer -> UAV barrier + `CopyBufferRegion` to READBACK heap -> fence wait -> Map/Unmap -> CPU compares all 1024 elements against `common::ComputeReadbackExpected()` with tolerance 0; Vulkan does the same with a host-visible coherent input storage buffer, a device-local output storage buffer, 16-byte compute push constants, `vkCmdDispatch(2,1,1)`, a `VkBufferMemoryBarrier` `SHADER_WRITE` -> `TRANSFER_READ`, `vkCmdCopyBuffer` into host-visible coherent staging, `vkWaitForFences` -> `vkMapMemory` -> compare; `--expect-failure` drops +1 on the last element's X and must exit non-zero (negative control); present pass draws the output buffer as 32x32 colour blocks — **D3D12 + Vulkan** |
| `source/shadow_map/` | [shadow_map.md](docs/shadow_map.md) | Shadow map: pass 1 renders depth from a fixed directional light (orthographic `LookAt` x `Orthographic`, `lightViewProj * world`) into a 1024x1024 `D32_FLOAT` shadow map cleared to 1.0 with no colour target (VS-only PSO / vertex-stage-only pipeline); pass 2 draws the camera view of ground + rotating cube + pillar + low box, maps each fragment's light clip position to `uv`/`refDepth`, subtracts `kShadowBias + kShadowSlopeBias * slope` and runs a fixed 3x3 PCF of `SampleCmpLevelZero` taps against a `LESS_EQUAL` + point + clamp comparison sampler (D3D12 static sampler `s0` / Vulkan `VkSampler compareEnable = VK_TRUE`); 4 indexed draws per pass, shared 192-byte `b0` `{viewProj, lightViewProj, world}`; shadow map transitions `DEPTH_WRITE <-> PIXEL_SHADER_RESOURCE` / `DEPTH_STENCIL_ATTACHMENT_OPTIMAL <-> SHADER_READ_ONLY_OPTIMAL` — **D3D12 + Vulkan** |
| `source/gpu_timing/` | [gpu_timing.md](docs/gpu_timing.md) | GPU timing: reuses `depth_test`'s rotating cube unchanged (`REUSE_SHADER_SET depth_test`, no new HLSL); two hardware timestamp queries per frame — D3D12 `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` heap + `EndQuery(D3D12_QUERY_TYPE_TIMESTAMP, 0/1)` + `ResolveQueryData(0, 2)` into a 16-byte READBACK buffer → `WaitForGpu` → `Map` → `ms = (end - begin) * 1000.0 / GetTimestampFrequency`; Vulkan `VkQueryPool(VK_QUERY_TYPE_TIMESTAMP, 2)` + `vkCmdResetQueryPool` + `vkCmdWriteTimestamp(TOP_OF_PIPE/BOTTOM_OF_PIPE)` → `WaitIdle` → `vkGetQueryPoolResults` (64-bit, masked to `timestampValidBits`) → `ms = ticks * timestampPeriod * 1e-6`; prints one bare `[TIMING] frame=<N> ms=<0.0000>` line per rendered frame (0-based) plus a `summary` / `min` / `max` line, exit 1 on a non-positive or non-finite frame time — **D3D12 + Vulkan** |
| `source/deferred_mrt/` | [deferred_mrt.md](docs/deferred_mrt.md) | Deferred G-buffer with multiple render targets: pass 1 draws the `depth_test` cube once into two color targets — albedo `R8G8B8A8_UNORM` (`SV_Target0`) and world normal encoded `n*0.5+0.5` in `R16G16B16A16_FLOAT` (`SV_Target1`, reconstructed per fragment from the cube-local position) — plus a `D32_FLOAT` depth buffer that is kept (`storeOp = STORE`); D3D12 `OMSetRenderTargets(2, ...)` + one `ResourceBarrier(3, ...)` batch (`RENDER_TARGET`/`DEPTH_WRITE` → `PIXEL_SHADER_RESOURCE`), static POINT+CLAMP sampler `s0`, `R32_FLOAT` SRV over the `D32_FLOAT` depth; Vulkan G-buffer `VkRenderPass` with 2 color attachments + depth, two views per image (attachment + sampled), explicit `VkImageMemoryBarrier`s to/from `SHADER_READ_ONLY_OPTIMAL` (color and `DEPTH` aspect), `D32_SFLOAT` depth view as `SAMPLED_IMAGE`; pass 2 is a fullscreen triangle that samples albedo + normal + depth (`deferred_mrt_lighting.hlsl`): left half = lit `N.L`, right half = linearized-depth ramp; the three G-buffer images are transitioned back to attachment layouts after pass 2 — **D3D12 + Vulkan** |
| `source/cubemap_skybox/` | [cubemap_skybox.md](docs/cubemap_skybox.md) | Cubemap skybox + environment reflection: procedural 6 x 64x64 RGBA8 cube map (`CubemapSkyboxData.h`, faces `+X,-X,+Y,-Y,+Z,-Z`, rows top-first, 98304-byte staging upload) sampled twice per frame — pass 1 fullscreen `SV_VertexID` sky with depth OFF samples with the camera ray, pass 2 the rotating cube (`POSITION` + `NORMAL`, depth LESS + write, back-face culling) samples `reflect(-V, N)`; `LINEAR` + `CLAMP` sampler; D3D12 `Texture2D DepthOrArraySize=6` + `D3D12_SRV_DIMENSION_TEXTURECUBE`, Vulkan `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` `arrayLayers=6` + `VK_IMAGE_VIEW_TYPE_CUBE`; 64-byte sky / 128-byte object constants (`b0` root constants / push constants); cross-backend diff 4 px ±1 LSB (`maxDelta 1`, 0.000% beyond tolerance) — **D3D12 + Vulkan** |
| `source/resource_states/` | [resource_states.md](docs/resource_states.md) | Resource states / layouts: one offscreen `R8G8B8A8_UNORM` texture walks the full state cycle every frame — scene pass renders the `depth_test` cube into it + `D32` depth → `RENDER_TARGET → PIXEL_SHADER_RESOURCE` / `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL` → display 1 samples it (`1 - rgb` to the back buffer) → `PIXEL_SHADER_RESOURCE → COPY_SOURCE` / `SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL` → `CopyTextureRegion` / `vkCmdCopyImage` into `copyTarget` (stays `COPY_DEST` / `TRANSFER_DST_OPTIMAL`, never transitioned) → `COPY_SOURCE → UNORDERED_ACCESS` / `TRANSFER_SRC_OPTIMAL → GENERAL` → compute shader (`resource_states_compute.hlsl`, 8x8 groups, `Dispatch` / `vkCmdDispatch(160, 90, 1)`) tints it in place `rgb * 0.8 + (0.10, 0.04, 0)` through `u0` (UAV / storage image, `set 0 binding 0`) + UAV barrier / memory barrier (not a `[STATE]` line) → `UNORDERED_ACCESS → PIXEL_SHADER_RESOURCE` / `GENERAL → SHADER_READ_ONLY_OPTIMAL` → display 2 samples it again → `PIXEL_SHADER_RESOURCE → RENDER_TARGET` / `SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL`; five `[STATE] offscreen: <from> -> <to>` lines per frame (D3D12 state names ↔ Vulkan layout names); fresh pixel pair: `0.000%` beyond tolerance, `MaxDelta 0` — frozen screenshot byte-identical (SHA-256 `FC78FF17…97BF79`) — **D3D12 + Vulkan** |
| `shaders/` | each demo page | HLSL sources built with `dxc` twice: `triangle.hlsl`, `resource_binding.hlsl`, `depth_test.hlsl`, `texture_sampling.hlsl`, `instancing.hlsl`, `render_to_texture_scene.hlsl` + `render_to_texture_present.hlsl`, `compute_plasma.hlsl`, `blending_msaa.hlsl`, `compute_readback.hlsl` + `compute_readback_present.hlsl`, `shadow_map.hlsl` + `shadow_map_depth.hlsl`, `deferred_mrt_gbuffer.hlsl` + `deferred_mrt_lighting.hlsl`, `cubemap_skybox.hlsl` + `cubemap_skybox_sky.hlsl`, `resource_states_scene.hlsl` + `resource_states_display.hlsl` + `resource_states_compute.hlsl` (DXIL for D3D12, SPIR-V for Vulkan); `resize_swapchain_rebuild` and `gpu_timing` reuse `depth_test.hlsl` |
| `ThirdParty/` | — | Local third-party libraries (prebuilt GLFW binaries + volk sources), each with its own LICENSE |
| `VERSION` | — | Version number computed by `vcalc` from git history, read at CMake configure time |
| `docs/` | [verification.md](docs/verification.md) | Design notes, how the two APIs map to each other, per-demo pages, and the regression/pixel-gate results |

For more details see [docs/graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md);
for third-party components and licenses see [ThirdPartyNotices.md](ThirdPartyNotices.md).

## Requirements

- Windows 10/11 x64
- Visual Studio 2026 (with MSVC v145 and the Windows SDK)
- Vulkan SDK 1.4.x with the `VULKAN_SDK` environment variable set (the build uses its `dxc.exe`)
- CMake 3.25+
- Ninja (ships with the VS installation; `build.bat` locates it automatically)
- A GPU driver supporting D3D12 and Vulkan 1.1+

The third-party libraries (GLFW, volk) are already in `ThirdParty/`, so configuring and building
**never needs network access**:

| Component | Form | Path |
| --- | --- | --- |
| GLFW 3.5.1 | Official prebuilt binaries (`glfw3.dll` + `glfw3dll.lib` + headers) | `ThirdParty/GLFW/` |
| volk 1.4.363 | Sources (`volk.c` / `volk.h`), built as a static library of this project | `ThirdParty/volk/` |

`glfw3.dll` is copied next to the executables after every build, so you can double-click them to run.

## Building

The easiest way is `build.bat` in the repository root (locates VS, calls vcvars64, builds Debug by default):

```powershell
.\build.bat                    # Debug
.\build.bat release            # Release
.\build.bat clean              # wipe out/debug and rebuild from scratch (Debug by default)
.\build.bat clean release
.\build.bat clean orion        # isolated tree: out/orion/debug
.\build.bat release orion      # out/orion/release
```

`clean` removes only the configuration being built, never all of `out/`. The optional tag gives each
person/build job its own tree (see Outputs below), which is what makes parallel builds safe.

Equivalent manual commands (run from an **x64 Developer Command Prompt**, or use `build.bat`):

```powershell
cmake --preset debug           # configure Debug; output goes to out/debug/
cmake --build --preset debug

cmake --preset release         # configure Release; output goes to out/release/
cmake --build --preset release
```

The generator is **Ninja** (not MSBuild). That is how `compile_commands.json` can be exported,
and each source file has only one Debug entry, so the language server never picks up Release
compile options. Debug and Release are two separate directories and never overwrite each other's
cache. All build output stays under `out/`, keeping the repository root clean.

Outputs:

```
out/debug/bin/d3d12_<demo>.exe                 # Debug
out/debug/bin/vulkan_<demo>.exe
out/release/bin/...                            # same names for Release
out/<tag>/debug/bin/...                        # tagged build, see below
```

`<demo>` is every demo in the Contents table — 30 executables today (15 pairs: every demo including `resource_states` now ships on both backends; the dated gate baseline above records the 30-target run at the `resource_states` docs commit, measured 2026-12-29). A tagged build keeps
its own tree (`build.bat clean orion` -> `out/orion/debug`), so two people can build at the same time
without deleting each other's binaries; `pwsh scripts/verify.ps1 -BuildTag orion` uses the same tree.
The default `out/debug` is unchanged.

## Running

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe

.\out\debug\bin\d3d12_depth_test.exe                 # depth test, D3D12
.\out\debug\bin\vulkan_depth_test.exe                # depth test, Vulkan
.\out\debug\bin\d3d12_compute_shader.exe             # compute pass, D3D12
.\out\debug\bin\vulkan_compute_shader.exe            # compute pass, Vulkan

.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # exits automatically after 120 frames, handy for scripted verification
```

Every executable accepts `--frames N`; `--screenshot <file.ppm>` writes the last frame,
`--self-test` fails when the frame is just the clear colour, and `--freeze-time <s>` pins the
animation to a fixed phase so two backends can be compared pixel by pixel.

Press ESC or close the window to exit.

## Version number

The version is not written by hand; `vcalc` derives it from git history: the oldest commit is
`0.0.0.0`, and every later commit bumps one digit according to its own change type
(`breaking` / `api` / `fix` / `chore`). The answers live in `.git/vcalc/`; only the `VERSION`
file is committed.

```powershell
vcalc list        # show the version computed for every commit (asks for each change type the first time)
vcalc write       # write the latest version into ./VERSION
```

`CMakeLists.txt` reads `VERSION` and passes it to `project()`, printing `-- Project version: x.y.z.w`
at configure time.

## Language server (clice / clangd)

`CMAKE_EXPORT_COMPILE_COMMANDS=ON` produces `out/debug/compile_commands.json`. Because the build
tree is not in the `build/` location clangd looks in by default, the Debug build also **copies one
copy to the repository root**, so the editor finds it as soon as you open the project, with no
path configuration needed:

```
E:\git_project\LearningGraphicsAPIs\compile_commands.json
```

You can also point at the original in the build directory:
`E:\git_project\LearningGraphicsAPIs\out\debug\compile_commands.json`.
Release builds never overwrite the copy at the root (it is only produced by Debug), so `_DEBUG`
blocks do not turn gray in the editor.

To step through the code in VS, open the repository root with "Open Folder" (VS reads
`CMakePresets.json`); no `.sln` is needed.

## Notes

- The repository **does not keep any VS project files** (`.sln` / `.vcxproj` are generated
  artifacts and are already excluded in `.gitignore`). To change the configuration, edit
  `CMakeLists.txt`.
- GLFW is used as a DLL: `glfw3.dll` must sit next to the executable (CMake copies it automatically).
  The official binaries come in only one CRT flavor (`/MD`); linking the static library from a
  Debug configuration triggers `LNK4098`, hence the DLL.
- The window is fixed at 1280x720 and not resizable for every demo except
  `resize_swapchain_rebuild`, whose window is resizable and rebuilds its size-dependent targets:
  on D3D12 the swap chain (via `ResizeBuffers`), RTVs and depth target (PSO, root signature and
  shaders stay alive); on Vulkan the `VkSwapchainKHR` (via `oldSwapchain` handover), image views,
  framebuffers and `D32_SFLOAT` depth image (`VkRenderPass`, pipeline, pipeline layout and
  vertex/index buffers stay alive).
- `compile_commands.json` is produced by the Ninja / Makefile generators; the Visual Studio
  generator does **not** support it, so do not reconfigure with `-G "Visual Studio ..."` or it will
  stop being updated.
- `out/` and the `compile_commands.json` at the root are build artifacts, already excluded in
  `.gitignore`; do not commit them.

## License

MIT, see [LICENSE.txt](LICENSE.txt).
