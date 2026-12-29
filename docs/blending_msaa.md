# `blending_msaa` — alpha 混合与 4x MSAA，D3D12 vs Vulkan

目标：`d3d12_blending_msaa`、`vulkan_blending_msaa` —— 着色器：`shaders/blending_msaa.hlsl`（两个 pass 共用一对着色器）、`shaders/render_to_texture_present.hlsl`（仅 Vulkan present pass）—— 源码：`source/blending_msaa/d3d12/`、`source/blending_msaa/vulkan/`。

## 概览

本 demo 是首个两个后端通过**不同的多 pass 管线**得到同一画面的示例。它先画一个不透明旋转立方体，再把五个半透明四边形按远 -> 近混合到它上面，渲染进**4x MSAA** 颜色 + 深度目标对，最后把每像素 4 个采样解析（resolve）到单采样的 swap chain 图像。

- **D3D12** 创建两个 `SampleDesc{4,0}` committed resource，绑定 `TEXTURE2DMS` RTV/DSV 视图，在一条命令列表里录制两次绘制，并在显式的 `RENDER_TARGET <-> RESOLVE_SOURCE` / `PRESENT <-> RESOLVE_DEST` 屏障之间直接 `ResolveSubresource` 到 swap-chain 后台缓冲。
- **Vulkan** 把同样的 4x `VkImage` 创建为普通 device-local 图像，在 demo 自己的 render pass（`m_renderPass`，2 个附件）中渲染，然后录制 `vkCmdResolveImage` 从 4x 颜色图像写入一张**单采样中间 RGBA8 图像**，并用全屏 POINT 采样三角形（复用 `render_to_texture` / `compute_shader` 的 `render_to_texture_present.{vs,ps}.spv`）把它 1:1 呈现到 swap chain。swap chain 本身保持单采样，只作为 `COLOR_ATTACHMENT` 使用。

两个后端共享 `shaders/blending_msaa.hlsl`（VS 用 `b0 mvp` 变换 `POSITION` + `COLOR`；PS 原样返回颜色）、`common::VertexPCA` 布局（`POSITION float3` + `COLOR float4`，28 字节，Vulkan 属性来自 `common::VertexPCAAttributes()`）、相同几何、相同相机、相同矩阵和相同固定功能状态。在本机上冻结截图为**逐字节一致**（即使 delta 0 也有 `0` 个不同像素；SHA-256 相同）。

## 画面内容

- **不透明立方体**：`depth_test` 立方体缩放到半边长 `0.9`，逐角点着色（`VertexPCA`，alpha = 1.0），以 `time * 0.8` rad/s 绕世界 Y 轴旋转、以 `time * 0.48` rad/s 绕 X 轴倾斜（`RotateY(angle) * RotateX(angle * 0.6)`）。轮廓边缘由 4x MSAA（每像素 4 个覆盖采样）抗锯齿，旋转时最明显。
- **五个透明四边形**：`alpha = 0.45`，垂直于视线方向的 billboard，在图像平面内旋转使边缘呈对角（MSAA 最清晰的体现）。按远 -> 近绘制：
  - `Q0` 深度 5.2，紫罗兰 —— 在立方体**后面**：中心被深度测试（depth LESS）拒绝，只有立方体轮廓外的部分可见。
  - `Q1` 深度 3.0 红色（右上）、`Q2` 2.6 绿色（顶部中央）、`Q3` 2.2 蓝色（右下）、`Q4` 1.8 琥珀色（左下）—— 在立方体前方；每个都与立方体及至少一个邻居重叠，重叠区域显示依赖顺序的混合（`src.rgb * src.a + dst.rgb * (1 - src.a)`）。
- 背景为 `common::kClearColor`（不透明黑）。没有其他运动：相机固定（`LookAt({2.6, 2.0, 3.4}) -> 原点`，FOV 0.9，宽高比 1280/720），只有立方体旋转。
- 冻结时间（`--freeze-time 0.723`）下画面确定；`--self-test` 在两个后端都报告 `157839` 个像素与清屏色不同。

## 管线与状态（混合、深度、剔除、顺序）

一对着色器（`shaders/blending_msaa.hlsl`：`VSMain` / `PSMain`）服务**两次**绘制。混合、深度写入和剔除是固定功能状态，因此两个「pass」只差绑定哪条管线对象以及推送哪个 `mvp`：

