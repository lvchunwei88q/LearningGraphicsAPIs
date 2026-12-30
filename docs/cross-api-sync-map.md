# 跨 API 同步速查表：D3D12 vs Vulkan

一页纸速查两个 API 即使画出同一帧也必须写法不同的部分：**资源状态 / 图像布局、屏障、pass 边界、
队列提交与 CPU-GPU 同步**。每一行都指向本仓库实际用到它的位置；链接的 demo 页面里有实测日志。

范围说明：目前所有 demo 都只往单个图形队列提交，使用传统 D3D12 `ResourceBarrier` 与 Vulkan
`vkCmdPipelineBarrier`。Enhanced Barriers、时间线信号量、队列族所有权转移与异步计算**尚未演示**
（见文末「尚未覆盖」）。

## 1. 资源状态 <-> 图像布局

| 含义 | D3D12 `D3D12_RESOURCE_STATES` | Vulkan `VkImageLayout` | 出现位置 |
| --- | --- | --- | --- |
| 颜色附件 | `RENDER_TARGET` | `COLOR_ATTACHMENT_OPTIMAL` | 每个立方体 demo（`depth_test`、`instancing`、`blending_msaa`、...） |
| 深度附件 | `DEPTH_WRITE` | `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` | `depth_test`、`shadow_map`（阴影 pass）、`gpu_timing` |
| 在 shader 中作为纹理读 | `PIXEL_SHADER_RESOURCE` | `SHADER_READ_ONLY_OPTIMAL` | `render_to_texture`（场景颜色）、`shadow_map`（深度图） |
| 读写存储（UAV） | `UNORDERED_ACCESS` | `GENERAL` | `compute_shader`（storage image）、`compute_buffer_readback`（输出缓冲） |
| 拷贝目的 | `COPY_DEST` | `TRANSFER_DST_OPTIMAL` | 纹理上传（`texture_sampling`）、捕获回读 |
| 拷贝源 | `COPY_SOURCE` | `TRANSFER_SRC_OPTIMAL` | 回读（`compute_buffer_readback`、`CaptureBackBuffer`） |
| Present | `PRESENT` | render pass 使用的 swapchain 图像布局 | `common/d3d12/D3D12Context.cpp`、`common/vulkan/VkContext.cpp` |

D3D12 按资源命名状态；Vulkan 按图像命名布局，缓冲则只通过 stage/access 标志跟踪（缓冲没有布局）。
`shadow_map` 把映射关系写在资源旁边（`source/shadow_map/d3d12/ShadowMapResources.h`
第 30-31 行与 `source/shadow_map/vulkan/ShadowMapResources.h` 第 22-23 行）。

## 2. 屏障机制

| 任务 | D3D12 | Vulkan |
| --- | --- | --- |
| 状态变化前后 | `cmdList->ResourceBarrier(1, &barrier)`，`Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION`、`StateBefore`、`StateAfter` | `vkCmdPipelineBarrier(cmd, srcStageMask, dstStageMask, 0, ..., 1, &imageBarrier)`，带 `oldLayout`、`newLayout`、`srcAccessMask`、`dstAccessMask` |
| 排序两次 UAV 访问 | 同一调用，`Type = D3D12_RESOURCE_BARRIER_TYPE_UAV` | 一个 `VkBufferMemoryBarrier`，或只给 compute -> compute 的 stage pair |
| 管线阶段 | 运行时从前后两个状态推导 | **由你**写 `srcStageMask` / `dstStageMask`（`VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT`、`VK_PIPELINE_STAGE_TRANSFER_BIT`、`VK_PIPELINE_STAGE_HOST_BIT`、...） |
| 现代替代 | Enhanced Barriers：`D3D12_BARRIER_GROUP`、`ID3D12GraphicsCommandList7::Barrier`、`D3D12_BARRIER_SYNC_*` / `D3D12_BARRIER_ACCESS_*`（更接近 Vulkan 模型） | 无替代；Vulkan 1.3 synchronisation2 新增 `VkMemoryBarrier2` / `vkCmdPipelineBarrier2` |

完整示例（`compute_buffer_readback`）：D3D12 输出缓冲切到 `UNORDERED_ACCESS`，dispatch，UAV 屏障，
再切到 `COPY_SOURCE`（`source/compute_buffer_readback/d3d12/ComputeBufferReadbackResources.h`）。
Vulkan 对应实现（`source/compute_buffer_readback/vulkan/ComputeReadbackResources.h`）走 `GENERAL`
存储访问 -> `TRANSFER_SRC_OPTIMAL` -> `vkCmdCopyBuffer` 拷到 host-visible 回读缓冲。

## 3. pass 边界与 render pass

