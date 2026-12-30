# 学习路线 —— D3D12 与 Vulkan 对照

> **zh 分支语言策略**
>
> - **代码**：注释用中文；标识符、API 名、宏、结构体名、日志文本与命令行参数一律保留英文。
> - **文档**：`docs/*.md` 正文用中文，但 API 名、宏、结构体名、函数名和文件名保留英文原样。
> - **命令与产物路径**：与 `master` 完全一致（`build.bat clean`、`out/debug/bin/...`、`out/<tag>/debug/...`、`scripts/verify.ps1` 等），不设 zh 专属目录。
> - **基线同步**：本分支整体对齐 `master` 基线（公共骨架、CMake、`build.bat`、`scripts` 与 docs）；逐 demo 中文注释与中文文档正文正在按批次补齐。

本页是仓库的地图。下面每个主题都以**一对可执行文件**发布——`d3d12_<demo>.exe` 和 `vulkan_<demo>.exe`——使用同一份 HLSL 着色器和同一套命令行参数完成同样的事，因此可以逐行并排阅读两个 API。

前两个 demo 的共享设计与构建配置见 [graphics-pipeline-notes.md](graphics-pipeline-notes.md)。每个 demo 还有自己的页面 `docs/<demo>.md`，按 [_demo-template.md](_demo-template.md) 编写。

## 如何使用这条路线

1. **跑起来。** 每个可执行文件都接受 `--frames N`（渲染 N 帧后以 0 退出），因此任何 demo 都可以用脚本检查，无需操作鼠标：

   ```powershell
   .\out\debug\bin\d3d12_depth_test.exe --frames 120
   .\out\debug\bin\vulkan_depth_test.exe --frames 120
   ```

2. **对照阅读两份源码。** `source/<demo>/d3d12/main.cpp` 与 `source/<demo>/vulkan/main.cpp` 按相同的函数顺序和字段名编写；`shaders/<demo>.hlsl` 中的 HLSL 被 `dxc` 编译两次（D3D12 用 DXIL，Vulkan 用 SPIR-V）。
3. **阅读 `docs/<demo>.md`。** 它列出 demo 展示什么、D3D12 与 Vulkan 的分步操作、逐字段对照表以及踩坑（「踩坑」一节）。
4. **比较结果。** 两个窗口应看起来完全一致（相同的清屏色、相同的几何、相同的动画速度）。每个 demo 页面的「验证」一节记录 `--frames 120` 运行结果和截图比较。

## 基础（已在仓库中）

| Demo | 教授内容 | 文档 |
| --- | --- | --- |
| `min_triangle` | Instance → device → swap chain → render pass/PSO → 绘制 → 释放。顶点由 `SV_VertexID` 生成，因此还没有缓冲。 | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) |
| `resource_binding` | 资源入口：root signature ↔ pipeline layout + descriptor set layout；顶点缓冲；常量缓冲（CBV ↔ UBO）；根常量 ↔ push constants；描述符堆 ↔ descriptor set。 | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) |

## Demo 顺序

按批次分组。批次内各 demo 相互独立；跨批次时每个 demo 只依赖前面介绍过的概念（尤其是共享骨架：`common/DemoRunner.h`、`common/CommonMath.h`、`common/Vertex.h`）。

### 批次 1 —— 几何与纹理

| # | Demo | 一句话概念 | D3D12 ↔ Vulkan 要点 |
| --- | --- | --- | --- |
| 1 | `depth_test` | 带索引的立方体（MVP 变换、背面剔除），使用真正的深度缓冲，被遮挡的面由硬件剔除。 | 索引缓冲（`IASetIndexBuffer` ↔ `vkCmdBindIndexBuffer`）、深度缓冲（`ID3D12Resource` + DSV ↔ `VkImage` + `VkImageView` 作为深度附件）、PSO 中的深度模板状态（`DepthEnable/DepthFunc` ↔ `VkPipelineDepthStencilStateCreateInfo`）、`ClearDepthStencilView` ↔ 深度附件 `loadOp = CLEAR`、剔除/绕序（`CullMode = BACK` + `FrontCounterClockwise = TRUE` ↔ `cullMode = BACK` + `frontFace = COUNTER_CLOCKWISE`：负高度视口不会翻转正面的判断，两个 API 剔除相同的面 —— 推理见 [depth_test.md](depth_test.md)「踩坑」） |
| 2 | `texture_sampling` | 上传程序生成的棋盘格纹理，创建采样器，滚动 UV。不涉及图像解码器。 | 纹理资源与上传（`CopyTextureRegion` staging ↔ staging buffer + `vkCmdCopyBufferToImage` + 布局 barrier）、着色器资源视图 ↔ `VkImageView` + `VkSampler`、描述符范围类型 `SRV` + sampler ↔ `COMBINED_IMAGE_SAMPLER`、mip 链（`GenerateMips` ↔ `vkCmdBlitImage`）、采样器状态（filter/address/repeat） |