| 状态 | 不透明立方体（`OpaquePipeline()` / `m_opaquePipelineState`） | 透明四边形（`TransparentPipeline()` / `m_transparentPipelineState`） |
| --- | --- | --- |
| 混合 | 关闭（`blendEnable = VK_FALSE` / `BlendEnable = FALSE`） | 开启：`SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA` + `ADD`，**颜色和 alpha** 均如此 |
| 写掩码 | RGBA | RGBA |
| 深度测试 | LESS（`VK_COMPARE_OP_LESS` / `D3D12_COMPARISON_FUNC_LESS`） | LESS（被立方体遮住的四边形仍被拒绝） |
| 深度写入 | 开启（`depthWriteEnable = VK_TRUE` / `D3D12_DEPTH_WRITE_MASK_ALL`） | 关闭（`VK_FALSE` / `D3D12_DEPTH_WRITE_MASK_ZERO`） |
| 剔除模式 | BACK，正面 CCW（`VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE` / `D3D12_CULL_MODE_BACK` + `FrontCounterClockwise = TRUE`） | NONE（`VK_CULL_MODE_NONE` / `D3D12_CULL_MODE_NONE`） |
| 采样数 | 4x（`rasterizationSamples = VK_SAMPLE_COUNT_4_BIT` / `SampleDesc{4, 0}` + `MultisampleEnable`） | 4x（相同） |
| Alpha-to-coverage | 关闭（`alphaToCoverageEnable = VK_FALSE` / `AlphaToCoverageEnable = FALSE`） | 关闭 |
| 常量 | `b0 mvp = P * V * RotateY(t*0.8) * RotateX(t*0.48)` | `b0 mvp = P * V`（顶点已在世界空间） |
| 绘制 | `vkCmdDrawIndexed(36, 1, 0, 0, 0)` / `DrawIndexedInstanced(36, 1, 0, 0, 0)` | `vkCmdDraw(30, 1, 0, 0)` / `DrawInstanced(30, 1, 0, 0)` |

为什么顺序是**不透明先、透明后**且远 -> 近：
- 混合会读取目标像素。如果透明物之后画不透明物，不透明物会覆盖混合结果而不是显示在其后，因此所有不透明几何先填满颜色和深度。
- 透明四边形测试深度（`LESS`）使立方体遮挡 `Q0`，但**不写深度**——否则较近的四边形会遮住其后的其他透明四边形。它们的顺序由固定绘制顺序（数组 `kQuads[5]`，深度 5.2、3.0、2.6、2.2、1.8）处理，因为混合方程不可交换。
- Alpha-to-coverage 保持关闭：alpha 驱动混合方程；抗锯齿只来自几何 4x 覆盖。

