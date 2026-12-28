# 学习路线 —— D3D12 与 Vulkan 并排对照

本页是整个仓库的地图。下面每个主题都提供**一对可执行程序**，做的是同一件事——`d3d12_<demo>.exe`
与 `vulkan_<demo>.exe`——它们编译自同一份 HLSL，使用同一套命令行，因此可以把两套 API 并排逐行对照着读。

前两个示例的共同设计与构建方式见 [graphics-pipeline-notes.md](graphics-pipeline-notes.md)；每个示例另有
自己的页面 `docs/<demo>.md`，按 [_demo-template.md](_demo-template.md) 的模板编写。

## 怎么用这条路线

1. **先跑起来。** 每个可执行程序都支持 `--frames N`（渲染 N 帧后以退出码 0 退出），脚本里无需鼠标操作
   就能检查任意示例：

   ```powershell
   .\out\debug\bin\d3d12_depth_test.exe --frames 120
   .\out\debug\bin\vulkan_depth_test.exe --frames 120
   ```

2. **双端源码对照着读。** `source/<demo>/d3d12/main.cpp` 与 `source/<demo>/vulkan/main.cpp` 的函数顺序、
   字段命名完全一致；`shaders/<demo>.hlsl` 由 `dxc` 编译两遍（D3D12 用 DXIL，Vulkan 用 SPIR-V）。
3. **读 `docs/<demo>.md`。** 里面写了这个示例展示什么、D3D12 与 Vulkan 各自的步骤、字段级对照表，以及
   「踩坑」小节。
4. **比对结果。** 两个窗口应当看起来一模一样（清屏色、几何体、动画速度都相同）。每个示例页的「验证」
   小节记录 `--frames 120` 运行结果与截图比对结论。

## 已有基础（仓库中已就绪）

| 示例 | 学到什么 | 文档 |
| --- | --- | --- |
| `min_triangle` | 实例 → 设备 → 交换链 → 渲染通道/PSO → 绘制 → 释放。顶点由 `SV_VertexID` 生成，还没有缓冲区。 | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) |
| `resource_binding` | 资源入口：根签名 ↔ 管线布局 + 描述符集布局；顶点缓冲；常量缓冲（CBV ↔ UBO）；根常量 ↔ 推送常量（push constant）；描述符堆 ↔ 描述符集。 | [graphics-pipeline-notes.md](graphics-pipeline-notes.md) |

## 示例清单（按顺序）

清单按批次分组。同一批次内各示例互相独立；跨批次时，每个示例只依赖前面已经讲过的概念（尤其是公共脚手架
`common/DemoRunner.h`、`common/Math.h`、`common/Vertex.h`）。

### 批次 1 —— 几何与纹理

| # | 示例 | 一句话概念 | D3D12 ↔ Vulkan 对应要点 |
| --- | --- | --- | --- |
| 1 | `depth_test` | 带索引的立方体（MVP 变换、背面剔除）+ 真正的深度缓冲，让被遮挡的面由硬件剔除。 | 索引缓冲（`IASetIndexBuffer` ↔ `vkCmdBindIndexBuffer`）、深度缓冲（`ID3D12Resource` + DSV ↔ 作为深度附件的 `VkImage` + `VkImageView`）、PSO 里的深度模板状态（`DepthEnable/DepthFunc` ↔ `VkPipelineDepthStencilStateCreateInfo`）、`ClearDepthStencilView` ↔ 深度附件 `loadOp = CLEAR`、剔除与绕序（`CullMode = BACK` + `FrontCounterClockwise = TRUE` ↔ `cullMode = BACK` + `frontFace = COUNTER_CLOCKWISE`：负高度视口不翻转正反面，两端剔除的是同一批面；推导见 [depth_test.md](depth_test.md) 的「踩坑」） |
| 2 | `texture_sampling` | 上传一张程序化生成的棋盘格纹理，创建采样器，让 UV 滚动起来；不引入任何图片解码库。 | 纹理资源与上传（`CopyTextureRegion` 暂存 ↔ 暂存缓冲 + `vkCmdCopyBufferToImage` + 布局屏障）、着色器资源视图 ↔ `VkImageView` + `VkSampler`、描述符范围类型 `SRV` + 采样器 ↔ `COMBINED_IMAGE_SAMPLER`、mip 链（`GenerateMips` ↔ `vkCmdBlitImage`）、采样器状态（过滤/寻址/重复） |

### 批次 2 —— 多物体、离屏通道与计算

