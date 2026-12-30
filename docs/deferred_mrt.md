# `deferred_mrt` —— 两趟 G-buffer 渲染：多渲染目标 + 全屏光照 pass

你会看到：`depth_test` 的旋转立方体**只画一次**，同时写入两张 G-buffer 目标（albedo + 世界法线）以及一张 `D32` 深度缓冲（pass 1），然后一个全屏三角形采样这三张 G-buffer 图像并把最终画面写到后备缓冲（pass 2）。屏幕左半边显示光照结果（albedo × 采样法线算出的 `N.L`）；右半边可视化采样到的深度（由线性化深度驱动的蓝 -> 暖色渐变）。
目标：`d3d12_deferred_mrt`、`vulkan_deferred_mrt` —— HLSL：`shaders/deferred_mrt_gbuffer.hlsl`（VS + PS，MRT 输出）与 `shaders/deferred_mrt_lighting.hlsl`（全屏 VS + PS）—— 源码：`source/deferred_mrt/d3d12/`、`source/deferred_mrt/vulkan/`。

## 展示什么

- **多渲染目标（MRT）** —— 一次绘制调用同时写入多张颜色图像。`deferred_mrt_gbuffer.hlsl` 在一个 `PSOutput` 结构里声明 `float4 albedo : SV_Target0; float4 normal : SV_Target1;`：槽 0 是 `depth_test` 的逐顶点颜色（RGBA8），槽 1 是世界空间面法线，编码为 `normal * 0.5 + 0.5`（RGBA16F，编码保留足够多位数）。D3D12 用 `NumRenderTargets = 2` + 两个 RTV 开启；Vulkan 用 subpass 带 `colorAttachmentCount = 2` 的 render pass 开启。
- **一张跨 pass 保留并被回读的深度图** —— 与 `depth_test` / `render_to_texture`（深度附件用完即丢）不同，`D32` 深度缓冲使用 STORE 存储操作，随后作为 `gDepth`（`t2`）被采样。光照 shader 把原始深度线性化（`near = 0.1`，`far = 100`），在屏幕右半边映射为颜色渐变——这证明采样深度是真实的。
- **两趟 pass 之间不需要「呈现拷贝」** —— pass 2 不是把 G-buffer 拷到屏幕；它是延迟着色 pass：输入 albedo + normal + depth，输出光照。全屏三角形沿用 `render_to_texture` / `shadow_map` 的 `SV_VertexID` 技巧，这次一次采样三张纹理。
- **同步逻辑就在 pass 边界上** —— G-buffer 图像在 pass 1 是渲染目标，在同一帧 pass 2 是采样图像。D3D12 发一个 `ResourceBarrier` 批次，把 albedo + normal 从 `RENDER_TARGET → PIXEL_SHADER_RESOURCE`、深度从 `DEPTH_WRITE → PIXEL_SHADER_RESOURCE`；Vulkan 发显式 `vkCmdPipelineBarrier` 图像屏障，把它们切到 `SHADER_READ_ONLY_OPTIMAL`（颜色：`COLOR_ATTACHMENT_OUTPUT`/`COLOR_ATTACHMENT_WRITE` → `FRAGMENT_SHADER`/`SHADER_READ`；深度：`LATE_FRAGMENT_TESTS`/`DEPTH_STENCIL_ATTACHMENT_WRITE` → 同样的目标阶段/访问）。pass 2 之后两端都把三张图像切回附件布局，因为同一组图像下一帧还会重复这两个 pass。
- **深度视图格式的差异** —— D3D12 在 `D32_FLOAT` 深度纹理上创建 `R32_FLOAT` SRV；Vulkan 保留 `VK_FORMAT_D32_SFLOAT` / `DEPTH` aspect 视图并作为 `SAMPLED_IMAGE` 绑定（采样深度视图会在 `.r` 返回深度值，这正是 `Texture2D<float> gDepth` 读取的内容）。