| 方面 | D3D12 | Vulkan |
| --- | --- | --- |
| 开始一个 pass | `OMSetRenderTargets` + viewport/scissor；没有 render pass 对象 | `VkRenderPass` + `VkFramebuffer`（或 dynamic rendering）；render pass 声明 `loadOp`/`storeOp` 及每个附件的 `initialLayout`/`finalLayout` |
| pass 前后的布局变化 | 前后显式 transition | 由 render pass / subpass 依赖完成，或由 `initialLayout`/`finalLayout` 完成 |
| 示例：先渲染到纹理再采样 | `render_to_texture` D3D12 把离屏颜色从 `RENDER_TARGET` 切到 `PIXEL_SHADER_RESOURCE`（`source/render_to_texture/d3d12/RenderToTextureDemo.h`、`RenderToTextureResources.h`） | `render_to_texture` Vulkan 的离屏 render pass 以 `COLOR_ATTACHMENT_OPTIMAL` 结束，随后用显式 `vkCmdPipelineBarrier` 在全屏 pass 前把颜色图切到 `SHADER_READ_ONLY_OPTIMAL`，之后切回（`source/render_to_texture/vulkan/RenderToTextureDemo.h` 第 156、201 行） |
| 示例：深度当纹理用 | `shadow_map` D3D12 每帧 `DEPTH_WRITE` -> `PIXEL_SHADER_RESOURCE` 再切回 | `shadow_map` Vulkan 让阴影 render pass 的 final layout 保持 `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，在阴影/主 pass 之间用 `vkCmdPipelineBarrier` 让深度在 `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` 与 `SHADER_READ_ONLY_OPTIMAL` 之间切换（`source/shadow_map/vulkan/ShadowMapDemo.h` 第 110-154 行） |

## 4. 队列提交与 CPU-GPU 同步

| 用途 | D3D12 | Vulkan |
| --- | --- | --- |
| 提交工作 | `cmdList->Close()` 后 `m_queue->ExecuteCommandLists(1, &cmdList)`；同一队列内顺序隐式保证 | `vkQueueSubmit(queue, 1, &submit, fence)`；同一队列内顺序隐式保证，跨队列需要信号量 |
| 通知 CPU | `m_queue->Signal(m_fence.Get(), value)` | 传给 `vkQueueSubmit` 的 `VkFence` |
| CPU 等待 | `m_fence->SetEventOnCompletion(value, event)` + `WaitForSingleObject`，或轮询 `GetCompletedValue() < value` | `vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX)`；复用前 `vkResetFences` |
| 等整个 GPU | `WaitForGpu()`：`Signal` 一个新值 + 等在 event 上（`common/d3d12/D3D12Context.cpp` 第 442-450 行） | `vkDeviceWaitIdle` / `vkQueueWaitIdle` |
| 帧在途 | 每槽 fence 值；`BeginFrame` 先等 `m_slots[slot].fenceValue`，再重置该槽的 allocator 和命令列表（`D3D12Context.cpp` 第 410-429 行） | 每帧 `m_inFlightFences`；复用本帧命令缓冲前 `vkWaitForFences`（`common/vulkan/VkContext.cpp` 第 588 行） |
| demo 内的一次性 fence | `compute_buffer_readback` 自己创建 `ID3D12Fence`，映射回读缓冲前等待（`source/compute_buffer_readback/d3d12/ComputeBufferReadbackResources.h` 第 619 行） | 同一 demo 创建 `VkFence`，映射前等待（`source/compute_buffer_readback/vulkan/ComputeReadbackResources.h` 第 145 行） |

关键不对称：D3D12 在命令列表内表达 GPU 排序（屏障），swapchain 路径上没有信号量；Vulkan 在
acquire、渲染、present 之间还需要**信号量**做 GPU-GPU 排序，因为 swapchain 图像是交给队列的，
而不是由后备缓冲指针直接持有。

## 5. swapchain：获取、present 与缩放

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 获取下一张图像 | 无 API；`GetCurrentBackBufferIndex()` | `vkAcquireNextImageKHR(..., imageAvailableSemaphore, ...)`，遇到 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` 时走重建（`VkContext.cpp` 第 588-620 行） |
| Present | 队列上 `m_swapChain->Present(1, 0)`（`D3D12Context.cpp` 第 425 行） | `vkQueuePresentKHR` 等待 `renderFinished` 信号量 |
| 后备缓冲复用 | `BeginFrame` 中等待每槽 fence | 每帧 fence + `imageAvailable` 信号量；`renderFinished` 信号量按 swapchain 图像各一个 |
| 缩放 / 重建 | `WaitForGpu` -> 释放后备缓冲引用 -> `ResizeBuffers` -> 重建 RTV / DSV | `vkDeviceWaitIdle` -> 销毁旧 `VkSwapchainKHR` -> 创建新链（oldSwapchain 交接） -> 重建视图、render pass、framebuffer |
| demo | `resize_swapchain_rebuild`、`common/d3d12/D3D12Context.cpp`（`Resize`） | `resize_swapchain_rebuild`、`common/vulkan/VkContext.cpp`（缩放核心） |

## 6. 上传与回读路径

