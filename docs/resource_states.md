# `resource_states` —— 一张纹理在一帧内的生命周期：双向布局 / 状态转换

你会看到：`depth_test` 的旋转立方体渲染进离屏 `R8G8B8A8_UNORM` 纹理，然后同一帧里这张**同一个**纹理又被用了四次——被采样（display 1）、被拷到第二张纹理、被计算着色器原地改写、再次被采样（最终显示）——最后回到起始状态供下一帧使用。冻结帧显示 compute 调色后的结果（在取反的显示 pass 上叠加 `rgb * 0.8 + (0.10, 0.04, 0.0)`）。每次转换都打印为 `[STATE] offscreen: <from> -> <to>`——每帧五行，两个后端顺序相同，D3D12 用 D3D12 状态名，Vulkan 用 Vulkan 布局名。
目标：`d3d12_resource_states`、`vulkan_resource_states` —— HLSL：`shaders/resource_states_scene.hlsl`（VS + PS，立方体 → 离屏）、`shaders/resource_states_display.hlsl`（全屏 VS + PS，采样 → 取反 → 后备缓冲）、`shaders/resource_states_compute.hlsl`（CS，原地调色）—— 源码：`source/resource_states/d3d12/`、`source/resource_states/vulkan/`。

## 展示什么

- **资源不能随时「当成任何东西」用** —— D3D12 为每个资源跟踪一个 `D3D12_RESOURCE_STATES`，debug layer 会报告任何状态不允许的使用；Vulkan 为每张图像跟踪一个 `VkImageLayout`，validation layer 会报告图像实际布局与描述符/命令期望布局之间的任何不匹配。本 demo 在单帧内让一张纹理走完整个循环，让这套状态记录的开销和形态清晰可见。
- **五步循环，两个后端完全一致** —— pass 1 把立方体渲染进 `offscreen`；display 1 采样它；一次 `CopyTextureRegion` / `vkCmdCopyImage` 把它拷到 `copyTarget`；计算着色器通过 UAV / storage image 原地调色；最终显示再次采样它；纹理恢复到初始状态。五条 `[STATE]` 行的固定顺序是两个后端共享的契约：

  | # | D3D12 状态转换 | Vulkan 布局转换 | 原因 |
  | --- | --- | --- | --- |
  | 1 | `RENDER_TARGET -> PIXEL_SHADER_RESOURCE` | `COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` | pass 1 作为 RTV 写入；display 1 作为 t0 采样 |
  | 2 | `PIXEL_SHADER_RESOURCE -> COPY_SOURCE` | `SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL` | display 1 采样完毕；拷贝作为源读取 |
  | 3 | `COPY_SOURCE -> UNORDERED_ACCESS` | `TRANSFER_SRC_OPTIMAL -> GENERAL` | 拷贝读取完毕；compute 通过 u0 写入 |
  | 4 | `UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE` | `GENERAL -> SHADER_READ_ONLY_OPTIMAL` | compute 写入完毕；最终显示采样 |
  | 5 | `PIXEL_SHADER_RESOURCE -> RENDER_TARGET` | `SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL` | 最终显示采样完毕；下一帧 pass 1 再次渲染到它 |

- **两个从不移动的资源** —— `copyTarget` 永远只作拷贝目的（D3D12：创建于 `COPY_DEST`；Vulkan：创建带 `TRANSFER_DST_BIT`，在 `Init` 中做一次 `UNDEFINED -> TRANSFER_DST_OPTIMAL`），深度缓冲永远只作深度附件（`DEPTH_WRITE` / `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`）。它们都不需要逐帧转换，这正是 `render_to_texture` 的习惯——只不过这里采样可见的资源不是 `copyTarget`，而是 `offscreen` 本身，所以完整循环落在一张图像上。
- **循环中间插一步计算** —— `resource_states_compute.hlsl`（`[numthreads(8, 8, 1)]`、`CSMain`）就地读写每个 texel：`out.rgb = in.rgb * 0.8 + (0.10, 0.04, 0.0); out.a = 1`。两个后端都在 dispatch 之后发一个「compute 写 → fragment 读」内存屏障（D3D12 用 `D3D12_RESOURCE_BARRIER_TYPE_UAV`；Vulkan 用 `VkMemoryBarrier`，`COMPUTE_SHADER`/`SHADER_WRITE -> FRAGMENT_SHADER`/`SHADER_READ`）。它**不是**状态变化，所以不算一条 `[STATE]` 行。
- **后备缓冲与窗口标题只在机制上不同** —— D3D12 自己把后备缓冲在 `PRESENT -> RENDER_TARGET -> PRESENT` 之间切换且不计数；Vulkan 交给 `vk::Context` 的 render pass 完成（`initialLayout UNDEFINED`、`loadOp CLEAR`、`finalLayout PRESENT_SRC_KHR`）。