本示例的重点是 **G-buffer**：一个 pass 如何写多张附件，它们如何在同一帧里既作为附件又作为 shader 资源，以及第二个全屏 pass 如何把它们变成像素。几何、相机和动画都是未改动的 `depth_test` 立方体。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_deferred_mrt.exe --frames 120
.\out\debug\bin\vulkan_deferred_mrt.exe --frames 120
```

- 屏幕上预期：与 `depth_test` 姿态完全相同的彩色立方体，背景较暗（`albedo` 清屏 `(0.08, 0.10, 0.14)`，`normal` 清屏 `(0, 0, 1)`，深度清屏 `1.0`）。左半边（`uv.x < 0.50`）：立方体受一盏固定方向光照亮（`ndl = saturate(dot(normal, lightDir))`）并叠加逐顶点颜色；立方体外是暗背景。右半边（`uv.x >= 0.50`）：深度可视化——立方体靠近相机处偏深蓝，远处背景偏暖棕。
- stdout 预期 —— D3D12：
  - `[INFO] [DeferredMRT] G-buffer 1280x720 albedo R8G8B8A8_UNORM + normal R16G16B16A16_FLOAT + D32_FLOAT depth ready; 2 RTVs, 1 DSV, 3 SRVs (albedo/normal/depth as R32_FLOAT)`
  - `[INFO] PSO created (G-buffer pass -> 2 MRTs R8G8B8A8_UNORM + R16G16B16A16_FLOAT + D32_FLOAT depth; lighting pass -> back buffer, 3 SRVs + POINT/CLAMP sampler, no depth)`
  - `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released`
  - Vulkan 打印对应的 `[INFO] [DeferredMRT] G-buffer 1280x720 albedo R8G8B8A8_UNORM + normal R16G16B16A16_SFLOAT + D32_SFLOAT depth ready (...)` 和 `[INFO] VkPipeline created (...)`，然后 `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released`。
- 操作：`ESC` 或关闭窗口退出；`--frames N` 渲染 N 帧后自动退出（`0` 表示一直运行到关闭）。`--freeze-time <seconds>` 固定 `info.time`（立方体姿态）让截图可比较：`--frames 30 --freeze-time 0.723 --screenshot out.ppm` 与 `--self-test` 的用法和 `depth_test` 完全一样。
- 成功退出码 `0`。依赖：除仓库 README 要求外无其他依赖（不需要扩展：MRT、2 张颜色附件 + 深度、深度作为采样图像都是 D3D12 / Vulkan 1.0-1.1 核心特性；D3D12 debug layer 与 Vulkan validation layer 保持零错误，见验证）。

## D3D12 关键步骤

1. `CreateCommittedResource` x3（DEFAULT 堆，创建时就直接处于第一个 pass 需要的状态）：albedo `DXGI_FORMAT_R8G8B8A8_UNORM` 清屏值 `(0.08, 0.10, 0.14, 1.0)`，初始 `D3D12_RESOURCE_STATE_RENDER_TARGET`；normal `DXGI_FORMAT_R16G16B16A16_FLOAT` 清屏值 `(0, 0, 1, 1)`，初始 `D3D12_RESOURCE_STATE_RENDER_TARGET`；深度 `DXGI_FORMAT_D32_FLOAT` 清屏值 `1.0`，初始 `D3D12_RESOURCE_STATE_DEPTH_WRITE`。资源标志：albedo/normal 用 `D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET`，深度用 `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`（普通 typed SRV 不需要额外标志）。
2. 视图（`CreateRenderTargetView`、`CreateDepthStencilView`、`CreateShaderResourceView`）：RTV 0 = albedo，RTV 1 = normal，DSV = depth（`DXGI_FORMAT_D32_FLOAT`），SRV 0 = albedo（`R8G8B8A8_UNORM`），SRV 1 = normal（`R16G16B16A16_FLOAT`），SRV 2 = depth，**`Format = DXGI_FORMAT_R32_FLOAT`**（`D32_FLOAT` 资源不能用 `D32_FLOAT` SRV 读——typed view 必须是兼容的无类型颜色格式；深度 texel 作为单个 float 出现在 `.r`）。三个 SRV 在同一个 shader-visible 描述符表里连续排列（`GbufferSrvTableHandle()`）。
3. 两个根签名：
   - G-buffer：一个根参数——`D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`，`b0` 上 32 个根常量（`SetGraphicsRoot32BitConstants(0, 32, &frame, 0)`），`ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL`（VERTEX 与 PIXEL 都读 `Frame`），承载 128 字节的 `FrameData { mvp; world; }`。没有描述符表。
   - Lighting：一个描述符表 `t0..t2`（SRV）+ 一个**静态采样器 `s0`** 焊进根签名：`Filter = D3D12_FILTER_MIN_MAG_MIP_POINT`，`AddressU/V/W = D3D12_TEXTURE_ADDRESS_MODE_CLAMP`，`ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER`，`MaxAnisotropy = 1`，`MaxLOD = D3D12_FLOAT32_MAX`，`BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK`。没有根常量。
4. 两个 PSO（`CreateGraphicsPipelineState`）：
   - G-buffer：`NumRenderTargets = 2`，`RTVFormats[0] = R8G8B8A8_UNORM`，`RTVFormats[1] = R16G16B16A16_FLOAT`，`DSVFormat = D32_FLOAT`，`CullMode = D3D12_CULL_MODE_BACK` + `FrontCounterClockwise = TRUE`，`DepthEnable = TRUE`，`DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL`，`DepthFunc = D3D12_COMPARISON_FUNC_LESS`，两个渲染目标都设置 blend `BlendEnable = FALSE`（逐目标 blend 数组必须为每个 `NumRenderTargets` 槽填值），输入布局 `VertexPC`（POSITION + COLOR），shader `deferred_mrt_gbuffer.vs.cso` / `.ps.cso`。
   - Lighting：`NumRenderTargets = 1`，`RTVFormats[0] = d3d12::Context::kBackBufferFormat`，`DSVFormat = DXGI_FORMAT_UNKNOWN`，`DepthEnable = FALSE`，`DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO`，`CullMode = D3D12_CULL_MODE_NONE`，空输入布局，shader `deferred_mrt_lighting.vs.cso` / `.ps.cso`。
5. 每帧（`DeferredMrtDemo.h`），`FrameData` 与 `depth_test` 完全一样构建：`world = RotateY(t * 0.8) * RotateX(t * 0.48)`，`view = LookAt({2.6, 2.0, 3.4} -> origin, {0,1,0})`，`projection = Perspective(0.9, aspect, 0.1, 100)`，`mvp = P * V * W`。
   - PASS 1：`OMSetRenderTargets(2, {albedo RTV, normal RTV}, FALSE, &depth DSV)`，`ClearRenderTargetView` x2（`kAlbedoClear`、`kNormalClear`）+ `ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0)`，`SetGraphicsRootSignature` / `SetPipelineState`（G-buffer 一对），`SetGraphicsRoot32BitConstants(0, 32, &frame, 0)`，`IASetVertexBuffers`，`IASetIndexBuffer`，`DrawIndexedInstanced(36, 1, 0, 0, 0)`。
   - 一次 `ResourceBarrier(3, ...)` 批次：albedo `RENDER_TARGET → PIXEL_SHADER_RESOURCE`，normal `RENDER_TARGET → PIXEL_SHADER_RESOURCE`，depth `DEPTH_WRITE → PIXEL_SHADER_RESOURCE`。
   - PASS 2：后备缓冲 `PRESENT → RENDER_TARGET`，`OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr)`（无 DSV），`ClearRenderTargetView(backBufferRtv, common::kClearColor)`，`SetGraphicsRootSignature` / `SetPipelineState`（lighting 一对），`SetDescriptorHeaps(1, &srvHeap)`，`SetGraphicsRootDescriptorTable(0, GbufferSrvTableHandle())`，`DrawInstanced(3, 1, 0, 0)`。
   - 后备缓冲 `RENDER_TARGET → PRESENT`，然后用第二个 `ResourceBarrier(3, ...)` 批次把 albedo + normal 还原为 `PIXEL_SHADER_RESOURCE → RENDER_TARGET`、depth 还原为 `PIXEL_SHADER_RESOURCE → DEPTH_WRITE`，供下一帧使用。
6. `Shutdown` —— ComPtrs 释放两个 PSO、两个根签名、SRV 堆、RTV/DSV 堆、G-buffer 资源、立方体缓冲；runner 在此之前会调用 `WaitForGpu()`。

## Vulkan 关键步骤

1. **G-buffer render pass**（`CreateGbufferRenderPass`）—— 按索引顺序三个附件：0 albedo `VK_FORMAT_R8G8B8A8_UNORM`，1 normal `VK_FORMAT_R16G16B16A16_SFLOAT`，2 depth `VK_FORMAT_D32_SFLOAT`。三者都 `loadOp = CLEAR`、`storeOp = STORE`（深度会被 pass 2 采样，所以绝不能是 `DONT_CARE`）。Albedo/normal 的 `initialLayout = finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`；深度 `initialLayout = finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`。一个 subpass：`colorAttachmentCount = 2`，`pColorAttachments = {{0, COLOR_ATTACHMENT_OPTIMAL}, {1, COLOR_ATTACHMENT_OPTIMAL}}`，`pDepthStencilAttachment = {2, DEPTH_STENCIL_ATTACHMENT_OPTIMAL}`。两个 subpass 依赖：`EXTERNAL → 0`（srcStage `COLOR_ATTACHMENT_OUTPUT | EARLY_FRAGMENT_TESTS`，dstStage 同样 + `LATE_FRAGMENT_TESTS`，dstAccess `COLOR_ATTACHMENT_WRITE | DEPTH_STENCIL_ATTACHMENT_WRITE`）和 `0 → EXTERNAL`（srcStage `COLOR_ATTACHMENT_OUTPUT | LATE_FRAGMENT_TESTS`，srcAccess `COLOR_ATTACHMENT_WRITE | DEPTH_STENCIL_ATTACHMENT_WRITE`，dstStage `FRAGMENT_SHADER | COLOR_ATTACHMENT_OUTPUT`，dstAccess `SHADER_READ | COLOR_ATTACHMENT_WRITE`）。
2. **图像与视图**（`CreateGbufferTargets`）—— albedo + normal：`VkImage`，`usage = COLOR_ATTACHMENT_BIT | SAMPLED_BIT`，格式如上，extent = swapchain extent。深度：`VK_FORMAT_D32_SFLOAT`，`usage = DEPTH_STENCIL_ATTACHMENT_BIT | SAMPLED_BIT`。每张图像创建两个 `VkImageView`，对应 D3D12 的 RTV/SRV、DSV/SRV 拆分：`m_colorAttachmentViews[i]` 进 framebuffer，`m_colorSampledViews[i]` 进描述符集；`m_depthAttachmentView`（`DEPTH` aspect）进 framebuffer，`m_depthSampledView`（`DEPTH` aspect、格式 `D32_SFLOAT`——采样在 `.r` 返回深度）进描述符集。一个 `VkFramebuffer`，附件列表 `{albedo, normal, depth}` = render pass 索引 `{0, 1, 2}`。一次性命令缓冲把所有图像从 `UNDEFINED → 它们 render pass 用的布局`（albedo/normal → `COLOR_ATTACHMENT_OPTIMAL`，depth → `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`），因为 render pass 的 `initialLayout` 承诺这些布局（D3D12 靠创建时的初始状态做到）。
3. **几何**（`CreateGeometryBuffers`）—— 8 × `common::VertexPC`（192 字节）放入 `VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`，36 个 `uint16_t` 索引放入 `VK_BUFFER_USAGE_INDEX_BUFFER_BIT`，两者都是 `HOST_VISIBLE | HOST_COHERENT`（D3D12：UPLOAD 堆）。数组内容与 D3D12 对应实现相同。
4. **采样器**（`CreateSampler`）—— `VkSamplerCreateInfo{ magFilter = minFilter = VK_FILTER_NEAREST, mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, addressModeU/V/W = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, anisotropyEnable = VK_FALSE, compareEnable = VK_FALSE, compareOp = VK_COMPARE_OP_NEVER, minLod = 0, maxLod = FLT_MAX, borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, unnormalizedCoordinates = VK_FALSE }` —— 与 D3D12 静态采样器 `s0` 完全对应。
5. **描述符集 0**（`CreateDescriptorResources`）—— 布局：binding 0/1/2 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`（albedo、normal、depth），binding 3 `VK_DESCRIPTOR_TYPE_SAMPLER`，全部 `stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT`（对应 `deferred_mrt_lighting.hlsl` 中的 `[[vk::binding(0..2, 0)]] Texture2D<...> gAlbedo/gNormal/gDepth` 与 `[[vk::binding(3, 0)]] SamplerState gSampler`）。池：3 个 `SAMPLED_IMAGE` + 1 个 `SAMPLER`，`maxSets = 1`。`Init` 中一次 `vkUpdateDescriptorSets(4, ...)`：三个采样视图的 `imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`（pass 2 运行时图像所处的布局）+ 采样器。描述符集从不改变，写一次，每帧绑定。
6. **两条管线**（`CreatePipelines`），都使用负高度 viewport（`viewport.y = height`，`viewport.height = -height`）：
   - G-buffer：绑定 `m_gbufferRenderPass`；顶点输入 binding 0 步长 24 + `common::VertexPCAttributes()`（location 0/1）；`VkPipelineRasterizationStateCreateInfo{ cullMode = VK_CULL_MODE_BACK_BIT, frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE }`；`VkPipelineDepthStencilStateCreateInfo{ depthTestEnable = VK_TRUE, depthWriteEnable = VK_TRUE, depthCompareOp = VK_COMPARE_OP_LESS }`；`VkPipelineColorBlendStateCreateInfo{ attachmentCount = 2 }`，两个附件都 `blendEnable = VK_FALSE`；`VkPipelineLayout` 带 `setLayoutCount = 0` 和一个 `VkPushConstantRange{ stageFlags = VERTEX | FRAGMENT, offset = 0, size = 128 }`；shader `deferred_mrt_gbuffer.vs.spv` / `.ps.spv`。
   - Lighting：绑定 `m_context->RenderPass()`（VkContext 自带的 swapchain render pass：clear → `PRESENT_SRC_KHR`）；空顶点输入；`cullMode = VK_CULL_MODE_NONE`；深度测试/写入关闭（那个 render pass 也没有深度附件）；一个附件禁用 blend；`VkPipelineLayout` 带 `setLayoutCount = 1`（`m_descriptorSetLayout`）且没有 push constants；shader `deferred_mrt_lighting.vs.spv` / `.ps.spv`。
