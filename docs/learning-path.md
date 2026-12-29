# Learning path — D3D12 and Vulkan side by side

This page is the map of the repository. Every topic below ships as a **pair of executables** that do
the same thing — `d3d12_<demo>.exe` and `vulkan_<demo>.exe` — built from the same HLSL shader and
driven by the same command line, so the two APIs can be read side by side line for line.

For the shared design of the first two demos and the build setup see
[graphics-pipeline-notes.md](graphics-pipeline-notes.md). Each demo also has its own page,
`docs/<demo>.md`, written from [_demo-template.md](_demo-template.md).

## How to use this path

1. **Run it.** Every executable accepts `--frames N` (render N frames, then exit 0), so any demo can be
   checked from a script without touching the mouse:

   ```powershell
   .\out\debug\bin\d3d12_depth_test.exe --frames 120
   .\out\debug\bin\vulkan_depth_test.exe --frames 120
   ```

2. **Read the two sources together.** `source/<demo>/d3d12/main.cpp` and `source/<demo>/vulkan/main.cpp`
   are written with the same function order and the same field names; the HLSL in `shaders/<demo>.hlsl`
   is compiled twice by `dxc` (DXIL for D3D12, SPIR-V for Vulkan).
3. **Read `docs/<demo>.md`.** It lists what the demo shows, the step-by-step D3D12 and Vulkan recipes,
   the field-by-field mapping table, and the pitfalls ("Things that bite").
4. **Compare the result.** The two windows should look identical (same clear color, same geometry, same
   animation speed). The verification section of each demo page records the `--frames 120` run and the
   screenshot comparison.

## Foundations (already in the repository)

| Demo | What it teaches | Docs |
| --- | --- | --- |
| `min_triangle` | Instance → device → swap chain → render pass/PSO → draw → release. Vertices are generated from `SV_VertexID`, so there are no buffers yet. | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) |
| `resource_binding` | Resource entry points: root signature ↔ pipeline layout + descriptor set layout; vertex buffer; constant buffer (CBV ↔ UBO); root constants ↔ push constants; descriptor heap ↔ descriptor set. | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) |

## The demos, in order

The list is grouped into batches. Within a batch the demos are independent; across batches each demo
only relies on concepts introduced earlier (especially the shared scaffolding: `common/DemoRunner.h`,
`common/CommonMath.h`, `common/Vertex.h`).

### Batch 1 — geometry and textures

| # | Demo | One-line concept | D3D12 ↔ Vulkan highlights |
| --- | --- | --- | --- |
| 1 | `depth_test` | Indexed cube (MVP transform, back-face culling) with a real depth buffer so the hidden faces are rejected in hardware. | index buffer (`IASetIndexBuffer` ↔ `vkCmdBindIndexBuffer`), depth buffer (`ID3D12Resource` + DSV ↔ `VkImage` + `VkImageView` as depth attachment), depth-stencil state in the PSO (`DepthEnable/DepthFunc` ↔ `VkPipelineDepthStencilStateCreateInfo`), `ClearDepthStencilView` ↔ depth attachment `loadOp = CLEAR`, cull/winding (`CullMode = BACK` + `FrontCounterClockwise = TRUE` ↔ `cullMode = BACK` + `frontFace = COUNTER_CLOCKWISE`: the negative-height viewport does not flip which side is front, both APIs drop the same faces — reasoning in [depth_test.md](depth_test.md) "Things that bite") |
| 2 | `texture_sampling` | Upload a procedurally generated checker texture, create a sampler, scroll the UVs. No image decoder is involved. | texture resource & upload (`CopyTextureRegion` staging ↔ staging buffer + `vkCmdCopyBufferToImage` + layout barrier), shader resource view ↔ `VkImageView` + `VkSampler`, descriptor range type `SRV` + sampler ↔ `COMBINED_IMAGE_SAMPLER`, mip chain (`GenerateMips` ↔ `vkCmdBlitImage`), sampler state (filter/address/repeat) |

### Batch 2 — many objects, offscreen passes, compute