本示例的重点是**状态机**：哪种使用之前必须做哪种转换，你已经从 `render_to_texture` / `compute_shader` 熟悉的 D3D12 状态在 Vulkan 里叫什么布局，以及为什么每帧结束时必须把循环闭合。几何、相机和动画都是未改动的 `depth_test` 立方体。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_resource_states.exe --frames 120
.\out\debug\bin\vulkan_resource_states.exe --frames 120
```

- 屏幕上预期：`depth_test` 彩色立方体位于暗色 `common::kClearColor` 背景上，并已叠加上 compute 调色——每个像素都是最终显示 pass 的 `(1 - display(texel))`，其中 `texel` 是场景 pass 颜色经过 `rgb * 0.8 + (0.10, 0.04, 0.0)` 后的值。窗口标题：`D3D12 Resource States` / `Vulkan Resource States`。
- stdout 预期 —— D3D12：
  - `[INFO] [ResourceStates] offscreen 1280x720 R8G8B8A8_UNORM (RT+UAV, initial RENDER_TARGET), copyTarget R8G8B8A8_UNORM (COPY_DEST), depth D32_FLOAT (DEPTH_WRITE); 1 RTV, 1 DSV, 2 SRV/UAV descriptors`
  - `[INFO] PSO created (scene -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth; display -> back buffer, 1 SRV + POINT/CLAMP sampler; compute -> u0 UAV, 8x8 groups)`
  - 每帧五行 `[INFO] [STATE] offscreen: ...`，以 `RENDER_TARGET -> PIXEL_SHADER_RESOURCE` 开始，以 `PIXEL_SHADER_RESOURCE -> RENDER_TARGET` 结束；`--frames 30` 会打印 150 行。
  - `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released`
- stdout 预期 —— Vulkan：
  - `[INFO] [ResourceStates] offscreen 1280x720 R8G8B8A8_UNORM (RT+UAV+sampled+transfer src, initial COLOR_ATTACHMENT_OPTIMAL), copyTarget R8G8B8A8_UNORM (TRANSFER_DST_OPTIMAL), depth D32_SFLOAT (DEPTH_STENCIL_ATTACHMENT_OPTIMAL); attachment/sampled/storage views + depth view, POINT+CLAMP sampler`
  - `[INFO] VkPipeline created (scene -> offscreen R8G8B8A8_UNORM + D32_SFLOAT depth; display -> back buffer, 1 sampled image + POINT/CLAMP sampler; compute -> storage image, 8x8 groups)`
  - 每帧五行 `[INFO] [STATE] offscreen: ...`，以 `COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` 开始，以 `SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL` 结束。
  - `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released`
- 操作：`ESC` 或关闭窗口退出；`--frames N` 渲染 N 帧后自动退出（`0` 表示一直运行到关闭）。`--freeze-time <seconds>` 固定 `info.time`（立方体姿态）让截图可比较：`--frames 30 --freeze-time 0.723 --screenshot out.ppm` 与 `--self-test` 的用法和 `depth_test` 完全一样。
- 成功退出码 `0`。依赖：除仓库 README 要求外无其他依赖——同一张图像同时支持 render-to-texture + sampled + storage-image + transfer-source、8x8 计算着色器和一次拷贝都是 D3D12 / Vulkan 1.0 核心特性；D3D12 debug layer 与 Vulkan validation layer 保持零错误，见验证。

## D3D12 关键步骤

1. 三个根签名：scene —— 16 个 `b0` 根常量，VERTEX 可见（`SetGraphicsRoot32BitConstants(0, 16, &transform, 0)`，64 字节 `TransformData { mvp }`），`ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`；display —— 一个 `t0` SRV 描述符表（PIXEL）+ 静态采样器 `s0`（`MIN_MAG_MIP_POINT`、`CLAMP` x3、`COMPARISON_FUNC_NEVER`、`MaxLOD = FLOAT32_MAX`、`OPAQUE_BLACK`），同样 `ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`；compute —— 2 个 `b0` 根常量（`uint width; uint height;` 组成 `ComputeParams`，8 字节）+ 一个 `u0` UAV 描述符表，`D3D12_ROOT_SIGNATURE_FLAG_NONE`。
2. 纹理（`CreateCommittedResource`，DEFAULT 堆，创建时已处于首次使用所需状态）：`offscreen` `DXGI_FORMAT_R8G8B8A8_UNORM`，带 `D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS`，初始状态 `D3D12_RESOURCE_STATE_RENDER_TARGET`；`copyTarget` `R8G8B8A8_UNORM`，无标志，初始状态 `D3D12_RESOURCE_STATE_COPY_DEST`；`depth` `DXGI_FORMAT_D32_FLOAT`，带 `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`，初始状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE`。
3. 视图：RTV 堆（1 个 CPU-only）→ `CreateRenderTargetView(offscreen)`；DSV 堆（1 个 CPU-only）→ `CreateDepthStencilView(depth)`；一个含 2 个描述符的 shader-visible SRV/UAV 堆 → 索引 0 `CreateShaderResourceView(offscreen, R8G8B8A8_UNORM)`，索引 1 `CreateUnorderedAccessView(offscreen, R8G8B8A8_UNORM, 2D, mip 0)`。几何：与 `depth_test` 相同的 8 个 `common::VertexPC` + 36 个 `uint16_t` 立方体索引，上传到 UPLOAD 堆顶点/索引缓冲。
4. 三个 PSO（`CreateGraphicsPipelineState` x2 + `CreateComputePipelineState`）：
   - scene：`NumRenderTargets = 1`，`RTVFormats[0] = R8G8B8A8_UNORM`，`DSVFormat = D32_FLOAT`，`CULL_MODE_BACK` + `FrontCounterClockwise = TRUE`，`DepthEnable = TRUE`，`DepthWriteMask = ALL`，`DepthFunc = LESS`，blend 关闭，输入布局 `VertexPC`；`resource_states_scene.vs.cso` / `.ps.cso`。
   - display：`NumRenderTargets = 1`，`RTVFormats[0] = d3d12::Context::kBackBufferFormat`，`DSVFormat = DXGI_FORMAT_UNKNOWN`，深度关闭，`CULL_MODE_NONE`，空输入布局；`resource_states_display.vs.cso` / `.ps.cso`。
   - compute：`CS = resource_states_compute.cs.cso`，compute 根签名。