### 批次 2 —— 大量物体、离屏 pass、计算

| # | Demo | 一句话概念 | D3D12 ↔ Vulkan 要点 |
| --- | --- | --- | --- |
| 3 | `instancing` | 在一次绘制调用中绘制同一网格的 N 个实例；每个实例有自己的偏移/颜色（逐实例数据与动态更新）。 | `DrawIndexedInstanced` ↔ `vkCmdDrawIndexed(instanceCount = N)`、逐实例输入布局（`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA` ↔ `VK_VERTEX_INPUT_RATE_INSTANCE`）、逐实例数据（instance buffer 或动态索引常量缓冲 / `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`）、缓冲上传与更新 |
| 4 | `render_to_texture` | 把场景渲染到离屏颜色目标，再绘制一个全屏三角形采样它（后处理：灰度或反色）。 | 离屏颜色目标：`CreateCommittedResource` + RTV ↔ `VkImage` + `VkImageView` + framebuffer，转换前后 ↔ render pass `initialLayout`/`finalLayout` + subpass 依赖，采样结果（`SRV` ↔ `COMBINED_IMAGE_SAMPLER`），pass 之间的布局（`D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE` ↔ `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`） |
| 5 | `compute_shader` | 运行计算着色器写入缓冲（或纹理），回读到 CPU 验证，并可选择绘制出来。 | 计算管线（带 `CS` 的 `ID3D12PipelineState` ↔ 带 `VK_SHADER_STAGE_COMPUTE_BIT` 的 `VkPipeline`）、UAV ↔ storage buffer / storage image、`Dispatch` ↔ `vkCmdDispatch`、UAV barrier / memory barrier、回读缓冲 ↔ 带 `TRANSFER_DST` 的 `VkBuffer` + `vkCmdCopyBuffer` |

### 批次 3 —— 管线状态与交换链