| # | Demo | One-line concept | D3D12 ↔ Vulkan highlights |
| --- | --- | --- | --- |
| 3 | `instancing` | Draw N instances of one mesh in a single draw call; each instance has its own offset/color (per-instance data and dynamic updates). | `DrawIndexedInstanced` ↔ `vkCmdDrawIndexed(instanceCount = N)`, per-instance input layout (`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA` ↔ `VK_VERTEX_INPUT_RATE_INSTANCE`), per-instance data (instance buffer or dynamically indexed constant buffer / `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`), buffer upload and update |
| 4 | `render_to_texture` | Render the scene into an offscreen color target, then draw a full-screen triangle that samples it (post-process: grayscale or invert). | offscreen color target: `CreateCommittedResource` + RTV ↔ `VkImage` + `VkImageView` + framebuffer, `Transition` before/after ↔ render-pass `initialLayout`/`finalLayout` + subpass dependency, sampling the result (`SRV` ↔ `COMBINED_IMAGE_SAMPLER`), layout between passes (`D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE` ↔ `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`) |
| 5 | `compute_shader` | Run a compute shader that writes into a buffer (or texture), read it back to the CPU to verify, and optionally draw it. | compute pipeline (`ID3D12PipelineState` with `CS` ↔ `VkPipeline` with `VK_SHADER_STAGE_COMPUTE_BIT`), UAV ↔ storage buffer / storage image, `Dispatch` ↔ `vkCmdDispatch`, UAV barrier / memory barrier, readback buffer ↔ `VkBuffer` with `TRANSFER_DST` + `vkCmdCopyBuffer` |

### Batch 3 — pipeline state and the swap chain

| # | Demo | One-line concept | D3D12 ↔ Vulkan highlights |
| --- | --- | --- | --- |
| 6 | `blending_msaa` | Alpha blending between overlapping geometry plus 4x MSAA with resolve; cull and blend state are explained along the way. | blend state (PSO `RenderTargetBlendDesc` ↔ `VkPipelineColorBlendAttachmentState`), MSAA sample count and attachment (`ID3D12Resource` MSAA target ↔ multisampled `VkImage`), resolve (`ResolveSubresource` ↔ `vkCmdResolveImage` or render-pass auto-resolve), `SampleDesc` in the PSO |
| 7 | `resize_swapchain_rebuild` | Make the window resizable and rebuild the swap chain, depth buffer and viewports on resize. | `ResizeBuffers` + recreate RTVs ↔ wait for the GPU (`vkDeviceWaitIdle`), then recreate `VkSwapchainKHR` / image views / render pass / framebuffers; handle `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` vs `DXGI_ERROR_*`; resize event (`WM_SIZE` ↔ `glfwSetFramebufferSizeCallback`) |

### Optional second line (only after the three batches are done)

| Demo | Concept | D3D12 ↔ Vulkan highlights |
| --- | --- | --- |
| `shadow_map` | Depth-only pass rendered from the light, then sampled as a texture in the main pass — ties depth, render-to-texture and sampling together. | shadow map as depth target + `SRV` ↔ depth image sampled in a shader (`VK_IMAGE_ASPECT_DEPTH_BIT`), shadow pass PSO with no color attachment ↔ render pass with a depth-only subpass, comparison sampler (`SamplerComparisonState` ↔ `VK_COMPARE_OP_LESS_OR_EQUAL`) |
| `gpu_timing` | Measure GPU time of a pass with timestamps. | `EndQuery`/`ResolveQueryData` on a timestamp query heap ↔ `vkCmdResetQueryPool` + `vkCmdWriteTimestamp` + `vkGetQueryPoolResults` / `vkCmdCopyQueryPoolResults`; tick → ms via `GetTimestampFrequency` ↔ `timestampPeriod` |
| `deferred_mrt` | G-buffer pass writes two color targets (albedo + world normal) plus a D32 depth buffer in one draw, then a fullscreen lighting pass samples all three (left half lit, right half depth visualization). | two RTVs + `NumRenderTargets = 2` ↔ render pass with `colorAttachmentCount = 2`; `RENDER_TARGET`/`DEPTH_WRITE` → `PIXEL_SHADER_RESOURCE` ↔ explicit `VkImageMemoryBarrier` `COLOR_ATTACHMENT_OPTIMAL`/`DEPTH_STENCIL_ATTACHMENT_OPTIMAL` → `SHADER_READ_ONLY_OPTIMAL`; `DXGI_FORMAT_R32_FLOAT` SRV over `D32_FLOAT` ↔ `VK_FORMAT_D32_SFLOAT` depth-view `SAMPLED_IMAGE` |
| `resource_states` | One offscreen texture walks the full state cycle in a single frame: rendered into, sampled, copied, UAV-tinted by compute, sampled again, returned to its start state — with five `[STATE] offscreen: <from> -> <to>` lines per frame on both backends. | `ResourceBarrier` `RENDER_TARGET → PIXEL_SHADER_RESOURCE → COPY_SOURCE → UNORDERED_ACCESS → PIXEL_SHADER_RESOURCE → RENDER_TARGET` ↔ explicit `VkImageMemoryBarrier` `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL → GENERAL → SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL`; three views of one `VkImage` (attachment / sampled / storage) ↔ RTV + SRV + UAV descriptors; `CopyTextureRegion` ↔ `vkCmdCopyImage`; UAV barrier ↔ compute→fragment `VkMemoryBarrier` |

