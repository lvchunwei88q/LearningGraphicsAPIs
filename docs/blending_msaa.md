# `blending_msaa` — alpha blending and 4x MSAA, D3D12 vs Vulkan

Targets: `d3d12_blending_msaa`, `vulkan_blending_msaa` — shaders: `shaders/blending_msaa.hlsl` (one shader pair for both passes), `shaders/render_to_texture_present.hlsl` (Vulkan present pass only) — sources: `source/blending_msaa/d3d12/`, `source/blending_msaa/vulkan/`.

## Overview

This demo is the first one where the two backends reach the same picture through **different multipass pipelines**. It draws an opaque rotating cube, then five semi-transparent quads blended over it far -> near, into a **4x MSAA** color + depth target pair, and finally turns the 4 samples per pixel into the single-sampled swap chain image ("resolve").

- **D3D12** creates two `SampleDesc{4,0}` committed resources, binds `TEXTURE2DMS` RTV/DSV views, records both draws in one command list, and calls `ResolveSubresource` straight into the swap-chain back buffer between explicit `RENDER_TARGET <-> RESOLVE_SOURCE` / `PRESENT <-> RESOLVE_DEST` barriers.
- **Vulkan** creates the same 4x `VkImage`s as plain device-local images, renders them in the demo's own render pass (`m_renderPass`, 2 attachments), then records `vkCmdResolveImage` from the 4x color image into a **single-sampled intermediate RGBA8 image**, and presents that image 1:1 onto the swap chain with a fullscreen POINT-sampled triangle (`render_to_texture_present.{vs,ps}.spv`, reused from `render_to_texture` / `compute_shader`). The swap chain itself stays single-sampled and is only ever used as a `COLOR_ATTACHMENT`.

Both backends share `shaders/blending_msaa.hlsl` (VS transforms `POSITION` + `COLOR` by `b0 mvp`; PS returns the color unchanged), the `common::VertexPCA` layout (`POSITION float3` + `COLOR float4`, 28 bytes, Vulkan attributes from `common::VertexPCAAttributes()`), the same geometry, the same camera, the same matrices and the same fixed-function state. On this machine the frozen screenshots are **byte-identical** (`0` differing pixels even at delta 0; SHA-256 equal).

## What you see

- **Opaque cube**: the `depth_test` cube scaled to half-extent `0.9`, tinted per corner (`VertexPCA`, alpha = 1.0), spinning around world Y at `time * 0.8` rad/s and tilting around X at `time * 0.48` rad/s (`RotateY(angle) * RotateX(angle * 0.6)`). Its silhouette edges are antialiased by 4x MSAA (4 coverage samples per pixel), most visible while it rotates.
- **Five transparent quads**: `alpha = 0.45`, billboards perpendicular to the view direction, rotated in the image plane so their edges are diagonal (the clearest MSAA tell). They are drawn far -> near:
  - `Q0` depth 5.2, violet — **behind** the cube: its center is rejected by the depth test (depth LESS), only the part outside the cube's silhouette is visible.
  - `Q1` depth 3.0 red (upper-right), `Q2` 2.6 green (top-center), `Q3` 2.2 blue (lower-right), `Q4` 1.8 amber (lower-left) — in front of the cube; each overlaps the cube and at least one neighbour, so overlapping regions show the order-dependent blend (`src.rgb * src.a + dst.rgb * (1 - src.a)`).
- Background is `common::kClearColor` (opaque black). Nothing else moves: the camera is fixed (`LookAt({2.6, 2.0, 3.4}) -> origin`, FOV 0.9, aspect 1280/720), only the cube spins.
- Frame with a frozen time (`--freeze-time 0.723`) is deterministic; `--self-test` reports `157839` pixels differing from the clear color on both backends.

## Pipeline & state (blend, depth, cull, order)

One shader pair (`shaders/blending_msaa.hlsl`: `VSMain` / `PSMain`) serves **both** draws. Blending, depth-write and culling are fixed-function state, so the two "passes" differ only by which pipeline object is bound and which `mvp` is pushed:

| State | Opaque cube (`OpaquePipeline()` / `m_opaquePipelineState`) | Transparent quads (`TransparentPipeline()` / `m_transparentPipelineState`) |
| --- | --- | --- |
| Blending | OFF (`blendEnable = VK_FALSE` / `BlendEnable = FALSE`) | ON: `SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA` + `ADD`, for **color and alpha** |
| Write mask | RGBA | RGBA |
| Depth test | LESS (`VK_COMPARE_OP_LESS` / `D3D12_COMPARISON_FUNC_LESS`) | LESS (hidden quads behind the cube are still rejected) |
| Depth write | ON (`depthWriteEnable = VK_TRUE` / `D3D12_DEPTH_WRITE_MASK_ALL`) | OFF (`VK_FALSE` / `D3D12_DEPTH_WRITE_MASK_ZERO`) |
| Cull mode | BACK, front face CCW (`VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE` / `D3D12_CULL_MODE_BACK` + `FrontCounterClockwise = TRUE`) | NONE (`VK_CULL_MODE_NONE` / `D3D12_CULL_MODE_NONE`) |
| Samples | 4x (`rasterizationSamples = VK_SAMPLE_COUNT_4_BIT` / `SampleDesc{4, 0}` + `MultisampleEnable`) | 4x (same) |
| Alpha-to-coverage | OFF (`alphaToCoverageEnable = VK_FALSE` / `AlphaToCoverageEnable = FALSE`) | OFF |
| Constants | `b0 mvp = P * V * RotateY(t*0.8) * RotateX(t*0.48)` | `b0 mvp = P * V` (vertices are already world-space) |
| Draw | `vkCmdDrawIndexed(36, 1, 0, 0, 0)` / `DrawIndexedInstanced(36, 1, 0, 0, 0)` | `vkCmdDraw(30, 1, 0, 0)` / `DrawInstanced(30, 1, 0, 0)` |

Why the order is **opaque first, transparent last**, and far -> near:
- Blending reads the destination pixel. An opaque object drawn after a transparent one would overwrite the blended result instead of appearing behind it, so all opaque geometry fills color and depth first.
- Transparent quads test depth (`LESS`) so the cube occludes `Q0`, but do **not** write depth — otherwise a nearer quad would hide the other transparent quads behind it. Their ordering is handled by the fixed draw order (array `kQuads[5]`, depths 5.2, 3.0, 2.6, 2.2, 1.8), because the blend equation does not commute.
- Alpha-to-coverage stays OFF: alpha drives the blend equation; the antialiasing comes from geometric 4x coverage only.

Matrices: `common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f))`, `common::Multiply(projection, common::Multiply(view, world))`, `common::Multiply(projection, view)` — the same expressions, same order, in `BlendingMsaaDemo.h` on both backends. D3D12 pushes the 64 bytes as root constants (`SetGraphicsRoot32BitConstants(0, 16, &mvpCube, 0)`, root signature `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`, register `b0`, visibility VERTEX); Vulkan pushes them as push constants (`vkCmdPushConstants(cmd, PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(TransformData), &mvpCube)`, pipeline layout with 0 descriptor sets and one `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 16 * 4 }`, `static_assert(sizeof(TransformData) == 64)`).

## MSAA & resolve

**D3D12** (`source/blending_msaa/d3d12/BlendingMsaaDemo.h`): the MSAA targets are separate `D3D12_RESOURCE_DESC` textures with `SampleDesc {4, 0}` (`DXGI_FORMAT_R8G8B8A8_UNORM` + `DXGI_FORMAT_D32_FLOAT`) and `TEXTURE2DMS` views (`D3D12_RTV_DIMENSION_TEXTURE2DMS`, `D3D12_DSV_DIMENSION_TEXTURE2DMS`). `ResolveSubresource(backBuffer, 0, m_msaaColor, 0, kMsaaColorFormat)` averages the four samples per pixel into the back buffer, between four barriers: MSAA color `RENDER_TARGET -> RESOLVE_SOURCE`, back buffer `PRESENT -> RESOLVE_DEST`, back buffer `RESOLVE_DEST -> PRESENT`, MSAA color `RESOLVE_SOURCE -> RENDER_TARGET`. The depth target stays in `DEPTH_WRITE` all its life (no barrier).