7. **每帧**（`DeferredMrtDemo.h` 中的 `RenderFrame`）—— `frame = context.BeginFrame()`，`vkBeginCommandBuffer`：
   - PASS 1：`VkRenderPassBeginInfo{ m_gbufferRenderPass, m_gbufferFramebuffer, 3 clear values (albedo, normal, depth) }` → `vkCmdBeginRenderPass` → `vkCmdBindPipeline(gbuffer)` → `vkCmdPushConstants(gbufferLayout, VERTEX | FRAGMENT, 0, 128, &frameData)` → `vkCmdBindVertexBuffers(0, 1, &vertexBuffer, &0)` → `vkCmdBindIndexBuffer(indexBuffer, 0, VK_INDEX_TYPE_UINT16)` → `vkCmdDrawIndexed(36, 1, 0, 0, 0)` → `vkCmdEndRenderPass`。
   - 屏障：对 albedo 和 normal 调用 `RecordColorBarrier`（`COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL`，srcStage `COLOR_ATTACHMENT_OUTPUT`，srcAccess `COLOR_ATTACHMENT_WRITE`，dstStage `FRAGMENT_SHADER`，dstAccess `SHADER_READ`），对深度调用 `RecordDepthBarrier`（`DEPTH_STENCIL_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL`，srcStage `LATE_FRAGMENT_TESTS`，srcAccess `DEPTH_STENCIL_ATTACHMENT_WRITE`，dstStage `FRAGMENT_SHADER`，dstAccess `SHADER_READ`）——只覆盖 DEPTH aspect。
   - PASS 2：`VkRenderPassBeginInfo{ context.RenderPass(), context.Framebuffer(frame.imageIndex), 1 clear value kClearColor }` → `vkCmdBeginRenderPass` → `vkCmdBindPipeline(lighting)` → `vkCmdBindDescriptorSets(GRAPHICS, lightingLayout, 0, 1, &lightingSet, 0, nullptr)` → `vkCmdDraw(3, 1, 0, 0)` → `vkCmdEndRenderPass`。
   - 反向屏障：albedo + normal `SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL`（srcStage `FRAGMENT_SHADER`，srcAccess `SHADER_READ`，dstStage `COLOR_ATTACHMENT_OUTPUT`，dstAccess `COLOR_ATTACHMENT_WRITE`）；depth `SHADER_READ_ONLY_OPTIMAL → DEPTH_STENCIL_ATTACHMENT_OPTIMAL`（dstStage `EARLY_FRAGMENT_TESTS | LATE_FRAGMENT_TESTS`，dstAccess `DEPTH_STENCIL_ATTACHMENT_READ | DEPTH_STENCIL_ATTACHMENT_WRITE`）。
   - `vkEndCommandBuffer` → `context.EndFrame(frame)`（提交 + present；后备缓冲的 `PRESENT_SRC_KHR` ↔ 颜色附件转换由 VkContext 的 render pass 处理）。