## Cross-cutting mapping table

The full tables live on each demo page; this one lists the concepts that appear again and again.

| Concept | D3D12 | Vulkan |
| --- | --- | --- |
| Adapter / device | `IDXGIAdapter4`, `ID3D12Device` | `VkPhysicalDevice`, `VkDevice` |
| GPU queue | `ID3D12CommandQueue` | `VkQueue` |
| Command recording | `ID3D12GraphicsCommandList` | `VkCommandBuffer` |
| Reusable command memory | `ID3D12CommandAllocator` | `VkCommandPool` |
| Resource binding contract | root signature (`ID3D12RootSignature`) | pipeline layout (`VkPipelineLayout`) + descriptor set layouts |
| Pipeline state | `ID3D12PipelineState` (PSO) | `VkPipeline` |
| Descriptor storage | descriptor heap (`ID3D12DescriptorHeap`) | descriptor pool + descriptor set (`VkDescriptorSet`) |
| Vertex buffer | `IASetVertexBuffers` + `D3D12_INPUT_ELEMENT_DESC` | `vkCmdBindVertexBuffers` + `VkVertexInputBinding/AttributeDescription` |
| Index buffer | `IASetIndexBuffer` | `vkCmdBindIndexBuffer` |
| Small per-frame constants | root constants (`SetGraphicsRoot32BitConstants`) | push constants (`vkCmdPushConstants`) |
| Constant buffer | CBV / `D3D12_CONSTANT_BUFFER_VIEW_DESC` | `UNIFORM_BUFFER` descriptor / `VkDescriptorBufferInfo` |
| Texture access | SRV (`D3D12_SRV_DESC`) | `VkImageView` + `VkSampler` (`COMBINED_IMAGE_SAMPLER`) |
| Read/write resource | UAV (`D3D12_UAV_DESC`) | storage buffer / storage image (`VkDescriptorType`) |
| Color output | RTV (`ID3D12RenderTargetView`) | color attachment in `VkRenderPass` + `VkFramebuffer` |
| Depth output | DSV (`ID3D12DepthStencilView`) | depth attachment in `VkRenderPass` + `VkFramebuffer` |
| Layout / state transition | `ResourceBarrier` (`D3D12_RESOURCE_STATES`) | `VkImageMemoryBarrier` / render-pass `initialLayout`–`finalLayout` |
| Clear | `ClearRenderTargetView`, `ClearDepthStencilView` | `VkClearValue` + attachment `loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR` |
| CPU waits for GPU | fence (`ID3D12Fence`) | fence (`VkFence`) |
| GPU waits for GPU / present | fence / queue ordering | semaphores (`VkSemaphore`) |
| Debug / validation | debug layer (`D3D12GetDebugInterface`) | validation layers (`VK_LAYER_KHRONOS_validation`) |
| Resolve MSAA | `ResolveSubresource` | `vkCmdResolveImage` or render-pass resolve attachment |
| Query / timestamp | `ID3D12QueryHeap` + `ResolveQueryData` | `VkQueryPool` + `vkCmdWriteTimestamp` |
| Texture object + upload | `CreateCommittedResource` + `CopyTextureRegion` from an upload heap | `VkImage` + staging `VkBuffer` + `vkCmdCopyBufferToImage` + layout barrier |
| Sampler state | `D3D12_SAMPLER_DESC` in a sampler descriptor heap | `VkSamplerCreateInfo` (`VkSampler`) |
| Per-instance input layout | `D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA` + `InstanceDataStepRate` | `VK_VERTEX_INPUT_RATE_INSTANCE` + `VkVertexInputBindingDescription` |
| Offscreen colour target | RTV on a committed texture, then `ResourceBarrier` to `PIXEL_SHADER_RESOURCE` | second `VkFramebuffer` over a `VkImage`, `initialLayout`/`finalLayout` or an explicit `VkImageMemoryBarrier` |
| Compute dispatch | `Dispatch(x, y, z)` | `vkCmdDispatch(x, y, z)` |
| Compute read/write texture | UAV (`D3D12_UAV_DESC`) + `D3D12_RESOURCE_STATE_UNORDERED_ACCESS` | storage image (`VK_DESCRIPTOR_TYPE_STORAGE_IMAGE`) + `VK_IMAGE_LAYOUT_GENERAL` |
| Compute barrier loop | `ResourceBarrier` UAV -> UAV, and `UNORDERED_ACCESS` <-> `PIXEL_SHADER_RESOURCE` | `vkCmdPipelineBarrier` (`COMPUTE_SHADER` -> `COMPUTE_SHADER`, then -> `FRAGMENT_SHADER`) + `VkImageMemoryBarrier` |
| Blend state (batch 3) | PSO `D3D12_RENDER_TARGET_BLEND_DESC` (`SrcBlend` / `DestBlend` / `BlendOp`) | `VkPipelineColorBlendAttachmentState` |
| MSAA sample count (batch 3) | `DXGI_SAMPLE_DESC` in the PSO plus a multisampled resource | `VkSampleCountFlagBits` plus a multisampled `VkImage` |
| Multiple render targets (MRT) | PSO `NumRenderTargets = 2` + `RTVFormats[0..1]`, `OMSetRenderTargets(2, rtvs, FALSE, &dsv)` | render pass with `colorAttachmentCount = 2` + two color attachments, `VkPipelineColorBlendStateCreateInfo::attachmentCount = 2` |
| Depth sampled as a texture | `DXGI_FORMAT_R32_FLOAT` SRV over the `D32_FLOAT` depth resource | `VK_FORMAT_D32_SFLOAT` / `DEPTH`-aspect `VkImageView` bound as `SAMPLED_IMAGE` (depth arrives in `.r`) |
| Cube map resource + view (batch 5) | `Texture2D` with `DepthOrArraySize = 6` + SRV `D3D12_SRV_DIMENSION_TEXTURECUBE` | `VkImage` with `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`, `arrayLayers = 6` + `VkImageView` `VK_IMAGE_VIEW_TYPE_CUBE`, `layerCount = 6` |
| Cube map sampler (batch 5) | static sampler `s0` `D3D12_FILTER_MIN_MAG_MIP_LINEAR` + `CLAMP` on U/V/W | `VkSampler` `VK_FILTER_LINEAR` + `VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE` on U/V/W |
| Resource state / layout cycle (batch 5) | `ResourceBarrier` `RENDER_TARGET → PIXEL_SHADER_RESOURCE → COPY_SOURCE → UNORDERED_ACCESS → PIXEL_SHADER_RESOURCE → RENDER_TARGET` on one texture | explicit `VkImageMemoryBarrier` `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL → GENERAL → SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL` on one `VkImage` (three views: attachment / sampled / storage) |