矩阵：`common::Multiply(common::RotateY(angle), common::RotateX(angle * 0.6f))`、`common::Multiply(projection, common::Multiply(view, world))`、`common::Multiply(projection, view)`——两个后端的 `BlendingMsaaDemo.h` 中表达式和顺序相同。D3D12 把 64 字节作为根常量推送（`SetGraphicsRoot32BitConstants(0, 16, &mvpCube, 0)`，根签名 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`，寄存器 `b0`，VERTEX 可见性）；Vulkan 作为 push constants 推送（`vkCmdPushConstants(cmd, PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(TransformData), &mvpCube)`，管线布局 0 个描述符集加一个 `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 16 * 4 }`，`static_assert(sizeof(TransformData) == 64)`）。

## MSAA 与 resolve

**D3D12**（`source/blending_msaa/d3d12/BlendingMsaaDemo.h`）：MSAA 目标是单独的 `D3D12_RESOURCE_DESC` 纹理，`SampleDesc {4, 0}`（`DXGI_FORMAT_R8G8B8A8_UNORM` + `DXGI_FORMAT_D32_FLOAT`）和 `TEXTURE2DMS` 视图（`D3D12_RTV_DIMENSION_TEXTURE2DMS`、`D3D12_DSV_DIMENSION_TEXTURE2DMS`）。`ResolveSubresource(backBuffer, 0, m_msaaColor, 0, kMsaaColorFormat)` 在四个屏障之间把每像素四个采样平均到后台缓冲：MSAA 颜色 `RENDER_TARGET -> RESOLVE_SOURCE`、后台缓冲 `PRESENT -> RESOLVE_DEST`、后台缓冲 `RESOLVE_DEST -> PRESENT`、MSAA 颜色 `RESOLVE_SOURCE -> RENDER_TARGET`。深度目标整个生命周期留在 `DEPTH_WRITE`（无屏障）。

**Vulkan**（`source/blending_msaa/vulkan/BlendingMsaaResources.h` + `BlendingMsaaDemo.h`）：
- 4x 颜色图像为 `VK_FORMAT_R8G8B8A8_UNORM`、`samples = VK_SAMPLE_COUNT_4_BIT`、`VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT`；4x 深度图像为 `VK_FORMAT_D32_SFLOAT`、`samples = VK_SAMPLE_COUNT_4_BIT`、`VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`。两者均为 `DEVICE_LOCAL`、`VK_IMAGE_TILING_OPTIMAL`。4x 颜色图像在 `CreateSampleTargets` 的一次性命令缓冲中从 `UNDEFINED` 转到 `COLOR_ATTACHMENT_OPTIMAL`，匹配离屏 render pass 的 `initialLayout`；4x 深度图像没有一次性屏障，保持在 `VK_IMAGE_LAYOUT_UNDEFINED` —— render pass 声明 `initialLayout = UNDEFINED`、`loadOp = CLEAR`、`storeOp = DONT_CARE`、`finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL`。
- demo 创建自己的 render pass（`CreateOffscreenRenderPass`）：附件 0 = 4x 颜色（进出均为 `COLOR_ATTACHMENT_OPTIMAL`），附件 1 = 4x 深度，一个 subpass，以及与 `render_to_texture` 相同的外部 -> 0 / 0 -> 外部依赖对。`CreateOffscreenFramebuffer` 用这两个视图构建一个 framebuffer。
- **resolved 图像**是一张单采样 `VK_FORMAT_R8G8B8A8_UNORM` `VkImage`，带 `VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT`（`m_resolvedImage` / `m_resolvedSampledView`），创建为 `UNDEFINED` 并一次性转到 `TRANSFER_DST_OPTIMAL`。
- 每帧 resolve + present（四个显式屏障，`RecordMsaaColorBarrier` / `RecordResolvedBarrier`）：
  1. MSAA 颜色 `COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL`（`COLOR_ATTACHMENT_OUTPUT/COLOR_ATTACHMENT_WRITE` -> `TRANSFER/TRANSFER_READ`）。
  2. `vkCmdResolveImage(cmd, MsaaColorImage(), TRANSFER_SRC_OPTIMAL, ResolvedImage(), TRANSFER_DST_OPTIMAL, 1, &region)`—— `aspectMask = VK_IMAGE_ASPECT_COLOR_BIT`、mip 0、layer 0、`layerCount = 1`、extent = 全尺寸。
  3. resolved 图像 `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL`（`TRANSFER/TRANSFER_WRITE` -> `FRAGMENT_SHADER/SHADER_READ`），使 present pass 能在其描述符声明的布局中采样。
  4. MSAA 颜色 `TRANSFER_SRC_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL`（为下一帧 render pass 准备）。
  5. present pass：`vk::Context` 自带的 render pass + `Framebuffer(frame.imageIndex)`（`loadOp = CLEAR`，清屏值 `kClearColor`），绑定 `PresentPipeline()`，绑定 `PresentDescriptorSet()`（set 0：binding 0 `SAMPLED_IMAGE` = `m_resolvedSampledView`，binding 1 `SAMPLER` = POINT + CLAMP `m_sampler`），`vkCmdDraw(cmd, 3, 1, 0, 0)`。
  6. resolved 图像 `SHADER_READ_ONLY_OPTIMAL -> TRANSFER_DST_OPTIMAL`（`FRAGMENT_SHADER/SHADER_READ` -> `TRANSFER/TRANSFER_WRITE`）—— 下一帧的 resolve 目标。

为什么 Vulkan 走中间图像路线而不是直接解析到 swap chain：
- **在 render pass 内 resolve**（`pResolveAttachments` 指向 swap-chain 图像视图）是最干净的 Vulkan 方案（`vkCmdEndRenderPass` 时隐式 resolve，swap-chain 图像只处于 `COLOR_ATTACHMENT_OPTIMAL`），但 `vk::Context` 把 swap-chain 颜色视图（`m_swapchainImageViews`）和 framebuffer 设为私有（暴露 `RenderPass()`、`Framebuffer(imageIndex)`、`SwapChain()`、`Extent()`、`SwapChainFormat()`，以及较新的 `Device()` / `PhysicalDevice()` / `GraphicsQueueFamily()` / `Window()` 访问器和自 `resize_swapchain_rebuild` 起的 `Resize()`），因此 demo 不改共享 context 就无法基于 swap-chain 视图构建带 resolve 附件的 framebuffer。
- **`vkCmdResolveImage` 直接写入 swap-chain 图像**需要 swap-chain `VkImage` 句柄以及 `imageUsage` 中包含 `VK_IMAGE_USAGE_TRANSFER_DST_BIT`；`vk::Context` 创建 swap chain 时用 `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT`（TRANSFER_SRC 用于 `--screenshot`，没有 TRANSFER_DST）。原始图像可以用 `vkGetSwapchainImagesKHR(context.SwapChain())` 获取（`depth_test` 获取颜色视图时就是这样做的），但没有 TRANSFER_DST usage，把 `vkCmdResolveImage` 写入 swap-chain 图像是非法的。修改 `vk::Context` 的 swap-chain usage 属于共享基础改动，这里有意不做。
- 额外代价是每帧一个全屏 `vkCmdDraw(3)`（1:1 POINT 采样拷贝）；present pass 复用现有的 `render_to_texture_present.{vs,ps}.spv` 及其 POINT + CLAMP 采样器，与 `compute_shader` 和 `render_to_texture` 完全一样。
- **Resize**：本 demo 是固定尺寸窗口（未声明 `kResizableWindow`，因此 `DemoRunner` 创建不可缩放窗口，从不调用 demo 的 `Resize`）。`vk::Context` 本身自 `resize_swapchain_rebuild` 起已有 swap-chain 重建路径：`Context::Resize(width, height)` 以及自动的 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` 恢复会通过同一个 `RebuildSwapChain` 核心重建 swap chain（`oldSwapchain` 交接）、图像视图、render pass 和 framebuffer。该重建只触碰 `vk::Context` 拥有的对象：MSAA 颜色、深度和 resolved 图像在 `Init` 中按 `m_context->Extent()` 一次创建，extent 变化时不会重建 —— 与 D3D12 孪生实现相同的限制。resize 时重建 swap-chain + demo 目标是 `resize_swapchain_rebuild` 的主题（`docs/resize_swapchain_rebuild.md`）。

