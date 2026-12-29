# Cross-API sync map: D3D12 vs Vulkan

A one-page lookup for the parts of the two APIs that have to be written differently even
when the frame is the same: **resource states / image layouts, barriers, pass boundaries,
queue submission and CPU-GPU synchronisation**. Every row points at where this repository
actually exercises it; the linked demo pages hold the measured logs.

Scope note: all 12 demos submit to a single graphics queue using legacy D3D12
`ResourceBarrier` calls and Vulkan `vkCmdPipelineBarrier` calls. Enhanced Barriers, timeline
semaphores, queue-family ownership transfers and async compute are **not** demonstrated yet
(see "Not covered yet" at the bottom).

## 1. Resource state <-> image layout

| Meaning | D3D12 `D3D12_RESOURCE_STATES` | Vulkan `VkImageLayout` | Seen in |
| --- | --- | --- | --- |
| Colour attachment | `RENDER_TARGET` | `COLOR_ATTACHMENT_OPTIMAL` | every cube demo (`depth_test`, `instancing`, `blending_msaa`, ...) |
| Depth attachment | `DEPTH_WRITE` | `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` | `depth_test`, `shadow_map` (shadow pass), `gpu_timing` |
| Read as a texture in a shader | `PIXEL_SHADER_RESOURCE` | `SHADER_READ_ONLY_OPTIMAL` | `render_to_texture` (scene colour), `shadow_map` (depth map) |
| Read/write storage (UAV) | `UNORDERED_ACCESS` | `GENERAL` | `compute_shader` (storage image), `compute_buffer_readback` (output buffer) |
| Copy destination | `COPY_DEST` | `TRANSFER_DST_OPTIMAL` | texture upload (`texture_sampling`), capture readback |
| Copy source | `COPY_SOURCE` | `TRANSFER_SRC_OPTIMAL` | readback (`compute_buffer_readback`, `CaptureBackBuffer`) |
| Present | `PRESENT` | swapchain image layout used by the render pass | `common/d3d12/D3D12Context.cpp`, `common/vulkan/VkContext.cpp` |

D3D12 names the state per resource; Vulkan names the layout per image and tracks buffers
only through stage/access flags (a buffer has no layout). `shadow_map` writes the mapping
down next to the resources it transitions (`source/shadow_map/d3d12/ShadowMapResources.h`
lines 30-31 and `source/shadow_map/vulkan/ShadowMapResources.h` lines 22-23).

## 2. Barrier mechanism