| # | Demo | 一句话概念 | D3D12 ↔ Vulkan 要点 |
| --- | --- | --- | --- |
| 6 | `blending_msaa` | 重叠几何之间的 alpha 混合，以及带解析的 4x MSAA；过程中解释剔除和混合状态。 | 混合状态（PSO `RenderTargetBlendDesc` ↔ `VkPipelineColorBlendAttachmentState`）、MSAA 采样数与附件（`ID3D12Resource` MSAA 目标 ↔ 多采样 `VkImage`）、解析（`ResolveSubresource` ↔ `vkCmdResolveImage` 或 render-pass 自动解析）、PSO 中的 `SampleDesc` |
| 7 | `resize_swapchain_rebuild` | 让窗口可缩放，并在缩放时重建交换链、深度缓冲和视口。 | `ResizeBuffers` + 重建 RTV ↔ 等待 GPU（`vkDeviceWaitIdle`）后以 `oldSwapchain` 交接重建 `VkSwapchainKHR` / 图像视图 / framebuffer / 深度目标（保留 `VkRenderPass`、管线与管线布局）；处理 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`；缩放事件（Win32 子类 `WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE`，最小化 0x0 跳过） |

### 可选的第二条线（三批完成后再做）

| Demo | 概念 | D3D12 ↔ Vulkan 要点 |
| --- | --- | --- |
| `shadow_map` | 从光源渲染仅深度 pass，再在主 pass 中作为纹理采样 —— 把深度、渲染到纹理和采样串起来。 | 深度目标形式阴影贴图 + `SRV` ↔ 在着色器中采样深度图像（`VK_IMAGE_ASPECT_DEPTH_BIT`）、无颜色附件的阴影 pass PSO ↔ 仅深度子 pass 的 render pass、比较采样器（`SamplerComparisonState` ↔ `VK_COMPARE_OP_LESS_OR_EQUAL`） |
| `gpu_timing` | 使用时间戳测量一个 pass 的 GPU 耗时。 | 在 timestamp query heap 上 `EndQuery`/`ResolveQueryData` ↔ `vkCmdResetQueryPool` + `vkCmdWriteTimestamp` + `vkGetQueryPoolResults` / `vkCmdCopyQueryPoolResults`；tick → ms 用 `GetTimestampFrequency` ↔ `timestampPeriod` |
| `deferred_mrt` | G-buffer pass 一次绘制写两张颜色目标（albedo + 世界法线）加一张 D32 深度缓冲，随后全屏光照 pass 采样这三张图（左半边光照，右半边深度可视化）。 | 两个 RTV + `NumRenderTargets = 2` ↔ `colorAttachmentCount = 2` 的 render pass；`RENDER_TARGET`/`DEPTH_WRITE` → `PIXEL_SHADER_RESOURCE` ↔ 显式 `VkImageMemoryBarrier` `COLOR_ATTACHMENT_OPTIMAL`/`DEPTH_STENCIL_ATTACHMENT_OPTIMAL` → `SHADER_READ_ONLY_OPTIMAL`；`D32_FLOAT` 上的 `DXGI_FORMAT_R32_FLOAT` SRV ↔ `VK_FORMAT_D32_SFLOAT` 深度视图作 `SAMPLED_IMAGE` |
| `cubemap_skybox` | 程序化立方体贴图既作天空盒（全屏三角形按相机视线采样），也作旋转立方体的环境反射（`reflect(-V, N)`）；天空 pass 关闭深度，物体 pass 深度 LESS + 写入、背面剔除。 | `Texture2D DepthOrArraySize = 6` + SRV `D3D12_SRV_DIMENSION_TEXTURECUBE` ↔ `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`、`arrayLayers = 6` + `VK_IMAGE_VIEW_TYPE_CUBE`；固定 CLAMP + LINEAR 采样器；64/128 字节根常量 ↔ push constants |
| `resource_states` | 一张离屏纹理在单帧内走完整个状态循环：被渲染、被采样、被拷贝、被计算着色器 UAV 原地调色、再次采样，最后回到起始状态 —— 两个后端每帧都打印五行 `[STATE] offscreen: <from> -> <to>`。 | `ResourceBarrier` `RENDER_TARGET → PIXEL_SHADER_RESOURCE → COPY_SOURCE → UNORDERED_ACCESS → PIXEL_SHADER_RESOURCE → RENDER_TARGET` ↔ 显式 `VkImageMemoryBarrier` `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL → GENERAL → SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL`；同一 `VkImage` 的三个视图（附件 / 采样 / 存储）↔ RTV + SRV + UAV 描述符；`CopyTextureRegion` ↔ `vkCmdCopyImage`；UAV 屏障 ↔ compute→fragment `VkMemoryBarrier` |

## 跨主题对照表

完整对照表在各 demo 页面；这里列出反复出现的概念。

| 概念 | D3D12 | Vulkan |
| --- | --- | --- |
| 适配器 / 设备 | `IDXGIAdapter4`、`ID3D12Device` | `VkPhysicalDevice`、`VkDevice` |
| GPU 队列 | `ID3D12CommandQueue` | `VkQueue` |
| 命令录制 | `ID3D12GraphicsCommandList` | `VkCommandBuffer` |
| 可复用命令内存 | `ID3D12CommandAllocator` | `VkCommandPool` |
| 资源绑定契约 | root signature（`ID3D12RootSignature`） | pipeline layout（`VkPipelineLayout`）+ descriptor set layout |
| 管线状态 | `ID3D12PipelineState`（PSO） | `VkPipeline` |
| 描述符存储 | 描述符堆（`ID3D12DescriptorHeap`） | descriptor pool + descriptor set（`VkDescriptorSet`） |
| 顶点缓冲 | `IASetVertexBuffers` + `D3D12_INPUT_ELEMENT_DESC` | `vkCmdBindVertexBuffers` + `VkVertexInputBinding/AttributeDescription` |
| 索引缓冲 | `IASetIndexBuffer` | `vkCmdBindIndexBuffer` |
| 少量逐帧常量 | 根常量（`SetGraphicsRoot32BitConstants`） | push constants（`vkCmdPushConstants`） |
| 常量缓冲 | CBV / `D3D12_CONSTANT_BUFFER_VIEW_DESC` | `UNIFORM_BUFFER` 描述符 / `VkDescriptorBufferInfo` |
| 纹理访问 | SRV（`D3D12_SRV_DESC`） | `VkImageView` + `VkSampler`（`COMBINED_IMAGE_SAMPLER`） |
| 读写资源 | UAV（`D3D12_UAV_DESC`） | storage buffer / storage image（`VkDescriptorType`） |
| 颜色输出 | RTV（`ID3D12RenderTargetView`） | `VkRenderPass` + `VkFramebuffer` 中的颜色附件 |
| 深度输出 | DSV（`ID3D12DepthStencilView`） | `VkRenderPass` + `VkFramebuffer` 中的深度附件 |
| 布局 / 状态转换 | `ResourceBarrier`（`D3D12_RESOURCE_STATES`） | `VkImageMemoryBarrier` / render pass `initialLayout`–`finalLayout` |
| 清屏 | `ClearRenderTargetView`、`ClearDepthStencilView` | `VkClearValue` + 附件 `loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR` |
| CPU 等待 GPU | fence（`ID3D12Fence`） | fence（`VkFence`） |
| GPU 等待 GPU / 呈现 | fence / 队列顺序 | semaphore（`VkSemaphore`） |
| 调试 / 验证 | debug layer（`D3D12GetDebugInterface`） | validation layer（`VK_LAYER_KHRONOS_validation`） |
| MSAA 解析 | `ResolveSubresource` | `vkCmdResolveImage` 或 render-pass 解析附件 |
| 查询 / 时间戳 | `ID3D12QueryHeap` + `ResolveQueryData` | `VkQueryPool` + `vkCmdWriteTimestamp` |
| 纹理对象 + 上传 | `CreateCommittedResource` + 从 upload 堆 `CopyTextureRegion` | `VkImage` + staging `VkBuffer` + `vkCmdCopyBufferToImage` + 布局 barrier |
| 采样器状态 | sampler 描述符堆中的 `D3D12_SAMPLER_DESC` | `VkSamplerCreateInfo`（`VkSampler`） |
| 逐实例输入布局 | `D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA` + `InstanceDataStepRate` | `VK_VERTEX_INPUT_RATE_INSTANCE` + `VkVertexInputBindingDescription` |
| 离屏颜色目标 | 提交纹理上的 RTV，然后 `ResourceBarrier` 到 `PIXEL_SHADER_RESOURCE` | `VkImage` 上的第二个 `VkFramebuffer`，`initialLayout`/`finalLayout` 或显式 `VkImageMemoryBarrier` |
| 计算分发 | `Dispatch(x, y, z)` | `vkCmdDispatch(x, y, z)` |
| 计算读写纹理 | UAV（`D3D12_UAV_DESC`）+ `D3D12_RESOURCE_STATE_UNORDERED_ACCESS` | storage image（`VK_DESCRIPTOR_TYPE_STORAGE_IMAGE`）+ `VK_IMAGE_LAYOUT_GENERAL` |
| 计算 barrier 循环 | `ResourceBarrier` UAV -> UAV，以及 `UNORDERED_ACCESS` <-> `PIXEL_SHADER_RESOURCE` | `vkCmdPipelineBarrier`（`COMPUTE_SHADER` -> `COMPUTE_SHADER`，再 -> `FRAGMENT_SHADER`）+ `VkImageMemoryBarrier` |
| 混合状态（批次 3） | PSO `D3D12_RENDER_TARGET_BLEND_DESC`（`SrcBlend` / `DestBlend` / `BlendOp`） | `VkPipelineColorBlendAttachmentState` |
| MSAA 采样数（批次 3） | PSO 中的 `DXGI_SAMPLE_DESC` 加多采样资源 | `VkSampleCountFlagBits` 加多采样 `VkImage` |
| 多渲染目标（MRT） | PSO `NumRenderTargets = 2` + `RTVFormats[0..1]`，`OMSetRenderTargets(2, rtvs, FALSE, &dsv)` | `colorAttachmentCount = 2` + 两个颜色附件的 render pass，`VkPipelineColorBlendStateCreateInfo::attachmentCount = 2` |
| 深度作为纹理采样 | `D32_FLOAT` 深度资源上的 `DXGI_FORMAT_R32_FLOAT` SRV | `VK_FORMAT_D32_SFLOAT` / `DEPTH` aspect `VkImageView` 作为 `SAMPLED_IMAGE` 绑定（深度从 `.r` 返回） |
| 立方体贴图资源 + 视图（批次 5） | `Texture2D`，`DepthOrArraySize = 6` + SRV `D3D12_SRV_DIMENSION_TEXTURECUBE` | `VkImage` 带 `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`、`arrayLayers = 6` + `VkImageView` `VK_IMAGE_VIEW_TYPE_CUBE`、`layerCount = 6` |
| 立方体贴图采样器（批次 5） | 静态采样器 `s0` `D3D12_FILTER_MIN_MAG_MIP_LINEAR` + U/V/W `CLAMP` | `VkSampler` `VK_FILTER_LINEAR` + U/V/W `VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE` |
| 资源状态 / 布局循环（批次 5） | 一张纹理上的 `ResourceBarrier` `RENDER_TARGET → PIXEL_SHADER_RESOURCE → COPY_SOURCE → UNORDERED_ACCESS → PIXEL_SHADER_RESOURCE → RENDER_TARGET` | 一张 `VkImage` 上的显式 `VkImageMemoryBarrier` `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL → GENERAL → SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL`（三个视图：附件 / 采样 / 存储） |

## 状态板

状态含义：**done** = 两个后端均已实现、通过复核且门禁全绿；**in progress** = 至少一个后端仍缺失；**planned** = 尚未开始。

| Demo | 文档页 | D3D12 目标 | Vulkan 目标 | 状态 |
| --- | --- | --- | --- | --- |
| `min_triangle` | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) | `d3d12_min_triangle` | `vulkan_min_triangle` | done |
| `resource_binding` | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) | `d3d12_resource_binding` | `vulkan_resource_binding` | done |
| `depth_test` | [depth_test.md](depth_test.md) | `d3d12_depth_test` | `vulkan_depth_test` | done |
| `texture_sampling` | [texture_sampling.md](texture_sampling.md) | `d3d12_texture_sampling` | `vulkan_texture_sampling` | done |
| `instancing` | [instancing.md](instancing.md) | `d3d12_instancing` | `vulkan_instancing` | done |
| `render_to_texture` | [render_to_texture.md](render_to_texture.md) | `d3d12_render_to_texture` | `vulkan_render_to_texture` | done |
| `compute_shader` | [compute_shader.md](compute_shader.md) | `d3d12_compute_shader` | `vulkan_compute_shader` | done（Vulkan 侧在 D3D12 之后落地；两侧均通过门禁） |
| `blending_msaa` | [blending_msaa.md](blending_msaa.md) | `d3d12_blending_msaa` | `vulkan_blending_msaa` | done |
| `resize_swapchain_rebuild` | [resize_swapchain_rebuild.md](resize_swapchain_rebuild.md) | `d3d12_resize_swapchain_rebuild` | `vulkan_resize_swapchain_rebuild` | done |
| `compute_buffer_readback` | [compute_buffer_readback.md](compute_buffer_readback.md) | `d3d12_compute_buffer_readback` | `vulkan_compute_buffer_readback` | done |
| `shadow_map` | [shadow_map.md](shadow_map.md) | `d3d12_shadow_map` | `vulkan_shadow_map` | done（两个后端均已实现；`verify.ps1` 自动发现该 pair 并通过：`shadow_map` `BeyondTol 0.001%`、`MaxDelta 29` —— 921,600 像素中 6 个，已接受为已知边界，见 [verification.md](verification.md)） |
| `gpu_timing`（可选） | [gpu_timing.md](gpu_timing.md) | `d3d12_gpu_timing` | `vulkan_gpu_timing` | done（两个后端均已实现：每渲染一帧一行 `[TIMING]`，毫秒为正且有限，退出码 0，零 `[ERROR]`；`verify.ps1` 的结构化计时检查同时跑两个后端 —— `gpu_timing d3d12 120 0.085 PASS`、`gpu_timing vulkan 120 0.080 PASS` —— 不进入像素表） |
| `deferred_mrt` | [deferred_mrt.md](deferred_mrt.md) | `d3d12_deferred_mrt` | `vulkan_deferred_mrt` | done（两个后端均已实现；`verify.ps1` 自动发现该 pair 并通过：`deferred_mrt` `BeyondTol 0.000%`、`MaxDelta 0` —— 冻结截图跨后端逐字节一致） |
| `cubemap_skybox` | [cubemap_skybox.md](cubemap_skybox.md) | `d3d12_cubemap_skybox` | `vulkan_cubemap_skybox` | done（两个后端均已实现：程序化 6 面立方体贴图，天空 pass 关闭深度 + 反射立方体 pass 深度 LESS；120 帧 exit 0、零 `[ERROR]`；像素对 `0.000%` 超容差、`maxDelta 1` —— 4 个像素 ±1 LSB，见 [cubemap_skybox.md](cubemap_skybox.md)） |
| `resource_states` | [resource_states.md](resource_states.md) | `d3d12_resource_states` | `vulkan_resource_states` | done（两个后端均已实现：一张离屏纹理走 渲染目标 → 采样 → 拷贝源 → UAV → 采样 → 渲染目标，两个后端每帧五行 `[STATE]` —— `--frames 120` 共 600 行；120 帧 exit 0、零 `[ERROR]`；`verify.ps1` 自动发现该 pair 并通过：`resource_states` `BeyondTol 0.000%`、`MaxDelta 0` —— 冻结截图跨后端逐字节一致，SHA-256 `FC78FF17…97BF79`） |

只有标记为 **done** 的 demo 在 `docs/` 下有自己的页面；`min_triangle` 和 `resource_binding` 早于「每 demo 一页」的约定，因此由 [graphics-pipeline-notes.md](graphics-pipeline-notes.md) 覆盖。每行的当前门禁数字见 [verification.md](verification.md)。

**当前状态**：15 个示例（30 个目标，D3D12 + Vulkan）全部为 **done**。当前门禁（截至 master@a1a19e8，2026-12-30 实测）：`VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS` —— 30 个目标 = 15 对 demo × 2 后端；13 个像素对 = 除仅做功能检查的 `resize_swapchain_rebuild` 与仅做计时检查的 `gpu_timing` 外的所有 demo；3 个功能检查 = `resize_swapchain_rebuild`（四阶段按 demo 计 1 个）+ `compute_buffer_readback` 负向对照（计 1 个）+ `gpu_timing` 结构化计时检查（计 1 个；每帧一条 `[TIMING]` 记录、毫秒为正、均值在范围内；计时值从不跨后端或跨运行比较）。完整基线见 [verification.md](verification.md)。

## 所有 demo 遵循的约定

- **两个分支，一份内容。** `master` 是英文主线（先更新）；`zh` 是中文副线，跟随 `master`。两个分支只允许在注释、文档和日志文本上不同——代码和行为绝不能不同。
- **同一份 HLSL，同一套命令行。** 每个 `shaders/<demo>.hlsl` 被 `dxc` 编译两次；每个可执行文件支持 `--frames N`，并使用 `common/CommonConfig.h` 中的窗口尺寸、帧在途数和清屏色。
- **骨架共享，API 保持可见。** `common/DemoRunner.h` 处理窗口/循环/命令行样板（`RunDemo<Context, Demo>`）；demo 只实现 `Init`、`DrawFrame`、`Shutdown`，直接调用原生 D3D12 / Vulkan API——不在上面隐藏封装层。
- **注释解释「为什么」。** 每个不直观的步骤都说明省略它会导致什么问题，以及它对应 D3D12 ↔ Vulkan 的哪一部分。
- **验证可重复。** `scripts/verify.ps1` 用 `--frames 120` 构建并运行所有 demo，`docs/verification.md` 保存结果表；像素比较使用 `CaptureBackBuffer` 的共享截图回读。

## 跨 API 速查

- [cross-api-sync-map.md](cross-api-sync-map.md) —— 一页速查资源状态 / 图像布局、屏障、pass 边界、队列提交与 CPU-GPU 同步，每一行都指向用到它的 demo。