D3D12 <-> Vulkan 差异：

| 主题 | D3D12 | Vulkan |
| --- | --- | --- |
| 4x MSAA 目标 | `SampleDesc{4,0}` 纹理，视图经 `D3D12_RTV_DIMENSION_TEXTURE2DMS` / `DSV_DIMENSION_TEXTURE2DMS` | `VkImage` `samples = VK_SAMPLE_COUNT_4_BIT`；颜色视图 `VK_IMAGE_VIEW_TYPE_2D` 作为附件，深度视图 aspect `VK_IMAGE_ASPECT_DEPTH_BIT` |
| 颜色图像用途 | `ALLOW_RENDER_TARGET` | `COLOR_ATTACHMENT_BIT \| TRANSFER_SRC_BIT`（resolve 源） |
| 深度图像用途 | `ALLOW_DEPTH_STENCIL` | `DEPTH_STENCIL_ATTACHMENT_BIT`（格式 `D32_SFLOAT`） |
| 清屏 | `ClearRenderTargetView(kClearColor)` + `ClearDepthStencilView(1.0f)` | render pass 两个附件均 `loadOp = CLEAR` + 两个 `VkClearValue`（`clears[0]` 颜色，`clears[1].depthStencil.depth = 1.0f`） |
| 管线采样数 | PSO `SampleDesc{4, 0}` + `MultisampleEnable = TRUE` | `VkPipelineMultisampleStateCreateInfo` `rasterizationSamples = VK_SAMPLE_COUNT_4_BIT` |
| Mip 链 | 无（`MipLevels = 1`） | `levelCount = 1`、`layerCount = 1` |
| Resolve 源转换 | `RENDER_TARGET -> RESOLVE_SOURCE` | `COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL`（BARRIER 1）+ 之后 `TRANSFER_SRC_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL`（BARRIER 4） |
| Resolve 操作 | `ResolveSubresource(backBuffer, 0, m_msaaColor, 0, R8G8B8A8_UNORM)` | `vkCmdResolveImage(4x RGBA8 -> 单采样 RGBA8 中间图像)` |
| Resolve 目标 | swap-chain 后台缓冲（`PRESENT -> RESOLVE_DEST -> PRESENT`，D3D12 后台缓冲屏障 2、3） | 私有单采样图像（`TRANSFER_DST_BIT \| SAMPLED_BIT`），present 前 `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL`，之后 `-> TRANSFER_DST_OPTIMAL` |
| 结果上屏 | present 引擎直接显示后台缓冲 | 全屏三角形（POINT + CLAMP）把 resolved 图像采样进 `vk::Context` 的 swap-chain render pass |
| Swap-chain 屏障 | 后台缓冲手动 `ResourceBarrier` | 无：`vk::Context` render pass 转换 `UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR` |
| 深度生命周期 | 留在 `DEPTH_WRITE`，无屏障 | 只在 render pass 内（`loadOp CLEAR`、`storeOp DONT_CARE`），无屏障 |
| Resize | 目标不重建（固定尺寸） | 目标不重建（固定尺寸、不可缩放窗口；demo 目标只在 Init 创建，而 `vk::Context` 本身在 `Resize` / out-of-date 时重建其 swap chain） |