**Vulkan** (`source/blending_msaa/vulkan/BlendingMsaaResources.h` + `BlendingMsaaDemo.h`):
- The 4x color image is `VK_FORMAT_R8G8B8A8_UNORM`, `samples = VK_SAMPLE_COUNT_4_BIT`, `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT`; the 4x depth image is `VK_FORMAT_D32_SFLOAT`, `samples = VK_SAMPLE_COUNT_4_BIT`, `VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`. Both are `DEVICE_LOCAL`, `VK_IMAGE_TILING_OPTIMAL`. The 4x color image is moved once (one-shot command buffer in `CreateSampleTargets`) from `UNDEFINED` to `COLOR_ATTACHMENT_OPTIMAL`, matching the offscreen render pass's `initialLayout`; the 4x depth image gets no one-shot barrier and stays `VK_IMAGE_LAYOUT_UNDEFINED` — the render pass declares `initialLayout = UNDEFINED`, `loadOp = CLEAR`, `storeOp = DONT_CARE`, `finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL`.
- The demo creates its own render pass (`CreateOffscreenRenderPass`): attachment 0 = 4x color (`COLOR_ATTACHMENT_OPTIMAL` in and out), attachment 1 = 4x depth, one subpass, plus the same external -> 0 / 0 -> external dependency pair as `render_to_texture`. `CreateOffscreenFramebuffer` builds one framebuffer with the two views.
- The **resolved image** is a single-sampled `VK_FORMAT_R8G8B8A8_UNORM` `VkImage` with `VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT` (`m_resolvedImage` / `m_resolvedSampledView`), created `UNDEFINED` and moved once to `TRANSFER_DST_OPTIMAL`.
- Per-frame resolve + present (four explicit barriers, `RecordMsaaColorBarrier` / `RecordResolvedBarrier`):
  1. MSAA color `COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL` (`COLOR_ATTACHMENT_OUTPUT/COLOR_ATTACHMENT_WRITE` -> `TRANSFER/TRANSFER_READ`).
  2. `vkCmdResolveImage(cmd, MsaaColorImage(), TRANSFER_SRC_OPTIMAL, ResolvedImage(), TRANSFER_DST_OPTIMAL, 1, &region)` — `aspectMask = VK_IMAGE_ASPECT_COLOR_BIT`, mip 0, layer 0, `layerCount = 1`, extent = full size.
  3. resolved image `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` (`TRANSFER/TRANSFER_WRITE` -> `FRAGMENT_SHADER/SHADER_READ`) so the present pass can sample it in the layout its descriptor declares.
  4. MSAA color `TRANSFER_SRC_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL` (ready for the next frame's render pass).
  5. present pass: `vk::Context`'s own render pass + `Framebuffer(frame.imageIndex)` (`loadOp = CLEAR` with `kClearColor`), bind `PresentPipeline()`, bind `PresentDescriptorSet()` (set 0: binding 0 `SAMPLED_IMAGE` = `m_resolvedSampledView`, binding 1 `SAMPLER` = POINT + CLAMP `m_sampler`), `vkCmdDraw(cmd, 3, 1, 0, 0)`.
  6. resolved image `SHADER_READ_ONLY_OPTIMAL -> TRANSFER_DST_OPTIMAL` (`FRAGMENT_SHADER/SHADER_READ` -> `TRANSFER/TRANSFER_WRITE`) — next frame's resolve target.

Why Vulkan takes the intermediate-image route instead of resolving straight into the swap chain:
- **Resolve inside the render pass** (`pResolveAttachments` pointing at the swap-chain image view) would be the cleanest Vulkan solution (implicit resolve at `vkCmdEndRenderPass`, swap-chain image only in `COLOR_ATTACHMENT_OPTIMAL`), but `vk::Context` keeps its swap-chain color views (`m_swapchainImageViews`) and framebuffers private (it exposes `RenderPass()`, `Framebuffer(imageIndex)`, `SwapChain()`, `Extent()`, `SwapChainFormat()` plus the newer `Device()` / `PhysicalDevice()` / `GraphicsQueueFamily()` / `Window()` accessors and, since `resize_swapchain_rebuild`, `Resize()`), so the demo cannot build a resolve-attachment framebuffer over the swap-chain views without changing the shared context.
- **`vkCmdResolveImage` directly into the swap-chain image** would need the swap-chain `VkImage` handles and `VK_IMAGE_USAGE_TRANSFER_DST_BIT` in `imageUsage`; `vk::Context` creates the swap chain with `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT` (TRANSFER_SRC is for `--screenshot`, no TRANSFER_DST). The raw images can be fetched with `vkGetSwapchainImagesKHR(context.SwapChain())` (as `depth_test` does for its color views), but without TRANSFER_DST usage `vkCmdResolveImage` into a swap-chain image is illegal. Changing the swap-chain usage in `vk::Context` is a shared-foundation change and is deliberately not done here.
- The extra cost is one fullscreen `vkCmdDraw(3)` per frame (a 1:1 POINT-sampled copy); the present pass reuses the existing `render_to_texture_present.{vs,ps}.spv` and its POINT + CLAMP sampler, exactly like `compute_shader` and `render_to_texture`.
- **Resize**: this demo has a fixed-size window (it does not declare `kResizableWindow`, so `DemoRunner` creates a non-resizable window and never calls a demo `Resize`). `vk::Context` itself does have a swap-chain rebuild path since `resize_swapchain_rebuild`: `Context::Resize(width, height)` and automatic `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` recovery rebuild the swap chain (`oldSwapchain` handover), its image views, render pass and framebuffers through the same `RebuildSwapChain` core. That rebuild only touches `vk::Context`-owned objects: the MSAA color, depth and resolved images are created once in `Init` from `m_context->Extent()` and are not rebuilt if the extent changes — the same limitation as the D3D12 twin. Swap-chain + demo-target rebuild on resize is the subject of `resize_swapchain_rebuild` (`docs/resize_swapchain_rebuild.md`).

D3D12 <-> Vulkan differences:

| Topic | D3D12 | Vulkan |
| --- | --- | --- |
| 4x MSAA targets | `SampleDesc{4,0}` textures, views via `D3D12_RTV_DIMENSION_TEXTURE2DMS` / `DSV_DIMENSION_TEXTURE2DMS` | `VkImage` `samples = VK_SAMPLE_COUNT_4_BIT`; color view `VK_IMAGE_VIEW_TYPE_2D` used as attachment, depth view with `VK_IMAGE_ASPECT_DEPTH_BIT` |
| Color image usage | `ALLOW_RENDER_TARGET` | `COLOR_ATTACHMENT_BIT \| TRANSFER_SRC_BIT` (resolve source) |
| Depth image usage | `ALLOW_DEPTH_STENCIL` | `DEPTH_STENCIL_ATTACHMENT_BIT` (format `D32_SFLOAT`) |
| Clear | `ClearRenderTargetView(kClearColor)` + `ClearDepthStencilView(1.0f)` | render pass `loadOp = CLEAR` on both attachments + two `VkClearValue`s (`clears[0]` color, `clears[1].depthStencil.depth = 1.0f`) |
| Pipeline sample count | PSO `SampleDesc{4, 0}` + `MultisampleEnable = TRUE` | `VkPipelineMultisampleStateCreateInfo` `rasterizationSamples = VK_SAMPLE_COUNT_4_BIT` |
| Mip chain | none (`MipLevels = 1`) | `levelCount = 1`, `layerCount = 1` |
| Resolve source transition | `RENDER_TARGET -> RESOLVE_SOURCE` | `COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL` (BARRIER 1) + `TRANSFER_SRC_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL` after (BARRIER 4) |
| Resolve operation | `ResolveSubresource(backBuffer, 0, m_msaaColor, 0, R8G8B8A8_UNORM)` | `vkCmdResolveImage(4x RGBA8 -> single-sampled RGBA8 intermediate)` |
| Resolve destination | swap-chain back buffer (`PRESENT -> RESOLVE_DEST -> PRESENT`, D3D12 back-buffer barriers 2 and 3) | private single-sampled image (`TRANSFER_DST_BIT \| SAMPLED_BIT`), then `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` before present, `-> TRANSFER_DST_OPTIMAL` after |
| Getting the result to screen | present engine shows the back buffer directly | fullscreen triangle samples the resolved image (POINT + CLAMP) into `vk::Context`'s swap-chain render pass |
| Swap-chain barriers | manual `ResourceBarrier` on the back buffer | none: `vk::Context` render pass transitions `UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR` |
| Depth lifetime | stays in `DEPTH_WRITE`, no barrier | inside the render pass only (`loadOp CLEAR`, `storeOp DONT_CARE`), no barrier |
| Resize | targets not rebuilt (fixed size) | targets not rebuilt (fixed-size, non-resizable window; demo targets are Init-only, while `vk::Context` itself rebuilds its swap chain on `Resize` / out-of-date) |

## Code map

| File | What it contains |
| --- | --- |
| `shaders/blending_msaa.hlsl` | shared `VSMain` / `PSMain`, `TransformData { float4x4 mvp; }` as `b0` (`[[vk::push_constant]]` when `SPIRV_PUSH_CONSTANTS` is defined) |
| `shaders/render_to_texture_present.hlsl` | reused unchanged by the Vulkan present pass (fullscreen triangle, set 0 binding 0 `gOffscreen`, binding 1 `gSampler`) |
| `source/common/Vertex.h` | `common::VertexPCA` (28 B), `VertexPCAInputLayout()` (D3D12), `VertexBindingDescription()`, `VertexPCAAttributes()` (Vulkan) |
| `source/blending_msaa/d3d12/main.cpp`, `BlendingMsaaResources.h`, `BlendingMsaaDemo.h` | D3D12 twin (VEGA, T20): root signature, MSAA targets + views, buffers, two PSOs, `ResolveSubresource` with four barriers |
| `source/blending_msaa/vulkan/main.cpp` | 14 lines: `common::RunDemo<vk::Context, demo::BlendingMsaaDemo>(argc, argv, "Vulkan Blending and MSAA")` |
| `source/blending_msaa/vulkan/BlendingMsaaResources.h` | constants (`kSampleCount = 4`, `kMsaaColorFormat = VK_FORMAT_R8G8B8A8_UNORM`, `kDepthFormat = VK_FORMAT_D32_SFLOAT`, `kCubeIndexCount = 36`, `kQuadVertexCount = 30`), camera helpers (`CameraEye/Target/Up`, `CameraView`, `CameraProjection`), `TransformData`, geometry (`kCubeVertices`, `kCubeIndices`, `kQuads`, `BuildQuadVertices`), `Init` steps `CreateSampleTargets` -> `CreateOffscreenRenderPass` -> `CreateOffscreenFramebuffer` -> `CreateGeometryBuffers` -> `CreateSamplerAndDescriptor` -> `CreatePipelines`, barrier helpers `RecordMsaaColorBarrier` / `RecordResolvedBarrier`, accessors (`RenderPass`, `OffscreenFramebuffer`, `OpaquePipeline`, `TransparentPipeline`, `PresentPipeline`, `PipelineLayout`, `PresentPipelineLayout`, `PresentDescriptorSet`, `CubeVertexBuffer`, `CubeIndexBuffer`, `QuadVertexBuffer`, `MsaaColorImage`, `ResolvedImage`), `Shutdown` |
| `source/blending_msaa/vulkan/BlendingMsaaDemo.h` | `Init` / `DrawFrame` / `Shutdown` and `RenderFrame(float time)`: matrices, the offscreen render pass (opaque then transparent draws), `vkCmdResolveImage`, four barriers, the fullscreen present pass |

Log lines emitted once at startup (Vulkan): `[MSAA] 1280x720 targets: color RGBA8_UNORM 4x (VkImage COLOR_ATTACHMENT|TRANSFER_SRC) + depth D32_FLOAT 4x (DEPTH_STENCIL_ATTACHMENT), initial -> COLOR_ATTACHMENT_OPTIMAL; single-sampled resolved RGBA8 (TRANSFER_DST|SAMPLED) initial -> TRANSFER_DST_OPTIMAL; resolve via vkCmdResolveImage + fullscreen POINT present (swap chain stays single-sampled COLOR_ATTACHMENT)`, `[Blending] geometry: opaque cube 8 vertices + 36 indices ...; transparent 30 world-space quad vertices (...)`, `VkPipelines created (1 shader pair: blending_msaa.vs 928 B / .ps 368 B; 4x MSAA rasterizationSamples=4: opaque blend off + depth write on + cull BACK; transparent SRC_ALPHA/INV_SRC_ALPHA + ADD + depth write off + cull NONE; present: reused render_to_texture_present.hlsl, POINT+CLAMP, samples=1)`. D3D12 logs `[MSAA] ... SampleDesc{4,0}, RTV/DSV views TEXTURE2DMS ...` and `PSOs created (1 shader pair: blending_msaa.vs 4096 B / .ps 2968 B; ...)`.

## Run & verify

```powershell
.\out\debug\bin\d3d12_blending_msaa.exe --frames 120
.\out\debug\bin\vulkan_blending_msaa.exe --frames 120

# frozen comparison pair (same commands the gate runs)
.\out\debug\bin\d3d12_blending_msaa.exe --frames 30 --freeze-time 0.723 --screenshot d3d.ppm --self-test
.\out\debug\bin\vulkan_blending_msaa.exe --frames 30 --freeze-time 0.723 --screenshot vk.ppm --self-test
```

Run from `out/<tag>/debug/bin/`; build with `build.bat clean <tag>` (this round: tag `vega2`). Common controls: `--frames N`, `--freeze-time <seconds>`, `--screenshot <out.ppm>`, `--self-test`, `ESC`/close to exit. Both demos print `Rendered 120 frames in total` and `D3D12 resources released` / `Vulkan resources released`, exit code 0 on success.

Verification (run on this machine, 2026-12-28, tag `vega2`):

| Check | D3D12 | Vulkan |
| --- | --- | --- |
| Build (`build.bat clean <tag>`) | PASS — `Build OK`, 20 executables listed (as of master@9d23930, measured 2026-12-29), `d3d12_blending_msaa` linked from the real sources | PASS — `vulkan_blending_msaa` linked from `source/blending_msaa/vulkan/*.cpp` (the CMake placeholder is replaced once `main.cpp` exists); `scripts/verify.ps1` also runs a clean rebuild |
| `--frames 120` exit code | 0 | 0 |
| `[ERROR]` lines | 0 | 0 |
| `[WARN]` / validation lines | 0 | 1 — whitelisted `vkCreateSwapchainKHR` `MUTABLE_FORMAT` false positive from `vk::Context` (see `docs/verification.md`); no validation warnings from the MSAA images, barriers or resolve |
| Last log lines | `Rendered 120 frames in total` / `D3D12 resources released` | `Rendered 120 frames in total` / `Vulkan resources released` |
| `--screenshot` | 1280x720 PPM P6, 2764816 bytes | 1280x720 PPM P6, 2764816 bytes |
| `--self-test` (`--frames 30 --freeze-time 0.723`) | PASS — `157839 pixels differ from the clear color` | PASS — `157839 pixels differ from the clear color` |
| Screenshot SHA-256 (`--frames 30 --freeze-time 0.723`) | `BB09455D36B3C683998C51A4B9FE1F6B07778AF88EC1730C12FF282C17A0DB24` | `BB09455D36B3C683998C51A4B9FE1F6B07778AF88EC1730C12FF282C17A0DB24` (equal) |
| Cross-backend pixel diff (`ΔRGB > 8` = beyond tolerance) | `0` pixels beyond tolerance (`0.000%`), `maxDelta 0`; at threshold 0 also `0` differing pixels of 921600 (`0.00%`) — **byte-identical, PASS** | same comparison |
| Gate `pwsh scripts/verify.ps1 -BuildTag <tag>` — targets | `d3d12_blending_msaa` `PASS` (3.9s, 0 errors, 0 bad warnings) | `vulkan_blending_msaa` `PASS` (4.0s, 0 errors, 0 bad warnings) — historical snapshot as of master@9d23930, measured 2026-12-29 |
| Gate — target summary | Historical snapshot (as of master@9d23930, measured 2026-12-29): 20 targets: 20 PASS, 9 pairs: 9 PASS, 2 functional checks: 2 PASS. Earlier `vega2` snapshot (2026-12-28): `18 target(s): 17 PASS, 1 FAIL` — the only FAIL was the `vulkan_resize_swapchain_rebuild` placeholder added in `e855490`; all other 17 targets PASS | same gate run |
| Gate — pixel pairs | Historical snapshot (as of master@9d23930, measured 2026-12-29): **9 pairs: 9 PASS, 0 FAIL**: `blending_msaa 0.000% maxDelta 0 PASS`, `compute_buffer_readback 0.000% 0`, `compute_shader 0.000% 1`, `render_to_texture 0.000% 1`, and `depth_test`, `instancing`, `min_triangle`, `resource_binding`, `texture_sampling` all `0.000% maxDelta 0`; the earlier `vega2` run reported 8 pair(s): 8 PASS (historical, before the 9th pair existed). Current gate baseline: see [verification.md](verification.md) | same gate run |

Result: PASS for `blending_msaa` on both backends — at `--freeze-time 0.723` the two frames are byte-identical (157839 non-clear pixels each, 0 pixels differing even at delta 0, identical SHA-256), 120-frame runs are clean (exit 0, 0 errors, 1 whitelisted swap-chain warning on Vulkan), and the gate reports both `blending_msaa` targets PASS and the `blending_msaa` pixel pair `0.000%` beyond tolerance with `maxDelta 0`. Historical gate snapshot (as of master@9d23930, measured 2026-12-29): 20 targets / 9 pairs / 2 functional checks; current baseline: see [verification.md](verification.md). Historical note: the earlier `vega2` run's overall `VERIFY FAILED` line came only from the `vulkan_resize_swapchain_rebuild` placeholder, which was outside this demo (see `docs/resize_swapchain_rebuild.md`).
Tooling: `scripts/verify.ps1 -BuildTag <tag>` builds the tag's tree and runs every `--frames 120` target plus the `--frames 30 --freeze-time 0.723` cross-backend pixel comparison (baseline in `docs/verification.md`); the SHA-256 and delta-0 comparison above use the same screenshots (`t23_ft_d3d.ppm` / `t23_ft_vk.ppm`).

## Pitfalls

- **Transparent geometry must be drawn after all opaque geometry and in fixed far -> near order** — the blend equation (`SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA`) reads the destination pixel, so it does not commute. `RenderFrame` first draws the opaque cube (blend OFF, depth write ON, `vkCmdDrawIndexed(36, 1, 0, 0, 0)`), then the five world-space transparent quads (blend ON, depth test LESS, depth write OFF, cull NONE, `vkCmdDraw(30, 1, 0, 0)`) in their stored `kQuads` order with depths 5.2, 3.0, 2.6, 2.2, 1.8 (far -> near). Drawing a quad before the cube or swapping two overlapping quads changes the blended colours even though every draw call still succeeds; Q0 (behind the cube) is rejected by the depth test only because the cube wrote depth first.
- **The 4x MSAA color image MUST be created with `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`** — the first build of this demo created it with `COLOR_ATTACHMENT_BIT` only. The validation layer then reported, every frame, `vkCmdPipelineBarrier(): pImageMemoryBarriers[0].newLayout (VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) is not compatible with VkImage ... usage flags VK_IMAGE_USAGE_2_COLOR_ATTACHMENT_BIT_KHR` (`VUID-VkImageMemoryBarrier-oldLayout-01212`) and `vkCmdResolveImage(): srcImage ... requires VK_IMAGE_USAGE_2_TRANSFER_SRC_BIT_KHR` (`VUID-vkCmdResolveImage-srcImage-06762`), hitting the duplicate-message limit (10x) — the same rule holds for the `oldLayout` direction of BARRIER 4. Fix: `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT` for the resolve source; the resolved destination needs `VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT`.
- **A 4x render pass needs every attachment at 4x, and the pipeline must say `rasterizationSamples = 4`** — the MSAA color attachment, the MSAA depth attachment (`createInfo.samples` and `VkAttachmentDescription::samples`, format `VK_FORMAT_D32_SFLOAT`) and both MSAA pipelines (`VkPipelineMultisampleStateCreateInfo::rasterizationSamples = VK_SAMPLE_COUNT_4_BIT`) all have to agree. The fullscreen present pipeline runs in `vk::Context`'s single-sampled render pass, so it must declare `VK_SAMPLE_COUNT_1_BIT` and use `m_context->RenderPass()` — binding the present pipeline inside the offscreen pass (or an MSAA pipeline inside the swap-chain pass) is a render-pass compatibility error.
- **4x MSAA sample positions match D3D12's default on this driver** — the frozen screenshots are byte-identical (`maxDelta 0`, `0` differing pixels at delta 0), including the diagonal quad edges and the cube's silhouette. That is expected when the default 4x sample pattern of Vulkan's standard sample locations and D3D12's default 4x pattern coincide; it is not something the code forces. If a future change switches sample count or a driver picks another pattern, compare with the gate's `ΔRGB > 8` rule rather than expecting byte equality.
- **Four explicit barriers per frame, each closing a loop** — BARRIER 1 (`COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL`) is required because `vkCmdResolveImage`'s `srcImageLayout` must be `TRANSFER_SRC_OPTIMAL` or `GENERAL` and the render pass left the image in `COLOR_ATTACHMENT_OPTIMAL`; BARRIER 2 (`TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL`) is required because the present descriptor declares `imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` and a sampled image must be in that layout when read; BARRIER 3 (`TRANSFER_SRC_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL`) is required because the next frame's render pass declares `initialLayout = COLOR_ATTACHMENT_OPTIMAL`; BARRIER 4 (`SHADER_READ_ONLY_OPTIMAL -> TRANSFER_DST_OPTIMAL`) is the return trip so the next `vkCmdResolveImage` writes a `TRANSFER_DST` image. The depth image needs none (inside the render pass, `storeOp = DONT_CARE`), and the swap-chain image needs none (its transitions live in `vk::Context`'s render pass).
- **A brand-new `VkImage` is in `UNDEFINED`; one-shot barriers in `CreateSampleTargets`** — the render pass declares `initialLayout = COLOR_ATTACHMENT_OPTIMAL` for the MSAA color attachment, but a fresh image is `UNDEFINED` (D3D12 gets the initial state for free: `D3D12_RESOURCE_STATE_RENDER_TARGET`). `CreateSampleTargets` records two `UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL` / `UNDEFINED -> TRANSFER_DST_OPTIMAL` barriers on a transient command buffer and waits for the queue. Skipping them triggers layout-mismatch validation on the first frame. The depth attachment uses `initialLayout = UNDEFINED` with `loadOp = CLEAR`, so it needs no one-shot barrier.
- **The clear values are a two-entry array for the offscreen pass, a one-entry value for the present pass** — `VkRenderPassBeginInfo::pClearValues` must list one value per attachment in attachment order: `clears[0]` = color (`common::kClearColor`), `clears[1].depthStencil.depth = 1.0f`, `stencil = 0`. The present pass (`vk::Context::RenderPass()`) has a single color attachment, so `clearValueCount = 1`.
- **Push constant block size and stage** — `TransformData` is 64 bytes (`static_assert`), pushed with `VK_SHADER_STAGE_VERTEX_BIT`; the MSAA pipeline layout has `setLayoutCount = 0` and a single `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 }`. Omitting the range or using a mismatched stage makes `vkCmdPushConstants` a validation error. No descriptor sets are needed for the MSAA pipelines at all (only the present pipeline has one: `m_presentSetLayout`).
- **Vulkan swap chain format is `B8G8R8A8_UNORM`, not `R8G8B8A8_UNORM`** — the offscreen targets and the resolved image are `VK_FORMAT_R8G8B8A8_UNORM` (matching D3D12 `DXGI_FORMAT_R8G8B8A8_UNORM`), and the present pipeline lets the format conversion happen on write (the same as `render_to_texture`). There is no manual channel swizzle in the demo; `vk::Context`'s `--screenshot` path does the BGRA -> RGBA CPU swap.
- **MSAA targets are not rebuilt on resize** — the demo is not resizable (no `kResizableWindow`; fixed 1280x720 window), and its 4x color, 4x depth and resolved images are sized once from `m_context->Extent()` in `Init`. `vk::Context` does rebuild its own swap chain (including image views, render pass and framebuffers) on `Context::Resize()` and on `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` (added with `resize_swapchain_rebuild`), but that path does not touch demo-owned targets; rebuilding demo targets together with the swap chain is what `resize_swapchain_rebuild` demonstrates.
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** — the single `[WARN]` line on the Vulkan run is the known validation-layer false positive emitted by `vk::Context` (zero-initialized swap-chain flags), on the shared whitelist in `scripts/known-warnings.txt` (`docs/verification.md`); not a defect of this demo.

---

### Checklist before committing this page

- [x] The page has the seven sections: Overview / What you see / Pipeline & state (blend, depth, cull, order) / MSAA & resolve / Code map / Run & verify / Pitfalls.
- [x] Target names, shader files, `common::VertexPCA` attributes and every function/constant named here appear verbatim in the source.
- [x] The verification numbers (self-test counts, SHA-256, `maxDelta`, gate target/pair rows) come from the real `vega2` run and the 2026-12-29 `snap` gate refresh, not estimates.
- [x] The two-API differences (intermediate resolved image + fullscreen present vs direct `ResolveSubresource`, barriers, swap-chain ownership) are explained with the reason for the choice.
- [ ] `docs/learning-path.md` / `README.md` link to this page and no longer mark `blending_msaa` as pending. (Status board is updated by the manager / release of the batch.)