5. 每帧（`ResourceStatesDemo.h`）：帧开始时后备缓冲做一次 `PRESENT -> RENDER_TARGET`（两个 display pass 都画到它上面）。
   - PASS 1：`OMSetRenderTargets(1, &offscreenRtv, FALSE, &depthDsv)`，`ClearRenderTargetView(offscreenRtv, common::kClearColor)`，`ClearDepthStencilView(depthDsv, DEPTH, 1.0f, 0)`，scene 根签名 + PSO，`SetGraphicsRoot32BitConstants(0, 16, &transform, 0)`，变换使用 `depth_test` 相机（`world = RotateY(t*0.8) * RotateX(t*0.48)`、`LookAt({2.6,2.0,3.4} -> origin)`、`Perspective(0.9, aspect, 0.1, 100)`、`mvp = P * V * W`），`IASetVertexBuffers`，`IASetIndexBuffer`，`DrawIndexedInstanced(36, 1, 0, 0, 0)`。
   - TRANSITION 1 通过 `Transition(...)`（先打印 `[STATE]`，再对 `RESOURCE_BARRIER_ALL_SUBRESOURCES` 发一个 `D3D12_RESOURCE_BARRIER_TYPE_TRANSITION`）：`RENDER_TARGET -> PIXEL_SHADER_RESOURCE`；`ClearRenderTargetView(backBufferRtv, kClearColor)`；`DrawDisplay`：`OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr)`，display 根签名 + PSO，`SetDescriptorHeaps(1, &srvUavHeap)`，`SetGraphicsRootDescriptorTable(0, OffscreenSrvTableHandle())`，`IASetPrimitiveTopology(TRIANGLELIST)`，`DrawInstanced(3, 1, 0, 0)`。
   - TRANSITION 2：`PIXEL_SHADER_RESOURCE -> COPY_SOURCE`；`CopyTextureRegion(&dstLocation /* copyTarget, subresource 0 */, 0, 0, 0, &srcLocation /* offscreen, subresource 0 */, nullptr)`。
   - TRANSITION 3：`COPY_SOURCE -> UNORDERED_ACCESS`；compute 根签名 + PSO，`SetComputeRoot32BitConstants(0, 2, &computeParams, 0)`，`SetComputeRootDescriptorTable(1, OffscreenUavTableHandle())`，`Dispatch((width + 7) / 8, (height + 7) / 8, 1)`；然后对 `offscreen` 发一个 `D3D12_RESOURCE_BARRIER_TYPE_UAV`（不打印 `[STATE]` 行）。
   - TRANSITION 4：`UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE`；再次 `DrawDisplay`（同一个 display PSO 和描述符，覆盖后备缓冲——捕获到的帧就是调色后的结果）。
   - TRANSITION 5：`PIXEL_SHADER_RESOURCE -> RENDER_TARGET`；后备缓冲 `RENDER_TARGET -> PRESENT`；`Close()` + `EndFrame(slot, cmdList)`。
6. `Shutdown` —— ComPtrs 释放三个 PSO、三个根签名、RTV/DSV/SRV-UAV 堆、三张纹理和立方体缓冲；runner 在此之前会调用 `WaitForGpu()`。

## Vulkan 关键步骤