## Status board

Status meanings: **done** = both backends implemented, reviewed and green in the gate;
**in progress** = at least one backend is still missing; **planned** = not started.

| Demo | Docs page | D3D12 target | Vulkan target | Status |
| --- | --- | --- | --- | --- |
| `min_triangle` | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) | `d3d12_min_triangle` | `vulkan_min_triangle` | done |
| `resource_binding` | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) | `d3d12_resource_binding` | `vulkan_resource_binding` | done |
| `depth_test` | [depth_test.md](depth_test.md) | `d3d12_depth_test` | `vulkan_depth_test` | done |
| `texture_sampling` | [texture_sampling.md](texture_sampling.md) | `d3d12_texture_sampling` | `vulkan_texture_sampling` | done |
| `instancing` | [instancing.md](instancing.md) | `d3d12_instancing` | `vulkan_instancing` | done |
| `render_to_texture` | [render_to_texture.md](render_to_texture.md) | `d3d12_render_to_texture` | `vulkan_render_to_texture` | done |
| `compute_shader` | [compute_shader.md](compute_shader.md) | `d3d12_compute_shader` | `vulkan_compute_shader` | done (Vulkan side landed after the D3D12 one; both green in the gate) |
| `blending_msaa` | [blending_msaa.md](blending_msaa.md) | `d3d12_blending_msaa` | `vulkan_blending_msaa` | done |
| `resize_swapchain_rebuild` | [resize_swapchain_rebuild.md](resize_swapchain_rebuild.md) | `d3d12_resize_swapchain_rebuild` | `vulkan_resize_swapchain_rebuild` | done |
| `compute_buffer_readback` | [compute_buffer_readback.md](compute_buffer_readback.md) | `d3d12_compute_buffer_readback` | `vulkan_compute_buffer_readback` | done |
| `shadow_map` | [shadow_map.md](shadow_map.md) | `d3d12_shadow_map` | `vulkan_shadow_map` | done (both backends implemented; `verify.ps1` auto-discovers the pair and passes: 24 targets / 10 pairs / 3 functional checks; `shadow_map` `BeyondTol 0.001%`, `MaxDelta 29` — 6 of 921,600 pixels, accepted known boundary, see [verification.md](verification.md)) |
| `gpu_timing` (optional) | [gpu_timing.md](gpu_timing.md) | `d3d12_gpu_timing` | `vulkan_gpu_timing` | done (both backends implemented: one `[TIMING]` line per rendered frame with positive finite ms, exit 0, zero `[ERROR]`; the `verify.ps1` structural timing check runs both backends — `gpu_timing d3d12 120 0.099 PASS`, `gpu_timing vulkan 120 0.089 PASS` — and keeps it out of the pixel table) |
| `deferred_mrt` | [deferred_mrt.md](deferred_mrt.md) | `d3d12_deferred_mrt` | `vulkan_deferred_mrt` | done (both backends implemented; `verify.ps1` auto-discovers the pair and passes: 26 targets / 11 pairs / 3 functional checks; `deferred_mrt` `BeyondTol 0.000%`, `MaxDelta 0` — frozen screenshot byte-identical across backends) |
| `cubemap_skybox` | [cubemap_skybox.md](cubemap_skybox.md) | `d3d12_cubemap_skybox` | `vulkan_cubemap_skybox` | done (both backends implemented: procedural 6-face cube map, sky pass depth OFF + reflective cube pass depth LESS; 120 frames exit 0, zero `[ERROR]`; pixel pair `0.000%` beyond tolerance, `maxDelta 1` — 4 pixels of ±1 LSB, see [cubemap_skybox.md](cubemap_skybox.md)) |
| `resource_states` | [resource_states.md](resource_states.md) | `d3d12_resource_states` | `vulkan_resource_states` | done (both backends implemented: one offscreen texture cycles render target → sampled → copy source → UAV → sampled → render target with five `[STATE]` lines per frame on each backend — 600 for `--frames 120`; 120 frames exit 0, zero `[ERROR]`; `verify.ps1` auto-discovers the pair and passes: 30 targets / 13 pairs / 3 functional checks; `resource_states` `BeyondTol 0.000%`, `MaxDelta 0` — frozen screenshot byte-identical across backends, SHA-256 `FC78FF17…97BF79`) |