## 代码地图

| 文件 | 内容 |
| --- | --- |
| `shaders/blending_msaa.hlsl` | 共享 `VSMain` / `PSMain`，`TransformData { float4x4 mvp; }` 作为 `b0`（定义 `SPIRV_PUSH_CONSTANTS` 时用 `[[vk::push_constant]]`） |
| `shaders/render_to_texture_present.hlsl` | Vulkan present pass 原样复用（全屏三角形，set 0 binding 0 `gOffscreen`，binding 1 `gSampler`） |
| `source/common/Vertex.h` | `common::VertexPCA`（28 B）、`VertexPCAInputLayout()`（D3D12）、`VertexBindingDescription()`、`VertexPCAAttributes()`（Vulkan） |
| `source/blending_msaa/d3d12/main.cpp`、`BlendingMsaaResources.h`、`BlendingMsaaDemo.h` | D3D12 孪生实现：根签名、MSAA 目标 + 视图、缓冲、两个 PSO、带四个屏障的 `ResolveSubresource` |
| `source/blending_msaa/vulkan/main.cpp` | `common::RunDemo<vk::Context, demo::BlendingMsaaDemo>(argc, argv, "Vulkan Blending and MSAA")` |
| `source/blending_msaa/vulkan/BlendingMsaaResources.h` | 常量（`kSampleCount = 4`、`kMsaaColorFormat = VK_FORMAT_R8G8B8A8_UNORM`、`kDepthFormat = VK_FORMAT_D32_SFLOAT`、`kCubeIndexCount = 36`、`kQuadVertexCount = 30`）、相机辅助函数（`CameraEye/Target/Up`、`CameraView`、`CameraProjection`）、`TransformData`、几何（`kCubeVertices`、`kCubeIndices`、`kQuads`、`BuildQuadVertices`）、`Init` 步骤 `CreateSampleTargets` -> `CreateOffscreenRenderPass` -> `CreateOffscreenFramebuffer` -> `CreateGeometryBuffers` -> `CreateSamplerAndDescriptor` -> `CreatePipelines`、屏障辅助函数 `RecordMsaaColorBarrier` / `RecordResolvedBarrier`、访问器（`RenderPass`、`OffscreenFramebuffer`、`OpaquePipeline`、`TransparentPipeline`、`PresentPipeline`、`PipelineLayout`、`PresentPipelineLayout`、`PresentDescriptorSet`、`CubeVertexBuffer`、`CubeIndexBuffer`、`QuadVertexBuffer`、`MsaaColorImage`、`ResolvedImage`）、`Shutdown` |
| `source/blending_msaa/vulkan/BlendingMsaaDemo.h` | `Init` / `DrawFrame` / `Shutdown` 和 `RenderFrame(float time)`：矩阵、离屏 render pass（先不透明再透明）、`vkCmdResolveImage`、四个屏障、全屏 present pass |