| # | 示例 | 一句话概念 | D3D12 ↔ Vulkan 对应要点 |
| --- | --- | --- | --- |
| 3 | `instancing` | 一次绘制调用画出同一网格的 N 个实例，每个实例有自己的偏移/颜色（每实例数据与动态更新）。 | `DrawIndexedInstanced` ↔ `vkCmdDrawIndexed(instanceCount = N)`、每实例输入布局（`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA` ↔ `VK_VERTEX_INPUT_RATE_INSTANCE`）、每实例数据（实例缓冲，或动态索引的常量缓冲 / `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`）、缓冲上传与更新 |
| 4 | `render_to_texture` | 先把场景渲染到离屏颜色目标，再画一个全屏三角形采样它（后处理：灰阶或反色）。 | 离屏颜色目标：`CreateCommittedResource` + RTV ↔ `VkImage` + `VkImageView` + 帧缓冲；绘制前后的状态切换（`Transition`）↔ 渲染通道的 `initialLayout`/`finalLayout` + 子通道依赖；采样结果（`SRV` ↔ `COMBINED_IMAGE_SAMPLER`）；两个通道之间的布局（`D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE` ↔ `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`） |
| 5 | `compute_shader` | 运行计算着色器把结果写入缓冲（或纹理），回读到 CPU 做校验，也可以直接画出来。 | 计算管线（带 `CS` 的 `ID3D12PipelineState` ↔ `VK_SHADER_STAGE_COMPUTE_BIT` 的 `VkPipeline`）、UAV ↔ 存储缓冲 / 存储图像、`Dispatch` ↔ `vkCmdDispatch`、UAV 屏障 / 内存屏障、回读缓冲 ↔ `TRANSFER_DST` 的 `VkBuffer` + `vkCmdCopyBuffer` |

### 批次 3 —— 管线状态与交换链