Only demos marked **done** have a page under `docs/`; `min_triangle` and `resource_binding`
predate the one-page-per-demo convention and are covered by
[graphics-pipeline-notes.md](graphics-pipeline-notes.md) instead. Current gate (as of the
`resource_states` docs commit, measured 2026-12-29):
`VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS`
— 30 targets = 15 demo pairs × 2 backends, 13 pixel pairs = every demo except the
functional-only `resize_swapchain_rebuild` and the timing-only `gpu_timing`, 3 functional
checks = resize (one check per demo, its four stages count as one) + the
`compute_buffer_readback` negative control + the `gpu_timing` structural timing check
(one `[TIMING]` record per frame, positive ms, mean in range; timing values are never compared
across backends or runs).
The full baseline is in [verification.md](verification.md).

## Conventions every demo follows

- **Two branches, one content.** `master` is the English main branch (updated first); `zh` is the
  Chinese secondary branch and follows `master`. The two branches may differ only in comments, docs
  and log strings — never in code or behaviour.
- **Same HLSL, same command line.** One `shaders/<demo>.hlsl` compiled twice by `dxc`; every executable
  supports `--frames N` and uses the window size, frames in flight and clear color from
  `common/CommonConfig.h`.
- **Scaffolding is shared, the API stays visible.** `common/DemoRunner.h` runs the window/loop/
  command-line boilerplate (`RunDemo<Context, Demo>`); a demo only implements `Init`, `DrawFrame` and
  `Shutdown`, and calls the native D3D12 / Vulkan API directly — no wrapper is hidden on top.
- **Comments explain why.** Each non-obvious step says what would go wrong without it and which
  D3D12 ↔ Vulkan piece it corresponds to.
- **Verification is repeatable.** `scripts/verify.ps1` builds and runs every demo with `--frames 120`,
  and `docs/verification.md` holds the results table; pixel comparisons use the shared screenshot
  readback from `CaptureBackBuffer`.

## Cross-API quick reference

- [cross-api-sync-map.md](cross-api-sync-map.md) - one-page lookup for resource states / image layouts, barriers, pass boundaries, queue submission and CPU-GPU synchronisation, with a pointer from each row to the demo that exercises it.