8. `Shutdown` —— 按创建逆序释放：两条管线、两个管线布局、描述符池（释放描述符集）、描述符集布局、采样器、顶点/索引缓冲 + 内存、framebuffer、深度视图/图像/内存、逐目标的附件视图 + 采样视图/图像/内存、G-buffer render pass；runner 会调用 `WaitIdle()` 并在之后关闭 context。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 第二颜色输出（MRT） | `PSOutput { SV_Target0, SV_Target1 }`，PSO `NumRenderTargets = 2`，`RTVFormats[0..1]`，`OMSetRenderTargets(2, rtvs, FALSE, &dsv)` | subpass `colorAttachmentCount = 2` + 两个 `VkAttachmentReference`，framebuffer 含两个颜色视图，`VkPipelineColorBlendStateCreateInfo::attachmentCount = 2` |
| Albedo 目标 | `CreateCommittedResource` `R8G8B8A8_UNORM`（DEFAULT）+ `CreateRenderTargetView` + `CreateShaderResourceView` | `VkImage` `VK_FORMAT_R8G8B8A8_UNORM`（`COLOR_ATTACHMENT_BIT \| SAMPLED_BIT`）+ 附件视图 + 采样视图 |
| Normal 目标 | `R16G16B16A16_FLOAT`（DEFAULT）+ RTV + SRV | `VK_FORMAT_R16G16B16A16_SFLOAT` + 附件视图 + 采样视图 |
| Pass 2 采样的深度目标 | `D32_FLOAT`（DEFAULT）+ `CreateDepthStencilView` + `Format = DXGI_FORMAT_R32_FLOAT` 的 SRV | `VK_FORMAT_D32_SFLOAT`（`DEPTH_STENCIL_ATTACHMENT_BIT \| SAMPLED_BIT`）+ `DEPTH` aspect 附件视图 + 作为 `SAMPLED_IMAGE` 绑定的 `DEPTH` aspect 采样视图 |
| 目标初始状态 | 资源创建时就是 `D3D12_RESOURCE_STATE_RENDER_TARGET` / `D3D12_RESOURCE_STATE_DEPTH_WRITE` | `CreateGbufferTargets` 中一次性 `vkCmdPipelineBarrier` `UNDEFINED → COLOR_ATTACHMENT_OPTIMAL` / `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` |
| 清屏 | `ClearRenderTargetView` x2 + `ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0)` | 3 个 `VkClearValue` + 附件 `loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR` |
| Pass 1 → pass 2 同步 | 一次 `ResourceBarrier(3, ...)`：2× `RENDER_TARGET → PIXEL_SHADER_RESOURCE` + `DEPTH_WRITE → PIXEL_SHADER_RESOURCE` | 显式 `vkCmdPipelineBarrier`（`VkImageMemoryBarrier`）：颜色 `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL`（srcStage `COLOR_ATTACHMENT_OUTPUT`），深度 `DEPTH_STENCIL_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL`（srcStage `LATE_FRAGMENT_TESTS`） |
| Pass 2 → 下一帧同步 | 一次 `ResourceBarrier(3, ...)`：2× `PIXEL_SHADER_RESOURCE → RENDER_TARGET` + `PIXEL_SHADER_RESOURCE → DEPTH_WRITE` | `recordColorBarrier` 切回 `COLOR_ATTACHMENT_OPTIMAL`，`recordDepthBarrier` 切回 `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`（srcStage `FRAGMENT_SHADER`，srcAccess `SHADER_READ`） |
| G-buffer 管线常量 | 根签名：32 个 `b0` 根常量，VERTEX \| PIXEL 可见（`SetGraphicsRoot32BitConstants(0, 32, &frame, 0)`） | `VkPushConstantRange{ VERTEX \| FRAGMENT, 0, sizeof(FrameData) = 128 }` + `vkCmdPushConstants` |
| G-buffer 光栅状态 | `CullMode = BACK`，`FrontCounterClockwise = TRUE`，`DepthEnable = TRUE`，`DepthWriteMask = ALL`，`DepthFunc = LESS` | `cullMode = BACK`，`frontFace = COUNTER_CLOCKWISE`，`depthTestEnable = TRUE`，`depthWriteEnable = TRUE`，`depthCompareOp = LESS`（负高度 viewport） |
| Lighting 输入 | 描述符表 `t0..t2` SRV（albedo、normal、depth）+ 根签名里的静态采样器 `s0` | 描述符集 0：binding 0-2 `SAMPLED_IMAGE` + binding 3 `SAMPLER`，`FRAGMENT` 阶段 |
| 采样器状态 | `D3D12_STATIC_SAMPLER_DESC{ MIN_MAG_MIP_POINT, CLAMP x3, COMPARISON_FUNC_NEVER, MaxAnisotropy 1, MaxLOD FLT_MAX, OPAQUE_BLACK }` | `VkSamplerCreateInfo{ NEAREST, NEAREST, MIPMAP_NEAREST, CLAMP_TO_EDGE x3, anisotropyEnable = FALSE, compareEnable = FALSE, compareOp = NEVER, minLod 0, maxLod FLT_MAX }` |
| Lighting 管线 | `NumRenderTargets = 1`（后备缓冲格式），`DSVFormat = UNKNOWN`，`DepthEnable = FALSE`，`CULL_MODE_NONE`，空输入布局 | `m_context->RenderPass()`（swapchain 格式，`PRESENT_SRC_KHR`），深度测试/写入关闭，`cullMode = NONE`，空 `VkPipelineVertexInputStateCreateInfo` |
| 每帧绘制调用 | `DrawIndexedInstanced(36, 1, 0, 0, 0)` 然后 `DrawInstanced(3, 1, 0, 0)` | `vkCmdDrawIndexed(36, 1, 0, 0, 0)` 然后 `vkCmdDraw(3, 1, 0, 0)` |
| Pass 2 的后备缓冲 | 手动在 pass 前后 `PRESENT → RENDER_TARGET` / `RENDER_TARGET → PRESENT` 屏障 | 由 `m_context->RenderPass()`（`initialLayout UNDEFINED`、`finalLayout PRESENT_SRC_KHR`）+ `context.EndFrame` 处理 |
| 清理 | `Shutdown` 中 ComPtrs（PSO、根签名、堆、资源、缓冲） | `Shutdown` 中 `vkDestroyPipeline` x2、`vkDestroyPipelineLayout` x2、`vkDestroyDescriptorPool`、`vkDestroyDescriptorSetLayout`、`vkDestroySampler`、缓冲 + 内存、framebuffer、深度 + 颜色视图/图像/内存、`vkDestroyRenderPass` |