| # | 示例 | 一句话概念 | D3D12 ↔ Vulkan 对应要点 |
| --- | --- | --- | --- |
| 6 | `blending_msaa` | 重叠几何体之间的 Alpha 混合，以及 4x MSAA + 解析（resolve）；顺带讲清剔除与混合状态。 | 混合状态（PSO 的 `RenderTargetBlendDesc` ↔ `VkPipelineColorBlendAttachmentState`）、MSAA 采样数与附件（`ID3D12Resource` MSAA 目标 ↔ 多重采样的 `VkImage`）、解析（`ResolveSubresource` ↔ `vkCmdResolveImage` 或渲染通道自动解析）、PSO 里的 `SampleDesc` |
| 7 | `resize_swapchain_rebuild` | 让窗口可以缩放，并在缩放时重建交换链、深度缓冲与视口。 | `ResizeBuffers` + 重建 RTV ↔ 等 GPU 空闲（`vkDeviceWaitIdle`）后重建 `VkSwapchainKHR` / 图像视图 / 渲染通道 / 帧缓冲；处理 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` 对比 `DXGI_ERROR_*`；缩放事件（`WM_SIZE` ↔ `glfwSetFramebufferSizeCallback`） |

### 可选二线（三批全部完成后再考虑）

| 示例 | 概念 | D3D12 ↔ Vulkan 对应要点 |
| --- | --- | --- |
| `shadow_map` | 从光源视角先渲染一遍只写深度的通道，再在主通道里把它当纹理采样——把深度、离屏渲染与纹理采样串起来。 | 阴影贴图作为深度目标 + `SRV` ↔ 在着色器里采样深度图像（`VK_IMAGE_ASPECT_DEPTH_BIT`）；无颜色附件的阴影通道 PSO ↔ 只有深度附件的子通道；比较采样器（`SamplerComparisonState` ↔ `VK_COMPARE_OP_LESS_OR_EQUAL`） |
| `gpu_timing` | 用时间戳测量一个通道的 GPU 耗时。 | 在时间戳查询堆上 `EndQuery`/`ResolveQueryData` ↔ `vkCmdWriteTimestamp` + `vkGetQueryPoolResults` / `vkCmdCopyQueryPoolResults` |

## 跨主题概念对照表

完整的对照表在各示例页；这里列出反复出现的基础概念。

| 概念 | D3D12 | Vulkan |
| --- | --- | --- |
| 适配器 / 设备 | `IDXGIAdapter4`、`ID3D12Device` | `VkPhysicalDevice`、`VkDevice` |
| GPU 队列 | `ID3D12CommandQueue` | `VkQueue` |
| 命令记录 | `ID3D12GraphicsCommandList` | `VkCommandBuffer` |
| 可复用的命令内存 | `ID3D12CommandAllocator` | `VkCommandPool` |
| 资源绑定约定 | 根签名（`ID3D12RootSignature`） | 管线布局（`VkPipelineLayout`）+ 描述符集布局 |
| 管线状态 | `ID3D12PipelineState`（PSO） | `VkPipeline` |
| 描述符存储 | 描述符堆（`ID3D12DescriptorHeap`） | 描述符池 + 描述符集（`VkDescriptorSet`） |
| 顶点缓冲 | `IASetVertexBuffers` + `D3D12_INPUT_ELEMENT_DESC` | `vkCmdBindVertexBuffers` + `VkVertexInputBinding/AttributeDescription` |
| 索引缓冲 | `IASetIndexBuffer` | `vkCmdBindIndexBuffer` |
| 每帧小常量 | 根常量（`SetGraphicsRoot32BitConstants`） | 推送常量（`vkCmdPushConstants`） |
| 常量缓冲 | CBV / `D3D12_CONSTANT_BUFFER_VIEW_DESC` | `UNIFORM_BUFFER` 描述符 / `VkDescriptorBufferInfo` |
| 纹理访问 | SRV（`D3D12_SRV_DESC`） | `VkImageView` + `VkSampler`（`COMBINED_IMAGE_SAMPLER`） |
| 读写资源 | UAV（`D3D12_UAV_DESC`） | 存储缓冲 / 存储图像（`VkDescriptorType`） |
| 颜色输出 | RTV（`ID3D12RenderTargetView`） | `VkRenderPass` 里的颜色附件 + `VkFramebuffer` |
| 深度输出 | DSV（`ID3D12DepthStencilView`） | `VkRenderPass` 里的深度附件 + `VkFramebuffer` |
| 布局 / 状态切换 | `ResourceBarrier`（`D3D12_RESOURCE_STATES`） | `VkImageMemoryBarrier` / 渲染通道的 `initialLayout`–`finalLayout` |
| 清除 | `ClearRenderTargetView`、`ClearDepthStencilView` | `VkClearValue` + 附件 `loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR` |
| CPU 等 GPU | 围栏（`ID3D12Fence`） | 围栏（`VkFence`） |
| GPU 间 / 呈现同步 | 围栏 / 队列顺序 | 信号量（`VkSemaphore`） |
| 调试 / 校验 | 调试层（`D3D12GetDebugInterface`） | 校验层（`VK_LAYER_KHRONOS_validation`） |
| MSAA 解析 | `ResolveSubresource` | `vkCmdResolveImage` 或渲染通道的 resolve 附件 |
| 查询 / 时间戳 | `ID3D12QueryHeap` + `ResolveQueryData` | `VkQueryPool` + `vkCmdWriteTimestamp` |

## 状态板

| 示例 | 文档页 | D3D12 target | Vulkan target | 状态 |
| --- | --- | --- | --- | --- |
| `min_triangle` | graphics-pipeline-notes.md | `d3d12_min_triangle` | `vulkan_min_triangle` | 已完成 |
| `resource_binding` | graphics-pipeline-notes.md | `d3d12_resource_binding` | `vulkan_resource_binding` | 已完成 |
| `depth_test` | `docs/depth_test.md` | `d3d12_depth_test` | `vulkan_depth_test` | 已完成 |
| `texture_sampling` | `docs/texture_sampling.md` | `d3d12_texture_sampling` | `vulkan_texture_sampling` | 批次 1 |
| `instancing` | `docs/instancing.md` | `d3d12_instancing` | `vulkan_instancing` | 批次 2 |
| `render_to_texture` | `docs/render_to_texture.md` | `d3d12_render_to_texture` | `vulkan_render_to_texture` | 批次 2 |
| `compute_shader` | `docs/compute_shader.md` | `d3d12_compute_shader` | `vulkan_compute_shader` | 批次 2 |
| `blending_msaa` | `docs/blending_msaa.md` | `d3d12_blending_msaa` | `vulkan_blending_msaa` | 批次 3 |
| `resize_swapchain_rebuild` | `docs/resize_swapchain_rebuild.md` | `d3d12_resize_swapchain_rebuild` | `vulkan_resize_swapchain_rebuild` | 批次 3 |
| `shadow_map`（可选） | `docs/shadow_map.md` | `d3d12_shadow_map` | `vulkan_shadow_map` | 可选 |
| `gpu_timing`（可选） | `docs/gpu_timing.md` | `d3d12_gpu_timing` | `vulkan_gpu_timing` | 可选 |

## 每个示例都遵守的约定

- **两条分支，同一份内容。** `master` 是英文主分支（先更新）；`zh` 是中文副分支，跟随 `master`。两条分支
  之间只允许注释、文档、日志文案不同——代码与行为必须一致。
- **同一份 HLSL、同一套命令行。** 每个示例只有一份 `shaders/<demo>.hlsl`，由 `dxc` 编译两遍；每个可执行
  程序都支持 `--frames N`，并使用 `common/CommonConfig.h` 里的窗口尺寸、frames in flight 与清屏色。
- **脚手架共享，API 保持可见。** `common/DemoRunner.h` 负责窗口/主循环/命令行的样板（
  `RunDemo<Context, Demo>`）；示例只实现 `Init`、`DrawFrame`、`Shutdown`，并且直接调用原生 D3D12 / Vulkan
  API——不在上面藏任何包装层。
- **注释解释「为什么」。** 每个不直观的步骤都写清：不做会出什么问题、对应 D3D12 ↔ Vulkan 的哪一块。
- **验证可重复。** `scripts/verify.ps1` 负责构建并用 `--frames 120` 跑全部示例，结果表在
  `docs/verification.md`；像素比对统一使用 `CaptureBackBuffer` 的回读结果。