启动时输出一次的日志（Vulkan）：`[MSAA] 1280x720 targets: color RGBA8_UNORM 4x (VkImage COLOR_ATTACHMENT|TRANSFER_SRC) + depth D32_FLOAT 4x (DEPTH_STENCIL_ATTACHMENT), initial -> COLOR_ATTACHMENT_OPTIMAL; single-sampled resolved RGBA8 (TRANSFER_DST|SAMPLED) initial -> TRANSFER_DST_OPTIMAL; resolve via vkCmdResolveImage + fullscreen POINT present (swap chain stays single-sampled COLOR_ATTACHMENT)`、`[Blending] geometry: opaque cube 8 vertices + 36 indices ...; transparent 30 world-space quad vertices (...)`、`VkPipelines created (1 shader pair: blending_msaa.vs 928 B / .ps 368 B; 4x MSAA rasterizationSamples=4: opaque blend off + depth write on + cull BACK; transparent SRC_ALPHA/INV_SRC_ALPHA + ADD + depth write off + cull NONE; present: reused render_to_texture_present.hlsl, POINT+CLAMP, samples=1)`。D3D12 日志输出 `[MSAA] ... SampleDesc{4,0}, RTV/DSV views TEXTURE2DMS ...` 和 `PSOs created (1 shader pair: blending_msaa.vs 4096 B / .ps 2968 B; ...)`。

## 运行与验证

```powershell
.\out\debug\bin\d3d12_blending_msaa.exe --frames 120
.\out\debug\bin\vulkan_blending_msaa.exe --frames 120

# 冻结比较对（门禁运行相同命令）
.\out\debug\bin\d3d12_blending_msaa.exe --frames 30 --freeze-time 0.723 --screenshot d3d.ppm --self-test
.\out\debug\bin\vulkan_blending_msaa.exe --frames 30 --freeze-time 0.723 --screenshot vk.ppm --self-test
```

从 `out/<tag>/debug/bin/` 运行；用 `build.bat clean <tag>` 构建。通用控制：`--frames N`、`--freeze-time <seconds>`、`--screenshot <out.ppm>`、`--self-test`、`ESC`/关闭退出。两个 demo 都输出 `Rendered 120 frames in total` 和 `D3D12 resources released` / `Vulkan resources released`，成功时退出码 0。