## 踩坑

- **Vulkan validation："layout of image ... is COLOR_ATTACHMENT_OPTIMAL, but descriptor expects SHADER_READ_ONLY_OPTIMAL"（或采样时图像布局不对）** —— render pass 只转换**它自己**的附件。G-buffer 图像是 pass 1 的附件，但在 pass 2（VkContext 的 swapchain pass，只有一个颜色附件）里只是被采样，因此二者之间不会自动 transition：pass 1 `vkCmdEndRenderPass` 之后的向前屏障，以及 pass 2 之后的恢复屏障都必不可少。对称地，描述符里的 `imageLayout` 必须等于 pass 2 运行时图像所在布局（`SHADER_READ_ONLY_OPTIMAL`），render pass 的 `initialLayout` 必须等于下一帧 pass 1 开始时图像所在布局（`COLOR_ATTACHMENT_OPTIMAL` / `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`）——pass 2 之后的恢复屏障正是在兑现这个承诺。
- **Pass 2 采样深度处处读到 1.0 / 深度可视化全黑** —— 深度附件的 `storeOp` 必须是 `VK_ATTACHMENT_STORE_OP_STORE`（D3D12 没有 store op，深度自然保留）。设成 `DONT_CARE`（`depth_test` 的常见习惯）会让驱动跳过写回；pass 内深度仍正常，但对采样器来说之后就是垃圾值或清屏值。同样，深度 transition 必须覆盖 `DEPTH` aspect（`VK_IMAGE_ASPECT_DEPTH_BIT`）——对深度图用 `COLOR` aspect 做屏障是 validation 错误，也不会排序深度写入。
- **D3D12 validation："CreateShaderResourceView: The Format (DXGI_FORMAT_D32_FLOAT) is not supported for a SRV"** —— DSV 用 `D32_FLOAT`，但该资源的 SRV typed view 必须是 `DXGI_FORMAT_R32_FLOAT`（深度 texel 作为单个 float 出现在 `.r`）。Vulkan 侧是相反陷阱：不要创建深度图的 `R32_SFLOAT` 视图（那需要 format-list 设备或 typeless 技巧）；用 `VK_FORMAT_D32_SFLOAT` + aspect `DEPTH`——Vulkan 允许采样深度图，值在 `.r` 返回，这正是 `Texture2D<float> gDepth` 读取的内容。两端最终在 shader 中拿到相同的 0..1 原始深度。
- **画面上下翻转 / 深度与光照半屏交换** —— 这里每条 Vulkan 管线都使用负高度 viewport（`height = -h`，与 `depth_test` / `render_to_texture` 一致），让 G-buffer 图像与 D3D12 的左上角原点方向一致。光照 pass 的全屏三角形随后用与 `render_to_texture_present.hlsl` 相同的 `uv → clip` 映射，直接从 `gl_VertexIndex` 计算 `uv`（`uv (0,0)` → clip `(-1, 1)`），因此无需翻转 UV；若改了 viewport 符号却不在 shader 里翻转 UV，整屏会镜像（并把 `uv.x < 0.50` 换到错误一侧）。
- **D3D12 debug layer："The pipeline state has IndependentBlendEnable FALSE but RenderTarget[1].BlendEnable is..." / 第二个目标被混合** —— `NumRenderTargets = 2` 时 D3D12 blend state 必须描述每个目标（`RenderTarget[0]` 与 `RenderTarget[1]`，两者 `BlendEnable = FALSE`）；Vulkan 的 `VkPipelineColorBlendStateCreateInfo` 需要 `attachmentCount = 2` 和两项 `VkPipelineColorBlendAttachmentState` 数组（不能只给一个共享状态）。缺少第二项要么触发 validation，要么让目标 1 写入掩码未定义。
- **Normal G-buffer 颜色在调试器里看着「不对」** —— normal 目标是 `R16G16B16A16_FLOAT`，存 `n * 0.5 + 0.5`，清屏值是编码后的 `+Z` 法线 `(0, 0, 1, 1)`（即原始法线 `(0,0,1)`）。光照 shader 解码为 `encoded * 2 - 1`（省略 `normalize`）：法线是由纯旋转 `Frame.world` 旋转的单位轴向量（某一分量为 ±1），解码后已经是单位长度，再归一化是多余的。G-buffer 背景（无几何）的 albedo 是暗色清屏值 `(0.08, 0.10, 0.14)`，normal 是 `+Z`，所以光照半边背景像素就是黑色（`albedo * ...` 极小），不是错误。
- **逐顶点立方体没有法线——法线从哪来？** `depth_test` 立方体是 `common::VertexPC`（只有位置 + 颜色），所以 `deferred_mrt_gbuffer.hlsl` 用插值后的 cube-local 位置逐片元重建面法线（`localPosition` 在 `[-1, 1]`）：绝对值最大的分量确定面轴，符号给出朝外方向，再用 push constant `world` 做 `mul(float4(localNormal, 0), Frame.world)` 旋转到世界空间。没有顶点法线属性，没有 `ddx/ddy` 导数叉积（其符号在 Vulkan 负高度 viewport 下会反过来，导致两端法线镜像），也不需要逆转置（world 是纯旋转）。
- **两个后端逐位一致，但在门禁里仍按普通像素对比较** —— `deferred_mrt` 输出是确定性的：冻结的 `--frames 30 --freeze-time 0.723 --screenshot` 图像逐字节一致（相同 SHA-256，0 个差异像素），因此 `scripts/verify.ps1` 像 `depth_test` 一样把它当普通像素对比较（`BeyondTol 0.000%`、`MaxDelta 0`）。本示例没有任何计时或驱动不确定性。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 仅 Vulkan 的 validation layer 警告，来自 `vk::Context` 零初始化标志；共享白名单上的已知误报（`scripts/known-warnings.txt`、`docs/verification.md`），不是本 demo 的缺陷（与所有其他 Vulkan demo 相同）。
- **`--freeze-time` 只固定动画** —— 立方体姿态由 `info.time` 决定；G-buffer/目标反正每帧重建。只在比较截图时对两个后端使用 `--freeze-time 0.723`。