| 任务 | D3D12 | Vulkan | demo |
| --- | --- | --- | --- |
| 上传缓冲 | `UPLOAD` 堆，CPU 映射（`ID3D12Resource::Map`） | host-visible staging `VkBuffer` + `vkCmdCopyBuffer` | `texture_sampling`、`instancing` |
| 上传纹理 | staging buffer + 带 `D3D12_PLACED_SUBRESOURCE_FOOTPRINT`（offset / `RowPitch` / footprint）的 `CopyTextureRegion` | staging buffer + barrier 到 `TRANSFER_DST_OPTIMAL` 后带 `VkBufferImageCopy` 的 `vkCmdCopyBufferToImage`（`source/texture_sampling/vulkan/TextureSamplingResources.h`、`TextureSamplingDemo.h`） | `texture_sampling` |
| 回读缓冲 | `READBACK` 堆 + 拷贝 + fence 等待 + `Map` | host-visible 回读 `VkBuffer` + `vkCmdCopyBuffer` + fence 等待 + `vkMapMemory` | `compute_buffer_readback` |
| 回读图像（截图） | `CaptureBackBuffer`：`ResourceBarrier` 到 `COPY_SOURCE`、`CopyTextureRegion` 拷进回读缓冲、等待 | `CaptureBackBuffer`：barrier 到 `TRANSFER_SRC_OPTIMAL`、`vkCmdCopyImageToBuffer`、再 barrier 切回（`VkContext.cpp` 第 727-750 行） | 每个带 `--screenshot` 的 demo |

## 7. GPU 计时查询

| 步骤 | D3D12（`gpu_timing`） | Vulkan（`gpu_timing`） |
| --- | --- | --- |
| 创建 | `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` 查询堆 | 带 `VK_QUERY_TYPE_TIMESTAMP` 的 `VkQueryPool` |
| 记录 | `EndQuery(heap, D3D12_QUERY_TYPE_TIMESTAMP, slot)` | `vkCmdWriteTimestamp(stage, pool, slot)` |
| 读取 | `ResolveQueryData` 拷进回读缓冲、`WaitForGpu`、`Map` | `vkDeviceWaitIdle` 后 `vkGetQueryPoolResults` |
| 细节 | `source/gpu_timing/d3d12/*`、[gpu_timing.md](gpu_timing.md) | `source/gpu_timing/vulkan/*`、[gpu_timing.md](gpu_timing.md) |

## demo 索引：哪一页讲什么

| demo 页面 | 展示的同步 / 状态主题 |
| --- | --- |
| [graphics-pipeline-notes.md](graphics-pipeline-notes.md) | `min_triangle` 与 `resource_binding`：首帧、`PRESENT` <-> `RENDER_TARGET`、逐帧常量上传 |
| [depth_test.md](depth_test.md) | 深度 `DEPTH_WRITE` <-> `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`、render pass 深度附件 |
| [texture_sampling.md](texture_sampling.md) | staging 上传 -> `TRANSFER_DST_OPTIMAL` -> `SHADER_READ_ONLY_OPTIMAL` |
| [render_to_texture.md](render_to_texture.md) | 离屏颜色 `RENDER_TARGET` <-> `PIXEL_SHADER_RESOURCE`、render pass 边界 |
| [compute_shader.md](compute_shader.md) | storage image `UNORDERED_ACCESS` / `GENERAL`、compute -> graphics 排序 |
| [compute_buffer_readback.md](compute_buffer_readback.md) | storage buffer UAV -> `COPY_SOURCE` / `TRANSFER_SRC_OPTIMAL`、demo 内 fence、host 回读 |
| [blending_msaa.md](blending_msaa.md) | MSAA 颜色 usage（`TRANSFER_SRC`）、present 前 resolve |
| [resize_swapchain_rebuild.md](resize_swapchain_rebuild.md) | swapchain 重建前等 GPU 空闲、每帧 fence + 信号量 |
| [shadow_map.md](shadow_map.md) | 深度先写后采（`DEPTH_WRITE` <-> `PIXEL_SHADER_RESOURCE`）、逐帧阴影 pass 屏障 |
| [gpu_timing.md](gpu_timing.md) | timestamp 查询堆 vs `VkQueryPool`、等待后 resolve / 回读 |

运行上述全部内容的门禁见 [verification.md](verification.md)；阅读顺序见 [learning-path.md](learning-path.md)。

## 尚未覆盖

- **Enhanced Barriers**（D3D12）vs **synchronisation2**（Vulkan 1.3）：基于 `SYNC`/`ACCESS` 的现代
  模型在两个 API 之间几乎可 1:1 对应；目前每个 demo 仍使用传统 `ResourceBarrier` / `vkCmdPipelineBarrier`。
- **队列族所有权转移**（图形队列与传输队列之间的 release/acquire）：所有 demo 都只用一个队列族和一个队列。
- **时间线信号量**（`ID3D12CommandQueue::Signal` 带 `UINT64` vs `VkSemaphoreTypeTimeline`）
  以及多队列之间的 GPU-GPU fence 等待。
- **别名 / discard / rename 屏障**（present 后 `D3D12_RESOURCE_STATE_COMMON` discard、Vulkan 用
  `UNDEFINED` 旧布局做只写 transition）：demo 都采用保守 transition 并保留前一个状态。
- **子资源范围屏障**（一次只处理一个 mip 或一个数组层）：这里除阴影贴图深度图外，每个资源都只有
  单 mip、单层。
- **异步计算 / 拷贝队列**：两个 API 路径都只使用单个图形队列。