| Task | D3D12 | Vulkan |
| --- | --- | --- |
| Before/after a state change | `cmdList->ResourceBarrier(1, &barrier)` with `Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION`, `StateBefore`, `StateAfter` | `vkCmdPipelineBarrier(cmd, srcStageMask, dstStageMask, 0, ..., 1, &imageBarrier)` with `oldLayout`, `newLayout`, `srcAccessMask`, `dstAccessMask` |
| Order two UAV accesses | same call with `Type = D3D12_RESOURCE_BARRIER_TYPE_UAV` | a `VkBufferMemoryBarrier` or just a compute -> compute stage pair |
| Pipeline stages | inferred by the runtime from the two states | **you** name `srcStageMask` / `dstStageMask` (`VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT`, `VK_PIPELINE_STAGE_TRANSFER_BIT`, `VK_PIPELINE_STAGE_HOST_BIT`, ...) |
| Modern replacement | Enhanced Barriers: `D3D12_BARRIER_GROUP`, `ID3D12GraphicsCommandList7::Barrier`, `D3D12_BARRIER_SYNC_*` / `D3D12_BARRIER_ACCESS_*` (closer to Vulkan's model) | no replacement; Vulkan 1.3 synchronisation2 adds `VkMemoryBarrier2` / `vkCmdPipelineBarrier2` |

Worked example (`compute_buffer_readback`): the D3D12 output buffer is transitioned to
`UNORDERED_ACCESS`, dispatched, UAV-barriered, then transitioned to `COPY_SOURCE`
(`source/compute_buffer_readback/d3d12/ComputeBufferReadbackResources.h`). The Vulkan twin
(`source/compute_buffer_readback/vulkan/ComputeReadbackResources.h`) does `GENERAL` storage
access -> `TRANSFER_SRC_OPTIMAL` -> `vkCmdCopyBuffer` into the host-visible readback buffer.

## 3. Pass boundaries and render passes

| Aspect | D3D12 | Vulkan |
| --- | --- | --- |
| Starting a pass | `OMSetRenderTargets` + viewport/scissor; there is no render pass object | `VkRenderPass` + `VkFramebuffer` (or dynamic rendering); the render pass declares `loadOp`/`storeOp` and each attachment's `initialLayout`/`finalLayout` |
| Layout change around a pass | explicit transition before and after | done by the render pass / subpass dependency, or by `initialLayout`/`finalLayout` |
| Example: render to texture, then sample it | `render_to_texture` D3D12 transitions the offscreen colour from `RENDER_TARGET` to `PIXEL_SHADER_RESOURCE` (`source/render_to_texture/d3d12/RenderToTextureDemo.h`, `RenderToTextureResources.h`) | `render_to_texture` Vulkan ends the offscreen render pass in `COLOR_ATTACHMENT_OPTIMAL`, then an explicit `vkCmdPipelineBarrier` moves the colour image to `SHADER_READ_ONLY_OPTIMAL` before the full-screen pass and back afterwards (`source/render_to_texture/vulkan/RenderToTextureDemo.h` lines 156 and 201) |
| Example: depth used as a texture | `shadow_map` D3D12 transitions `DEPTH_WRITE` -> `PIXEL_SHADER_RESOURCE` and back every frame | `shadow_map` Vulkan keeps the shadow render pass final layout at `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` and transitions depth <-> `SHADER_READ_ONLY_OPTIMAL` with `vkCmdPipelineBarrier` around the shadow/main passes (`source/shadow_map/vulkan/ShadowMapDemo.h` lines 110-154) |

## 4. Queue submission and CPU-GPU synchronisation

| Purpose | D3D12 | Vulkan |
| --- | --- | --- |
| Submit work | `cmdList->Close()` then `m_queue->ExecuteCommandLists(1, &cmdList)`; order inside a queue is implicit | `vkQueueSubmit(queue, 1, &submit, fence)`; order inside a queue is implicit, across queues needs semaphores |
| Signal the CPU | `m_queue->Signal(m_fence.Get(), value)` | the `VkFence` passed to `vkQueueSubmit` |
| Wait on the CPU | `m_fence->SetEventOnCompletion(value, event)` + `WaitForSingleObject`, or poll `GetCompletedValue() < value` | `vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX)`; `vkResetFences` before reusing it |
| Wait for the whole GPU | `WaitForGpu()`: `Signal` a fresh value + wait on the event (`common/d3d12/D3D12Context.cpp` lines 442-450) | `vkDeviceWaitIdle` / `vkQueueWaitIdle` |
| Frames in flight | per-slot fence value; `BeginFrame` waits for `m_slots[slot].fenceValue` before resetting that slot's allocator and command list (`D3D12Context.cpp` lines 410-429) | per-frame `m_inFlightFences`; `vkWaitForFences` before reusing the frame's command buffer (`common/vulkan/VkContext.cpp` line 588) |
| One-shot demo fence | `compute_buffer_readback` creates its own `ID3D12Fence` and waits before mapping the readback buffer (`source/compute_buffer_readback/d3d12/ComputeBufferReadbackResources.h` line 619) | the same demo creates a `VkFence` and waits before mapping (`source/compute_buffer_readback/vulkan/ComputeReadbackResources.h` line 145) |

Key asymmetry: D3D12 expresses GPU ordering inside a command list (barriers) and has no
semaphores on the swapchain path; Vulkan additionally needs **semaphores** for GPU-GPU
ordering between acquire, rendering and present, because the swapchain image is handed to a
queue rather than owned by a back-buffer pointer.

## 5. Swapchain: acquire, present and resize

| Step | D3D12 | Vulkan |
| --- | --- | --- |
| Acquire next image | no API; `GetCurrentBackBufferIndex()` | `vkAcquireNextImageKHR(..., imageAvailableSemaphore, ...)`, with `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` handled by rebuilding (`VkContext.cpp` lines 588-620) |
| Present | `m_swapChain->Present(1, 0)` on the queue (`D3D12Context.cpp` line 425) | `vkQueuePresentKHR` waits on the `renderFinished` semaphore |
| Back-buffer reuse | per-slot fence wait in `BeginFrame` | per-frame fence + `imageAvailable` semaphore; `renderFinished` semaphores are per swapchain image |
| Resize / rebuild | `WaitForGpu` -> release back-buffer references -> `ResizeBuffers` -> recreate RTVs / DSV | `vkDeviceWaitIdle` -> destroy the old `VkSwapchainKHR` -> create the new one (old-swapchain handover) -> recreate views, render pass, framebuffers |
| Demo | `resize_swapchain_rebuild`, `common/d3d12/D3D12Context.cpp` (`Resize`) | `resize_swapchain_rebuild`, `common/vulkan/VkContext.cpp` (resize core) |

## 6. Upload and readback paths

| Task | D3D12 | Vulkan | Demo |
| --- | --- | --- | --- |
| Upload buffer | `UPLOAD` heap mapped on the CPU (`ID3D12Resource::Map`) | host-visible staging `VkBuffer` + `vkCmdCopyBuffer` | `texture_sampling`, `instancing` |
| Upload texture | staging buffer + `CopyTextureRegion` with `D3D12_PLACED_SUBRESOURCE_FOOTPRINT` (offset / `RowPitch` / footprint) | staging buffer + `vkCmdCopyBufferToImage` with `VkBufferImageCopy` after a barrier to `TRANSFER_DST_OPTIMAL` (`source/texture_sampling/vulkan/TextureSamplingResources.h`, `TextureSamplingDemo.h`) | `texture_sampling` |
| Readback buffer | `READBACK` heap + copy + fence wait + `Map` | host-visible readback `VkBuffer` + `vkCmdCopyBuffer` + fence wait + `vkMapMemory` | `compute_buffer_readback` |
| Readback image (screenshot) | `CaptureBackBuffer`: `ResourceBarrier` to `COPY_SOURCE`, `CopyTextureRegion` into a readback buffer, wait | `CaptureBackBuffer`: barrier to `TRANSFER_SRC_OPTIMAL`, `vkCmdCopyImageToBuffer`, barrier back (`VkContext.cpp` lines 727-750) | every demo with `--screenshot` |

## 7. GPU timing queries

| Step | D3D12 (`gpu_timing`) | Vulkan (`gpu_timing`) |
| --- | --- | --- |
| Create | `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` query heap | `VkQueryPool` with `VK_QUERY_TYPE_TIMESTAMP` |
| Record | `EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, slot)` | `vkCmdWriteTimestamp(stage, pool, slot)` |
| Read | `ResolveQueryData` into a readback buffer, `WaitForGpu`, `Map` | `vkGetQueryPoolResults` after `vkDeviceWaitIdle` |
| Details | `source/gpu_timing/d3d12/*`, [gpu_timing.md](gpu_timing.md) | `source/gpu_timing/vulkan/*`, [gpu_timing.md](gpu_timing.md) |

## Demo index: which page shows what

| Demo page | Sync / state topic it shows |
| --- | --- |
| [graphics-pipeline-notes.md](graphics-pipeline-notes.md) | `min_triangle` and `resource_binding`: first frame, `PRESENT` <-> `RENDER_TARGET`, per-frame constant upload |
| [depth_test.md](depth_test.md) | depth `DEPTH_WRITE` <-> `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`, render pass depth attachment |
| [texture_sampling.md](texture_sampling.md) | staging upload -> `TRANSFER_DST_OPTIMAL` -> `SHADER_READ_ONLY_OPTIMAL` |
| [render_to_texture.md](render_to_texture.md) | offscreen colour `RENDER_TARGET` <-> `PIXEL_SHADER_RESOURCE`, render pass boundaries |
| [compute_shader.md](compute_shader.md) | storage image `UNORDERED_ACCESS` / `GENERAL`, compute -> graphics ordering |
| [compute_buffer_readback.md](compute_buffer_readback.md) | storage buffer UAV -> `COPY_SOURCE` / `TRANSFER_SRC_OPTIMAL`, demo-local fence, host readback |
| [blending_msaa.md](blending_msaa.md) | MSAA colour usage (`TRANSFER_SRC`), resolve before present |
| [resize_swapchain_rebuild.md](resize_swapchain_rebuild.md) | idle-GPU wait before swapchain rebuild, per-frame fences + semaphores |
| [shadow_map.md](shadow_map.md) | depth written then sampled (`DEPTH_WRITE` <-> `PIXEL_SHADER_RESOURCE`), per-frame shadow pass barriers |
| [gpu_timing.md](gpu_timing.md) | timestamp query heap vs `VkQueryPool`, resolve / readback after a wait |

The gate that runs all of these is described in [verification.md](verification.md); the
reading order is in [learning-path.md](learning-path.md).

## Not covered yet

- **Enhanced Barriers** (D3D12) vs **synchronisation2** (Vulkan 1.3): the modern
  `SYNC`/`ACCESS`-based model that maps almost 1:1 between the two APIs; every demo still
  uses legacy `ResourceBarrier` / `vkCmdPipelineBarrier`.
- **Queue family ownership transfers** (release/acquire between a graphics and a transfer
  queue): all demos use one queue family and one queue.
- **Timeline semaphores** (`ID3D12CommandQueue::Signal` with `UINT64` vs
  `VkSemaphoreTypeTimeline`) and GPU-GPU fence waits between multiple queues.
- **Aliasing / discard / rename barriers** (`D3D12_RESOURCE_STATE_COMMON` discard after
  present, `UNDEFINED` old layout for a write-only transition in Vulkan): the demos
  transition conservatively and keep the previous state.
- **Subresource-range barriers** (one mip or one array slice at a time): every resource
  here has a single mip and a single layer except the shadow-map depth image.
- **Async compute / copy queues**: both API paths use the single graphics queue.