1. **场景 render pass**（`CreateSceneRenderPass`）—— 两个附件：0 `offscreen` `VK_FORMAT_R8G8B8A8_UNORM`（`loadOp = CLEAR`、`storeOp = STORE`、`initialLayout = finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`），1 深度 `VK_FORMAT_D32_SFLOAT`（`CLEAR`、`STORE`、`DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，从不变化）；一个 subpass，含一个颜色引用和深度引用；subpass 依赖 `EXTERNAL -> 0` 与 `0 -> EXTERNAL`，覆盖 `COLOR_ATTACHMENT_OUTPUT` / `LATE_FRAGMENT_TESTS`。
2. **目标**（`CreateTargets`）—— `offscreen`：`VK_FORMAT_R8G8B8A8_UNORM`，`usage = COLOR_ATTACHMENT_BIT | SAMPLED_BIT | TRANSFER_SRC_BIT | STORAGE_BIT`，创建时 `VK_IMAGE_LAYOUT_UNDEFINED`，同一张图像创建三个视图对应 D3D12 的 RTV/SRV/UAV 拆分：`m_offscreenAttachmentView`（framebuffer）、`m_offscreenSampledView`（display 描述符）、`m_offscreenStorageView`（compute 描述符）。`copyTarget`：`VK_FORMAT_R8G8B8A8_UNORM`，`usage = TRANSFER_DST_BIT`，`VK_IMAGE_LAYOUT_UNDEFINED`，完全不创建视图（从不采样也从不作渲染目标）。`depth`：`VK_FORMAT_D32_SFLOAT`，`usage = DEPTH_STENCIL_ATTACHMENT_BIT`，`DEPTH` aspect 视图。一个 framebuffer `{offscreen attachment view, depth view}`。一次性命令缓冲做 `offscreen UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL`、`copyTarget UNDEFINED -> TRANSFER_DST_OPTIMAL`、`depth UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，随后 `queueWaitIdle`。
3. **几何**（`CreateGeometryBuffers`）—— 8 × `common::VertexPC`（192 字节）放 `VERTEX_BUFFER_BIT` + 36 个 `uint16_t` 放 `INDEX_BUFFER_BIT`，`HOST_VISIBLE | HOST_COHERENT`（D3D12：UPLOAD 堆）。
4. **采样器**（`CreateSampler`）—— `magFilter = minFilter = VK_FILTER_NEAREST`，`mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST`，`addressModeU/V/W = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE`，关闭 anisotropy，无 compare，`minLod = 0`，`maxLod = FLT_MAX`——与 D3D12 静态 `s0` 对应。
5. **两个描述符集布局、一个池、两个集**（`CreateDescriptorResources`）—— display 布局：binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` + binding 1 `VK_DESCRIPTOR_TYPE_SAMPLER`，`FRAGMENT` 阶段（`[[vk::binding(0, 0)]] Texture2D<float4> gSource : register(t0)` 与 `[[vk::binding(1, 0)]] SamplerState gSampler : register(s0)`）；compute 布局：binding 0 `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE`，`COMPUTE` 阶段（`[[vk::binding(0, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> gTarget : register(u0)`）；池 `maxSets = 2`。在 `Init` 中写一次：display 集 = `imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` 的采样视图 + 采样器；compute 集 = `imageLayout = VK_IMAGE_LAYOUT_GENERAL` 的存储视图。这里**不使用 `COMBINED_IMAGE_SAMPLER`**——HLSL 分别声明 `t0` / `s0`，两个 binding 一一对应。
6. **三条管线**（`CreatePipelines`），负高度 viewport（`viewport.y = height`，`height = -height`）：
   - scene：绑定 `m_sceneRenderPass`；顶点 binding 0 步长 24 + `common::VertexPCAttributes()`；`CULL_MODE_BACK_BIT` + `COUNTER_CLOCKWISE`；深度测试/写入开启，`COMPARE_OP_LESS`；一个 blend 附件关闭；布局：`setLayoutCount = 0`，一个 `VkPushConstantRange{ VERTEX, 0, 64 }`；`resource_states_scene.vs.spv` / `.ps.spv`。
   - display：绑定 `m_context->RenderPass()`（VkContext 的 swapchain render pass：`initialLayout UNDEFINED`、`loadOp CLEAR`、`finalLayout PRESENT_SRC_KHR`）；空顶点输入；`CULL_MODE_NONE`；无深度；布局：`setLayoutCount = 1`（`m_displaySetLayout`），无 push constants；`resource_states_display.vs.spv` / `.ps.spv`。
   - compute：`vkCreateComputePipelines`，`VkComputePipelineCreateInfo{ stage = { COMPUTE, "main", resource_states_compute.cs.spv } }`，布局：`setLayoutCount = 1`（`m_computeSetLayout`），一个 `VkPushConstantRange{ COMPUTE, 0, 8 }`。
7. **每帧**（`ResourceStatesDemo.h` 中的 `RenderFrame`）—— `frame = context.BeginFrame()`，`vkBeginCommandBuffer`：
   - PASS 1：`VkRenderPassBeginInfo{ m_sceneRenderPass, m_sceneFramebuffer, 2 clears (kClearColor, depth 1.0) }` → `vkCmdBeginRenderPass` → 绑定 scene 管线 → `vkCmdPushConstants(..., VERTEX, 0, 64, &transform)` → `vkCmdBindVertexBuffers` → `vkCmdBindIndexBuffer(UINT16)` → `vkCmdDrawIndexed(36, 1, 0, 0, 0)` → `vkCmdEndRenderPass`。
   - `Transition(...)` 辅助函数 = `LOG_INFO("[STATE] %s: %s -> %s", ...)` 使用 `ResourceStatesResources::LayoutName(...)` + `RecordColorTransition(...)`（即对 `COLOR` aspect、单 mip/层发 `vkCmdPipelineBarrier` + 一个 `VkImageMemoryBarrier`）。TRANSITION 1：`COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL`（src `COLOR_ATTACHMENT_OUTPUT`/`COLOR_ATTACHMENT_WRITE` → dst `FRAGMENT_SHADER`/`SHADER_READ`）；`DrawDisplay`：`vkCmdBeginRenderPass(context.RenderPass(), context.Framebuffer(frame.imageIndex), 1 clear kClearColor)` → 绑定 display 管线 → 绑定 display 描述符集 → `vkCmdDraw(3, 1, 0, 0)` → `vkCmdEndRenderPass`。（这个 display 函数被两次显示共用；render pass 的 `CLEAR` 只是再次清空后备缓冲。）
   - TRANSITION 2：`SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL`（src `FRAGMENT_SHADER`/`SHADER_READ` → dst `TRANSFER`/`TRANSFER_READ`）；`vkCmdCopyImage(cmd, offscreen, TRANSFER_SRC_OPTIMAL, copyTarget, TRANSFER_DST_OPTIMAL, 1, &region)`，`region = { COLOR, mip 0, layer 0, {0,0,0}, {w,h,1} }`。
   - TRANSITION 3：`TRANSFER_SRC_OPTIMAL -> GENERAL`（src `TRANSFER`/`TRANSFER_READ` → dst `COMPUTE_SHADER`/`SHADER_READ | SHADER_WRITE`）；绑定 compute 管线、绑定 compute 描述符集，`vkCmdPushConstants(..., COMPUTE, 0, 8, &computeParams)`，`vkCmdDispatch((width + 7) / 8, (height + 7) / 8, 1)`；随后发 `VkMemoryBarrier{ SHADER_WRITE, SHADER_READ }`，阶段从 `COMPUTE_SHADER` 到 `FRAGMENT_SHADER`（不打印 `[STATE]` 行）。
   - TRANSITION 4：`GENERAL -> SHADER_READ_ONLY_OPTIMAL`（src `COMPUTE_SHADER`/`SHADER_WRITE` → dst `FRAGMENT_SHADER`/`SHADER_READ`）；再次 `DrawDisplay`。
   - TRANSITION 5：`SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL`（src `FRAGMENT_SHADER`/`SHADER_READ` → dst `COLOR_ATTACHMENT_OUTPUT`/`COLOR_ATTACHMENT_WRITE`）。
   - `vkEndCommandBuffer` → `context.EndFrame(frame)`（提交 + present；后备缓冲的转换由 VkContext 的 render pass 处理）。
8. `Shutdown` —— 严格按创建逆序释放：三条管线、三个管线布局、描述符池（释放两个集）、两个集布局、采样器、顶点/索引缓冲 + 内存、场景 framebuffer、深度视图/图像/内存、offscreen 附件/采样/存储视图 + 图像/内存、copyTarget 图像/内存、场景 render pass；runner 会调用 `WaitIdle()` 并在之后关闭 context。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 离屏目标 | `CreateCommittedResource` `R8G8B8A8_UNORM`（`ALLOW_RENDER_TARGET \| ALLOW_UNORDERED_ACCESS`），初始 `RENDER_TARGET`；RTV + SRV + UAV 描述符 | `VkImage` `VK_FORMAT_R8G8B8A8_UNORM`（`COLOR_ATTACHMENT_BIT \| SAMPLED_BIT \| TRANSFER_SRC_BIT \| STORAGE_BIT`）+ 附件 / 采样 / 存储视图；`CreateTargets` 中做一次 `UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL` |
| 拷贝目标 | `R8G8B8A8_UNORM` `FLAG_NONE`，创建于 `COPY_DEST`，从不转换 | `VK_FORMAT_R8G8B8A8_UNORM` `TRANSFER_DST_BIT`，无视图，`CreateTargets` 中做一次 `UNDEFINED -> TRANSFER_DST_OPTIMAL`，从不转换 |
| 深度目标 | `D32_FLOAT` `ALLOW_DEPTH_STENCIL`，创建于 `DEPTH_WRITE`，从不转换 | `VK_FORMAT_D32_SFLOAT` `DEPTH_STENCIL_ATTACHMENT_BIT`，做一次 `UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，从不转换 |
| 场景 pass | `OMSetRenderTargets(1, &offscreenRtv, FALSE, &depthDsv)`，`ClearRenderTargetView` + `ClearDepthStencilView(1.0f)` | 带颜色 + 深度附件的 `VkRenderPass`，`VkClearValue[2]`，`loadOp = CLEAR` |
| 状态转换 | `ResourceBarrier` 带 `D3D12_RESOURCE_BARRIER_TYPE_TRANSITION`（`StateBefore` → `StateAfter`，`ALL_SUBRESOURCES`） | `vkCmdPipelineBarrier` + `VkImageMemoryBarrier`（`oldLayout` → `newLayout`，`srcAccessMask` / `dstAccessMask`，`COLOR` aspect），通过 `RecordColorTransition` |
| T1（渲染 → 采样） | `RENDER_TARGET -> PIXEL_SHADER_RESOURCE` | `COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` |
| T2（采样 → 拷贝） | `PIXEL_SHADER_RESOURCE -> COPY_SOURCE` | `SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL` |
| T3（拷贝 → 计算） | `COPY_SOURCE -> UNORDERED_ACCESS` | `TRANSFER_SRC_OPTIMAL -> GENERAL` |
| T4（计算 → 采样） | `UNORDERED_ACCESS -> PIXEL_SHADER_RESOURCE` | `GENERAL -> SHADER_READ_ONLY_OPTIMAL` |
| T5（采样 → 渲染） | `PIXEL_SHADER_RESOURCE -> RENDER_TARGET` | `SHADER_READ_ONLY_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL` |
| 拷贝 | `CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, nullptr)`（两端都是 `TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX` 0） | `vkCmdCopyImage(cmd, offscreen, TRANSFER_SRC_OPTIMAL, copyTarget, TRANSFER_DST_OPTIMAL, 1, &region)` |
| 计算 UAV | `SetComputeRootDescriptorTable(1, OffscreenUavTableHandle())`（`CreateUnorderedAccessView`，`R8G8B8A8_UNORM`） | 描述符集 0 binding 0 `STORAGE_IMAGE`（`m_offscreenStorageView`，`imageLayout = VK_IMAGE_LAYOUT_GENERAL`） |
| 计算常量 | 2 个 `b0` 根常量（`SetComputeRoot32BitConstants(0, 2, &params, 0)`） | 8 字节 push constants，`VK_SHADER_STAGE_COMPUTE_BIT` |
| Dispatch | `Dispatch((w + 7) / 8, (h + 7) / 8, 1)` | `vkCmdDispatch((w + 7) / 8, (h + 7) / 8, 1)`（1280x720 下同为 160 x 90 x 1） |
| Dispatch 后屏障 | 对 `offscreen` 发 `D3D12_RESOURCE_BARRIER_TYPE_UAV` | `VkMemoryBarrier{ SHADER_WRITE -> SHADER_READ }`，`COMPUTE_SHADER -> FRAGMENT_SHADER`（无布局变化，不打印 `[STATE]` 行） |
| Display 输入 | display 根签名：`t0` SRV 描述符表 + 静态采样器 `s0`（POINT、CLAMP） | 描述符集 0：binding 0 `SAMPLED_IMAGE`（`imageLayout = SHADER_READ_ONLY_OPTIMAL`）+ binding 1 `SAMPLER` |
| Display 管线 | `RTVFormats[0] = kBackBufferFormat`，`DSVFormat = UNKNOWN`，深度关闭，`CULL_MODE_NONE`，空输入布局 | `m_context->RenderPass()`（swapchain 格式，`PRESENT_SRC_KHR`），深度关闭，`CULL_MODE_NONE`，空顶点输入 |
| Display 绘制 | `DrawInstanced(3, 1, 0, 0)` 两次 | `vkCmdDraw(3, 1, 0, 0)` 两次 |
| 场景常量 | 16 个 `b0` 根常量（`TransformData { mvp }`，64 字节） | 64 字节 push constants，`VK_SHADER_STAGE_VERTEX_BIT` |
| 后备缓冲 | 帧开始手动 `PRESENT -> RENDER_TARGET`，帧结束 `RENDER_TARGET -> PRESENT` | 由 `m_context->RenderPass()`（`initialLayout UNDEFINED`、`finalLayout PRESENT_SRC_KHR`）+ `context.EndFrame` 处理 |
| `[STATE]` 日志名 | `ResourceStatesDemo.h` 中的 `StateName(D3D12_RESOURCE_STATES)` | `ResourceStatesResources::LayoutName(VkImageLayout)` |
| 清理 | `Shutdown` 中 ComPtrs | `vkDestroyPipeline` x3、`vkDestroyPipelineLayout` x3、`vkDestroyDescriptorPool`、`vkDestroyDescriptorSetLayout` x2、`vkDestroySampler`、缓冲 + 内存、framebuffer、深度视图/图像/内存、offscreen 视图/图像/内存、copyTarget 图像/内存、`vkDestroyRenderPass` |

## 踩坑

- **Vulkan validation："layout of image ... is COLOR_ATTACHMENT_OPTIMAL, but descriptor expects SHADER_READ_ONLY_OPTIMAL"（或说 storage image 在 `vkCmdDispatch` 时布局不对）** —— render pass 只改变**它自己**附件的布局，而且只在 pass 期间有效。`offscreen` 是场景 pass 的附件，但之后又作采样图像 / 传输源 / 存储图像，因此五次转换全都是显式在 CPU 录制阶段写入的屏障：前面的 T1-T4，以及闭合的 T5（恢复 `COLOR_ATTACHMENT_OPTIMAL`，让下一帧场景 pass 的 `initialLayout` 再次成立）。描述符的 `imageLayout` 必须等于使用时图像的实际布局：display 集是 `SHADER_READ_ONLY_OPTIMAL`，compute 集是 `GENERAL`。
- **Vulkan validation："the storage image descriptor ... is accessed by a OpTypeImage that has a Format operand Rgba32f ... which doesn't match the VkImageView format (VK_FORMAT_R8G8B8A8_UNORM)"** —— dxc 的 SPIR-V 后端把普通 `RWTexture2D<float4>` 标为 `Rgba32f`，而宿主视图是 RGBA8。修复方式（`compute_plasma.hlsl` 已经这么写）是在 `resource_states_compute.hlsl` 的 `#if defined(SPIRV_PUSH_CONSTANTS)` 分支给 binding 加 `[[vk::image_format("rgba8")]]` → SPIR-V 图像格式 `Rgba8`。不加时在这个 GPU 上 shader 仍「能跑」，但 validation 会报警，而且 compute 写入在规范上未定义。D3D12 分支不受影响。
- **D3D12 debug layer："resource state ... not compatible with ... PIXEL_SHADER_RESOURCE" / "COPY_SOURCE" / "UNORDERED_ACCESS"** —— 每次使用之前都必须从资源真实所在状态做转换（`StateBefore` 必须匹配上一次的 `StateAfter`，包括闭合的 T5）。忘掉闭合转换时，错误出现在**下一帧**的场景 pass（`RENDER_TARGET`），而不是当前帧——典型的「只跑一帧没问题」bug。`Dispatch` 之后忘掉 `UAV` 屏障会单独报错（UAV 与 SRV 之间的 write-after-read / read-after-write hazard），它不属于状态转换。
- **「compute 调色看不见 / 画面等于 display 1」** —— dispatch 与最终显示之间的内存屏障负责发布 storage image 写入。D3D12 上是 `D3D12_RESOURCE_BARRIER_TYPE_UAV`；Vulkan 上是 `VkMemoryBarrier{ SHADER_WRITE -> SHADER_READ }`，阶段 `COMPUTE_SHADER` → `FRAGMENT_SHADER`（本 demo 用整条命令的内存屏障，因为随后的 T4 图像屏障只负责布局变化；两者都保留，代码结构与 D3D12 成对）。省掉任一个都是竞态，哪怕快 GPU 碰巧显示正确颜色。
- **为什么 `copyTarget` 从不出现在 `[STATE]` 行里？** —— 它在唯一状态中创建（D3D12 的 `COPY_DEST`；Vulkan 在 `Init` 一次性屏障之后的 `TRANSFER_DST_OPTIMAL`），之后没有任何操作碰它。它的存在是为了展示循环中间的拷贝步骤；如果之后的 pass 要采样它，就需要自己的转换对——那也就不再与 D3D12 日志一致。
- **`vkCmdCopyImage` 的 region vs `CopyTextureRegion`** —— Vulkan 拷贝显式写明布局（`TRANSFER_SRC_OPTIMAL` / `TRANSFER_DST_OPTIMAL`），必须与屏障留下的图像布局一致；D3D12 拷贝只接受子资源索引（状态记录在资源上）。两端都是 `extent = {width, height, 1}`、`aspectMask = COLOR`、mip 0、layer 0。
- **两个 display pass，共用一个 render pass 对象** —— Vulkan 的 display pass 对 display 1 和最终显示都用 `m_context->RenderPass()`。它的 `loadOp = CLEAR` 会在同一命令缓冲里第二次清后备缓冲；无害，因为全屏三角形铺满整个 viewport，第二次 pass 才是留在屏幕（以及 `--screenshot`）上的调色画面。D3D12 的清屏是显式的（`ClearRenderTargetView(backBufferRtv, kClearColor)` 只在 display 1 前做）——最终显示直接覆盖。
- **五条 `[STATE]` 行是在录制时打印的，不是执行时** —— 两个后端的日志调用都紧挨着 `Transition(...)` 里的屏障调用，所以 `--frames 30` 按时帧顺序正好打印 30 × 5 = 150 行，D3D12 与 Vulkan 数量一致，只有名字不同（D3D12 状态 vs Vulkan 布局）。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 仅 Vulkan 的 validation layer 警告，来自 `vk::Context` 零初始化标志；共享白名单上的已知误报（`scripts/known-warnings.txt`、`docs/verification.md`），不是本 demo 的缺陷（与所有其他 Vulkan demo 相同）。
- **`--freeze-time` 只固定动画** —— 立方体姿态由 `info.time` 决定；目标和状态循环反正每帧都跑。只在比较截图时对两个后端使用 `--freeze-time 0.723`。

## 验证

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（T52 worktree 内 `build.bat clean t52v1` / `build.bat t52v1`） | PASS —— `d3d12_resource_states` 链接成功（Build OK） | PASS —— `vulkan_resource_states` 由 CMake `EXISTS` glob 拾取 `source/resource_states/vulkan/*` 并链接成功（Build OK） |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单内 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| `[STATE]` 行数（`--frames 120`） | 600 = 120 × 5，每帧固定五行顺序 | 600 = 120 × 5，每帧固定五行顺序（Vulkan 布局名） |
| 设置日志行 | `[INFO] [ResourceStates] offscreen 1280x720 R8G8B8A8_UNORM (RT+UAV, initial RENDER_TARGET), copyTarget R8G8B8A8_UNORM (COPY_DEST), depth D32_FLOAT (DEPTH_WRITE); 1 RTV, 1 DSV, 2 SRV/UAV descriptors` | `[INFO] [ResourceStates] offscreen 1280x720 R8G8B8A8_UNORM (RT+UAV+sampled+transfer src, initial COLOR_ATTACHMENT_OPTIMAL), copyTarget R8G8B8A8_UNORM (TRANSFER_DST_OPTIMAL), depth D32_SFLOAT (DEPTH_STENCIL_ATTACHMENT_OPTIMAL); attachment/sampled/storage views + depth view, POINT+CLAMP sampler` |
| 管线日志行 | `[INFO] PSO created (scene -> offscreen R8G8B8A8_UNORM + D32_FLOAT depth; display -> back buffer, 1 SRV + POINT/CLAMP sampler; compute -> u0 UAV, 8x8 groups)` | `[INFO] VkPipeline created (scene -> offscreen R8G8B8A8_UNORM + D32_SFLOAT depth; display -> back buffer, 1 sampled image + POINT/CLAMP sampler; compute -> storage image, 8x8 groups)` |
| 最后日志行（`--frames 120`） | `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--self-test`（`--frames 30 --freeze-time 0.723 --self-test`） | PASS —— `[INFO] [self-test] PASS: 170120 pixels differ from the clear color`（exit 0） | PASS —— `[INFO] [self-test] PASS: 170120 pixels differ from the clear color`（exit 0） |
| 截图比较（`ΔRGB ≤ 8`；两端 `--frames 30 --freeze-time 0.723 --screenshot`） | 1280x720 PPM P6，2,764,816 字节，SHA-256 `FC78FF1706EC33D0236D396926F9D79D742E5E15EB6D907CB7C391AA8977BF79` | **逐字节一致** —— 0 个差异像素，相同 SHA-256 与大小 —— **PASS** |
| 门禁 `scripts/verify.ps1 -SkipBuild -BuildTag t52v1` | `d3d12_resource_states` 0 err / 0 bad warn —— PASS（2.5 s）；pair `resource_states` `BeyondTol 0.000%`、`MaxDelta 0` —— PASS | `vulkan_resource_states` 0 err / 0 bad warn —— PASS（2.5 s）；同一 pair 行 |

当前门禁基线（30 个目标 / 13 个像素对 / 3 个功能检查，master@a1a19e8，2026-12-30 实测）见 [verification.md](verification.md)。

结果：PASS —— 两端均可构建，120 帧运行 exit 0、零 `[ERROR]`，仅白名单 Vulkan swapchain 警告，各 600 行 `[STATE]`（每帧五行、顺序相同），自检报告相同的 170,120 个非清屏像素，冻结截图在 D3D12 与 Vulkan 之间逐字节一致。工具：`scripts/verify.ps1` 构建表中每个 demo 并运行 `--frames 120`；基线位于 [verification.md](verification.md)。

---

### 提交前自查清单

- [x] 标题完全一致：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / D3D12 ↔ Vulkan 对照表 / 踩坑 / 验证。
- [x] demo 名与目录 `source/resource_states/`、shader set `resource_states_scene.hlsl` + `resource_states_display.hlsl` + `resource_states_compute.hlsl`、目标 `d3d12_resource_states` / `vulkan_resource_states` 匹配。
- [x] 页面中每个 API 名都在源码中原样出现。
- [x] 验证数字抄自真实运行，不是估算。
- [x] `docs/learning-path.md` 链接本页并列出该 demo。（本次改动已更新。）