验证（zh 分支，tag `zhmgr` 实测）：

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（注释中文化后 `build.bat debug zhmgr`） | PASS —— exit 0，无 `[ERROR]`/`[WARN]` | PASS —— 同一构建产出 `vulkan_blending_msaa.exe` |
| `--frames 120` 退出码 | 0 | 0 |
| `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单 `vkCreateSwapchainKHR` `MUTABLE_FORMAT` 误报，来自 `vk::Context`（见 `docs/verification.md`）；MSAA 图像、屏障或 resolve 均无 validation 警告 |
| 最后日志行 | `Rendered 120 frames in total` / `D3D12 resources released` | `Rendered 120 frames in total` / `Vulkan resources released` |
| `--screenshot` | 1280x720 PPM P6，2,764,816 字节 | 1280x720 PPM P6，2,764,816 字节 |
| `--self-test`（`--frames 30 --freeze-time 0.723`） | PASS —— `157839 pixels differ from the clear color` | PASS —— `157839 pixels differ from the clear color` |
| 截图 SHA-256（`--frames 30 --freeze-time 0.723`） | `BB09455D36B3C683998C51A4B9FE1F6B07778AF88EC1730C12FF282C17A0DB24` | `BB09455D36B3C683998C51A4B9FE1F6B07778AF88EC1730C12FF282C17A0DB24`（相同） |
| 跨后端像素差异（`ΔRGB > 8` 为超容差） | 超容差 `0` 像素（`0.000%`），`maxDelta 0`；阈值 0 下 921600 像素中不同像素也为 `0`（`0.00%`）—— **逐字节一致，PASS** | 同一比较 |
| 回归门禁（`pwsh scripts/verify.ps1 -BuildTag snap -SkipBuild`） | `d3d12_blending_msaa` PASS；**20 target(s): 20 PASS, 0 FAIL**；跨后端像素表 **9 pair(s): 9 PASS, 0 FAIL**；**2 functional check(s): 2 PASS, 0 FAIL** —— `VERIFY OK, 20 target(s) 20 PASS, 9 pair(s) 9 PASS, 2 functional check(s) 2 PASS`（截至 master@9d23930，2026-12-29 实测）；`blending_msaa` 对 `0.000%` / `maxDelta 0` | `vulkan_blending_msaa` PASS；同一次门禁运行 |

结果：两个后端的 `blending_msaa` 均 PASS —— 在 `--freeze-time 0.723` 下两帧逐字节一致（各自 157839 个非清屏像素，delta 0 下 0 个不同像素，SHA-256 相同），120 帧运行干净（exit 0，0 错误，Vulkan 1 条白名单 swap-chain 警告）。当前门禁（截至 master@9d23930，2026-12-29 实测）为 20/20 target、9/9 pair、2/2 functional 全 PASS。
工具：`scripts/verify.ps1 -BuildTag <tag>` 构建并运行每个 `--frames 120` 目标以及 `--frames 30 --freeze-time 0.723` 跨后端像素比较（基线见 `docs/verification.md`）；上述 SHA-256 和 delta-0 比较使用相同截图（`d3d.ppm` / `vk.ppm`）。

## 踩坑

- **透明几何必须在所有不透明几何之后、按固定远 -> 近顺序绘制** —— 混合方程（`SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA`）读取目标像素，因此不可交换。`RenderFrame` 先画不透明立方体（混合 OFF、深度写入 ON、`vkCmdDrawIndexed(36, 1, 0, 0, 0)`），再按 `kQuads` 存储顺序（深度 5.2、3.0、2.6、2.2、1.8，远 -> 近）画 5 个世界空间透明四边形（混合 ON、深度测试 LESS、深度写入 OFF、cull NONE、`vkCmdDraw(30, 1, 0, 0)`）。在立方体之前画四边形或交换两个重叠四边形的顺序会改变混合颜色，即使每次 draw call 仍成功；Q0（在立方体后面）被深度测试拒绝，正是因为立方体先写了深度。
- **4x MSAA 颜色图像必须以 `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` 创建** —— 本 demo 第一次构建只用 `COLOR_ATTACHMENT_BIT` 创建。validation layer 随后每帧报告 `vkCmdPipelineBarrier(): pImageMemoryBarriers[0].newLayout (VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) is not compatible with VkImage ... usage flags VK_IMAGE_USAGE_2_COLOR_ATTACHMENT_BIT_KHR`（`VUID-VkImageMemoryBarrier-oldLayout-01212`）和 `vkCmdResolveImage(): srcImage ... requires VK_IMAGE_USAGE_2_TRANSFER_SRC_BIT_KHR`（`VUID-vkCmdResolveImage-srcImage-06762`），触发重复消息上限（10x）——BARRIER 4 的 `oldLayout` 方向也遵循同一规则。修复：resolve 源使用 `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT`；resolved 目标需要 `VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT`。
- **4x render pass 要求每个附件都是 4x，且管线必须声明 `rasterizationSamples = 4`** —— MSAA 颜色附件、MSAA 深度附件（`createInfo.samples` 和 `VkAttachmentDescription::samples`，格式 `VK_FORMAT_D32_SFLOAT`）以及两条 MSAA 管线（`VkPipelineMultisampleStateCreateInfo::rasterizationSamples = VK_SAMPLE_COUNT_4_BIT`）必须一致。全屏 present 管线在 `vk::Context` 的单采样 render pass 中运行，因此必须声明 `VK_SAMPLE_COUNT_1_BIT` 并使用 `m_context->RenderPass()`——在离屏 pass 内绑定 present 管线（或在 swap-chain pass 内用 MSAA 管线）是 render-pass 兼容性错误。
- **本驱动上 4x MSAA 采样位置与 D3D12 默认一致** —— 冻结截图逐字节一致（`maxDelta 0`，delta 0 下 `0` 个不同像素），包括四边形对角边和立方体轮廓。这发生在 Vulkan 标准采样位置的默认 4x 模式与 D3D12 默认 4x 模式重合时，并非代码强制。若未来改变采样数或驱动采用别的模式，应按门禁的 `ΔRGB > 8` 规则比较，而不是期望逐字节相等。
- **每帧四个显式屏障，各自闭环** —— BARRIER 1（`COLOR_ATTACHMENT_OPTIMAL -> TRANSFER_SRC_OPTIMAL`）必需，因为 `vkCmdResolveImage` 的 `srcImageLayout` 必须是 `TRANSFER_SRC_OPTIMAL` 或 `GENERAL`，而 render pass 把图像留在 `COLOR_ATTACHMENT_OPTIMAL`；BARRIER 2（`TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL`）必需，因为 present 描述符声明 `imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`，被采样图像读取时必须处于该布局；BARRIER 3（`TRANSFER_SRC_OPTIMAL -> COLOR_ATTACHMENT_OPTIMAL`）必需，因为下一帧 render pass 声明 `initialLayout = COLOR_ATTACHMENT_OPTIMAL`；BARRIER 4（`SHADER_READ_ONLY_OPTIMAL -> TRANSFER_DST_OPTIMAL`）是返程，使下一次 `vkCmdResolveImage` 写入 `TRANSFER_DST` 图像。深度图像不需要（在 render pass 内，`storeOp = DONT_CARE`），swap-chain 图像不需要（转换在 `vk::Context` 的 render pass 内）。
- **全新 `VkImage` 处于 `UNDEFINED`；在 `CreateSampleTargets` 中做一次性屏障** —— render pass 声明 MSAA 颜色附件 `initialLayout = COLOR_ATTACHMENT_OPTIMAL`，但新图像是 `UNDEFINED`（D3D12 免费得到初始状态：`D3D12_RESOURCE_STATE_RENDER_TARGET`）。`CreateSampleTargets` 在临时命令缓冲上录制两个屏障 `UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL` / `UNDEFINED -> TRANSFER_DST_OPTIMAL` 并等待队列。跳过它们会在第一帧触发布局不匹配 validation。深度附件使用 `initialLayout = UNDEFINED` 与 `loadOp = CLEAR`，无需一次性屏障。
- **清屏值是离屏 pass 的两项数组，present pass 的一项值** —— `VkRenderPassBeginInfo::pClearValues` 必须按附件顺序为每个附件列一个值：`clears[0]` = 颜色（`common::kClearColor`），`clears[1].depthStencil.depth = 1.0f`、`stencil = 0`。present pass（`vk::Context::RenderPass()`）只有一个颜色附件，因此 `clearValueCount = 1`。
- **Push constant 块大小与阶段** —— `TransformData` 为 64 字节（`static_assert`），以 `VK_SHADER_STAGE_VERTEX_BIT` 推送；MSAA 管线布局有 `setLayoutCount = 0` 和一个 `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 }`。遗漏 range 或阶段不匹配会让 `vkCmdPushConstants` 触发 validation 错误。MSAA 管线完全不需要描述符集（只有 present 管线有一个：`m_presentSetLayout`）。
- **Vulkan swap chain 格式是 `B8G8R8A8_UNORM`，不是 `R8G8B8A8_UNORM`** —— 离屏目标和 resolved 图像是 `VK_FORMAT_R8G8B8A8_UNORM`（匹配 D3D12 `DXGI_FORMAT_R8G8B8A8_UNORM`），present 管线让格式转换发生在写入时（同 `render_to_texture`）。demo 中没有手动通道 swizzle；`vk::Context` 的 `--screenshot` 路径负责 BGRA -> RGBA 的 CPU 交换。
- **MSAA 目标在 resize 时不重建** —— 本 demo 不可缩放（未声明 `kResizableWindow`；固定 1280x720 窗口），其 4x 颜色、4x 深度和 resolved 图像在 `Init` 中按 `m_context->Extent()` 一次确定尺寸。`vk::Context` 会在 `Context::Resize()` 和 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` 时重建它自己的 swap chain（包括图像视图、render pass 和 framebuffer，随 `resize_swapchain_rebuild` 加入），但该路径不触碰 demo 拥有的目标；随 swap chain 一起重建 demo 目标是 `resize_swapchain_rebuild` 展示的内容。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— Vulkan 运行中唯一的 `[WARN]` 行是 `vk::Context` 发出的已知 validation layer 误报（零初始化 swap-chain flags），在 `scripts/known-warnings.txt` 共享白名单中（`docs/verification.md`）；不是本 demo 的缺陷。

---

### 提交本页前的自查清单

- [x] 页面保持七个章节：概览 / 画面内容 / 管线与状态（混合、深度、剔除、顺序）/ MSAA 与 resolve / 代码地图 / 运行与验证 / 踩坑。
- [x] 目标名、着色器文件、`common::VertexPCA` 属性以及此处命名的每个函数/常量都在源码中原样出现。
- [x] 验证数字（self-test 计数、SHA-256、`maxDelta`、目标/像素对结果）来自 zh 分支实测，不是估算。
- [x] 两个 API 的差异（中间 resolved 图像 + 全屏 present 对比直接 `ResolveSubresource`、屏障、swap-chain 所有权）都解释了选择原因。
- [x] `docs/learning-path.md` / `README.md` 链接到本页，状态板不再把 `blending_msaa` 标为 pending。