## 验证

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（T47 worktree 内 `build.bat clean t47v1`） | PASS —— `d3d12_deferred_mrt` 链接成功（Build OK，26 个可执行文件） | PASS —— `vulkan_deferred_mrt` 由 `source/deferred_mrt/vulkan/*` 链接成功（Build OK） |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单内 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| G-buffer 设置日志行 | `[INFO] [DeferredMRT] G-buffer 1280x720 albedo R8G8B8A8_UNORM + normal R16G16B16A16_FLOAT + D32_FLOAT depth ready; 2 RTVs, 1 DSV, 3 SRVs (albedo/normal/depth as R32_FLOAT)` | `[INFO] [DeferredMRT] G-buffer 1280x720 albedo R8G8B8A8_UNORM + normal R16G16B16A16_SFLOAT + D32_SFLOAT depth ready (VkImage COLOR_ATTACHMENT\|DEPTH_STENCIL_ATTACHMENT + SAMPLED; attachment + sampled views); lighting sampler POINT+CLAMP` |
| 管线日志行 | `[INFO] PSO created (G-buffer pass -> 2 MRTs R8G8B8A8_UNORM + R16G16B16A16_FLOAT + D32_FLOAT depth; lighting pass -> back buffer, 3 SRVs + POINT/CLAMP sampler, no depth)` | `[INFO] VkPipeline created (G-buffer pass -> 2 MRT attachments R8G8B8A8_UNORM + R16G16B16A16_SFLOAT + D32_SFLOAT depth, back-face culling; lighting pass -> back buffer, 3 sampled images + POINT/CLAMP sampler, no depth)` |
| 最后日志行（`--frames 120`） | `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--self-test`（`--frames 30 --freeze-time 0.723 --self-test`） | PASS —— `[INFO] [self-test] PASS: 548409 pixels differ from the clear color`（exit 0） | PASS —— `[INFO] [self-test] PASS: 548409 pixels differ from the clear color`（exit 0） |
| 截图比较（`ΔRGB ≤ 8`；两端 `--frames 30 --freeze-time 0.723 --screenshot`） | 1280x720 PPM P6，2,764,816 字节，SHA-256 `1F9C9279706CEF0CA117C96DE838CC6559A0576D688A653DE0C95B12EC5F6E1E` | **逐字节一致** —— 0 个差异像素，相同 SHA-256 与大小 —— **PASS**（第二次 Vulkan 运行复现相同哈希：确定性） |
| 门禁 `scripts/verify.ps1 -SkipBuild -BuildTag t47v1` | `d3d12_deferred_mrt` 0 err / 0 bad warn —— PASS（2.4 s）；pair `deferred_mrt` `BeyondTol 0.000%`、`MaxDelta 0` —— PASS | `vulkan_deferred_mrt` 0 err / 0 bad warn —— PASS（2.4 s）；同一 pair 行 |

该次 T47 运行的完整门禁结果为 26 个目标 / 11 个像素对 / 3 个功能检查（26 targets = 13 对 demo × 2 后端；这是 `deferred_mrt` 落地时的历史快照，当前门禁基线见 [verification.md](verification.md)）。

结果：PASS —— 两端均可构建，120 帧运行 exit 0、零 `[ERROR]`，仅有白名单 Vulkan swapchain 警告，自检报告相同的 548,409 个非清屏像素，冻结的 G-buffer/光照截图在 D3D12 与 Vulkan 之间逐字节一致。工具：`scripts/verify.ps1` 构建表中每个 demo 并运行 `--frames 120`；基线位于 [verification.md](verification.md)。

---

### 提交前自查清单

- [x] 标题完全一致：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / D3D12 ↔ Vulkan 对照表 / 踩坑 / 验证。
- [x] demo 名与目录 `source/deferred_mrt/`、shader set `deferred_mrt_gbuffer.hlsl` + `deferred_mrt_lighting.hlsl`、目标 `d3d12_deferred_mrt` / `vulkan_deferred_mrt` 匹配。
- [x] 页面中每个 API 名都在源码中原样出现。
- [x] 验证数字抄自真实运行，不是估算。
- [ ] `docs/learning-path.md` 链接本页并列出该 demo。（本次改动已更新。）