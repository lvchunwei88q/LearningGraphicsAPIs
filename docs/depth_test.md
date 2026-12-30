# `depth_test` —— 带索引的 3D 立方体 + 真正的深度缓冲

你会看到：一个彩色立方体绕 Y 轴缓慢自转、同时绕 X 轴倾斜，开启背面剔除并使用 D32 深度缓冲，因此只有朝向相机的面可见。
目标：`d3d12_depth_test`、`vulkan_depth_test` —— HLSL：`shaders/depth_test.hlsl` —— 源码：`source/depth_test/d3d12/`、`source/depth_test/vulkan/`。

## 展示什么

- **索引缓冲 + 索引绘制** —— 8 个立方体角点在顶点缓冲中只存一份，12 个三角形通过 36 个 `uint16` 索引复用它们。前面的平面示例每个三角形都单独写顶点（或用 `SV_VertexID` 生成）；若立方体使用 36 个独立顶点，顶点数据会多出两倍，而且共享角点处的颜色渐变会断掉。
- **真正的深度缓冲** —— 只有颜色缓冲无法分辨哪个片元在前：后画的面会盖住先画的一切。`D32` 深度附件（清为 `1.0`、`LESS` 比较、开启深度写入）为每个像素保留最近的片元，因此被遮挡的面由硬件剔除，与三角形绘制顺序无关。
- **MVP 变换** —— 每个顶点在 GPU 上乘以 `projection * view * world`，把前面三个 2D 示例带进 3D。矩阵由 `common/CommonMath.h` 构建，两个后端上传相同的 64 字节。
- **背面剔除** —— 6 个面从外侧看都是逆时针（CCW）绕序；光栅化器在片元着色器运行前剔除顺时针背面（D3D12：`CullMode = BACK` + `FrontCounterClockwise = TRUE`；Vulkan：`VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE`）。

本示例的重点是**深度附件**：索引缓冲、MVP、剔除等其他内容都只是为了构造一个 3D 物体，让它的正面和背面必须靠深度来区分。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_depth_test.exe --frames 120
.\out\debug\bin\vulkan_depth_test.exe --frames 120
```

- 屏幕上预期：黑色窗口中央有一个立方体，半边长 1 个单位，从 `(2.6, 2.0, 3.4)` 处以 0.9 rad 垂直视场角观察。它绕 Y 轴以 0.8 rad/s 旋转，绕 X 轴以 0.8 × 0.6 rad/s 倾斜（两者都由 `info.time` 推导），因此三个可见面持续变化。
- 操作：按 `ESC` 或关闭窗口退出；`--frames N` 渲染 N 帧后自动退出（`0` 表示一直运行到关闭）。`--screenshot <out.ppm>` 保存最后一帧（1280x720 PPM P6），`--self-test` 检查画面不只是清屏色。`--freeze-time <seconds>` 每帧固定 `info.time`（delta time 为 0），使立方体保持同一姿态，两个后端的截图可直接比较：
  ```powershell
  .\out\debug\bin\d3d12_depth_test.exe --frames 30 --freeze-time 0.723 --screenshot d3d.ppm
  .\out\debug\bin\vulkan_depth_test.exe --frames 30 --freeze-time 0.723 --screenshot vk.ppm
  ```
- 成功时退出码为 `0`；失败会向 stdout 打印 `[ERROR] ...` 并返回 `1`。
- 依赖：除仓库 README 的要求外没有其他依赖。

## D3D12 关键步骤

1. `CreateGraphicsPipelineState` → 根签名：`CreateRootSignature` 创建含一个 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS` 参数（`ShaderRegister = 0`、`Num32BitValues = 16` = 64 字节、`D3D12_SHADER_VISIBILITY_VERTEX`）的根签名，由 `D3D12SerializeRootSignature` 序列化，并带 `D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`。没有 CBV 描述符堆，也没有 256 字节 upload buffer：矩阵内联在命令流中传递。
2. `CreateCommittedResource`（深度）—— `D3D12_HEAP_TYPE_DEFAULT`、`D3D12_RESOURCE_DIMENSION_TEXTURE2D`、格式 `DXGI_FORMAT_D32_FLOAT`、`D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`、初始状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE`，并带 `D3D12_CLEAR_VALUE{ .Format = DXGI_FORMAT_D32_FLOAT, .DepthStencil = {1.0f, 0} }`。
3. `CreateDescriptorHeap` + `CreateDepthStencilView` —— 创建 `D3D12_DESCRIPTOR_HEAP_TYPE_DSV` 堆（1 个描述符，不对 shader 可见）和 `D3D12_DEPTH_STENCIL_VIEW_DESC`（`Format = DXGI_FORMAT_D32_FLOAT`、`ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D`、`Flags = D3D12_DSV_FLAG_NONE`）。只在 `Init` 中创建一次；窗口尺寸固定，无需逐帧重建。
4. `CreateCommittedResource`（几何）—— 顶点缓冲（`sizeof(common::VertexPC) * 8 = 192` 字节）和索引缓冲（36 × `uint16` = 72 字节）放在 `D3D12_HEAP_TYPE_UPLOAD` 堆，初始状态 `D3D12_RESOURCE_STATE_GENERIC_READ`；`Map` → `memcpy` → `Unmap`。`D3D12_VERTEX_BUFFER_VIEW.StrideInBytes = 24`；`D3D12_INDEX_BUFFER_VIEW.Format = DXGI_FORMAT_R16_UINT`。
5. `CreateGraphicsPipelineState` —— `D3D12_GRAPHICS_PIPELINE_STATE_DESC` 的 `InputLayout` 来自 `common::VertexPCInputLayout()`（`POSITION` 为 `R32G32B32_FLOAT` @ 0，`COLOR` 为 `R32G32B32_FLOAT` @ 12）；`RasterizerState.CullMode = D3D12_CULL_MODE_BACK`、`FrontCounterClockwise = TRUE`；`DepthStencilState.DepthEnable = TRUE`、`DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL`、`DepthFunc = D3D12_COMPARISON_FUNC_LESS`；`DSVFormat = DXGI_FORMAT_D32_FLOAT`、`RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM`。
6. 每帧 `RenderFrame` —— 命令列表在 `Init` 中创建一次（`CreateCommandList`，direct 类型，创建后立即关闭），此处重置；`ResourceBarrier` 把后备缓冲从 `PRESENT` 转到 `RENDER_TARGET`；`OMSetRenderTargets(1, &rtv, FALSE, &dsv)`（第三个参数是 DSV）；`ClearRenderTargetView(rtv, common::kClearColor, ...)`；`ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ...)`；`RSSetViewports` / `RSSetScissorRects`；`SetGraphicsRootSignature`；`SetPipelineState`；计算 `mvp = Multiply(projection, Multiply(view, world))`；`SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)`；`IASetVertexBuffers(0, 1, &m_vertexBufferView)`；`IASetIndexBuffer(&m_indexBufferView)`；`IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST)`；`DrawIndexedInstanced(36, 1, 0, 0, 0)`；`ResourceBarrier` 把后备缓冲从 `RENDER_TARGET` 转回 `PRESENT`；帧末用 `m_context->EndFrame(slot, m_cmdList.Get())` 执行并呈现。
7. 清理 —— `Shutdown` 在 `Context::Shutdown` 之前重置 `m_cmdList`、`m_pipelineState`、`m_rootSignature`、`m_vertexBuffer`、`m_indexBuffer`、`m_depthBuffer`、`m_dsvHeap`（在 `DemoRunner` 的 `WaitForGpu()` 之后）。

## Vulkan 关键步骤

1. `vkCreateRenderPass`（`CreateRenderPass`）—— `VkRenderPassCreateInfo` 包含两个 `VkAttachmentDescription`：
   - 附件 0，颜色：swap chain 格式、`loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR`、`storeOp = VK_ATTACHMENT_STORE_OP_STORE`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`、`finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`；
   - 附件 1，深度：`VK_FORMAT_D32_SFLOAT`、`loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR`、`storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`、`finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`。

   `VkAttachmentReference colorRef {attachment = 0, COLOR_ATTACHMENT_OPTIMAL}`，`depthRef {attachment = 1, DEPTH_STENCIL_ATTACHMENT_OPTIMAL}`；`VkSubpassDescription` 的 `pColorAttachments` 指向 `colorRef`、`pDepthStencilAttachment` 指向 `depthRef`；来自 `VK_SUBPASS_EXTERNAL` 的 `VkSubpassDependency` 覆盖 `COLOR_ATTACHMENT_OUTPUT` 和 `EARLY/LATE_FRAGMENT_TESTS`。
2. `vkGetSwapchainImagesKHR` + `vkCreateImageView`（`CreateColorImageViews`、`VkImageViewCreateInfo`）—— 每张 swap chain 图像创建一个 `VK_IMAGE_ASPECT_COLOR_BIT` 视图，由 demo 自行创建，因为 `vk::Context` 自带的 render pass 只有颜色附件（见「踩坑」）。
3. `vkCreateImage`（`CreateDepthResources`、`VkImageCreateInfo` + `VkMemoryAllocateInfo`）—— `VK_IMAGE_TYPE_2D`、`VK_FORMAT_D32_SFLOAT`、extent = `context->Extent()`、`mipLevels = 1`、`arrayLayers = 1`、`samples = VK_SAMPLE_COUNT_1_BIT`、`tiling = VK_IMAGE_TILING_OPTIMAL`、`usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`。内存：`vkGetImageMemoryRequirements` → 用第一个 `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` 类型调用 `vkAllocateMemory` → `vkBindImageMemory`。视图：`vkCreateImageView`，`viewType = VK_IMAGE_VIEW_TYPE_2D`、`format = VK_FORMAT_D32_SFLOAT`、`subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT`。
4. `vkCreateFramebuffer`（`CreateFramebuffers`、`VkFramebufferCreateInfo`）—— `attachmentCount = 2`、`pAttachments = {color view, depth view}`（顺序必须与 render pass 索引 0/1 一致）、`width/height` 为 swap chain extent、`layers = 1`；每张 swap chain 图像一个 framebuffer。
5. `vkCreateBuffer`（`CreateGeometryBuffers` → `CreateHostBuffer`、`VkBufferCreateInfo`）—— 顶点缓冲（`VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`，192 字节）和索引缓冲（`VK_BUFFER_USAGE_INDEX_BUFFER_BIT`，72 字节），都使用 `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`；`vkMapMemory` → `memcpy` → `vkUnmapMemory`。管线顶点输入：`VkPipelineVertexInputStateCreateInfo` 由 `common::VertexBindingDescription(sizeof(common::VertexPC))`（步长 24）和 `common::VertexPCAttributes()` 提供（location 0 `VK_FORMAT_R32G32B32_SFLOAT` @ 0，location 1 `VK_FORMAT_R32G32B32_SFLOAT` @ 12）。
6. `vkCreateShaderModule` + `vkCreatePipelineLayout`（`VkPipelineLayoutCreateInfo`）+ `vkCreateGraphicsPipelines`（`CreatePipeline`、`VkGraphicsPipelineCreateInfo`）—— 阶段是读取 `depth_test.vs.spv` / `depth_test.ps.spv`、入口点为 `"main"` 的 `VkPipelineShaderStageCreateInfo`；`VkPipelineInputAssemblyStateCreateInfo.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST`；`VkPipelineViewportStateCreateInfo` 使用负高度 `VkViewport`（`y = extent.height`、`height = -extent.height`）；`VkPipelineRasterizationStateCreateInfo.cullMode = VK_CULL_MODE_BACK_BIT`、`.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE`；`VkPipelineDepthStencilStateCreateInfo.depthTestEnable = VK_TRUE`、`.depthWriteEnable = VK_TRUE`、`.depthCompareOp = VK_COMPARE_OP_LESS`、`.stencilTestEnable = VK_FALSE`；`VkPipelineMultisampleStateCreateInfo`（1 sample）；`VkPipelineColorBlendStateCreateInfo` 带一个 `VkPipelineColorBlendAttachmentState`（`blendEnable = VK_FALSE`）；管线布局携带一个 `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(TransformData) = 64 }`。管线针对 demo 自己的 `m_renderPass` 创建，因此深度附件格式（`VK_FORMAT_D32_SFLOAT`）也在这里固定。
7. 每帧 `RenderFrame`（`vkBeginCommandBuffer` 带 `VkCommandBufferBeginInfo` … `vkEndCommandBuffer`）—— `VkClearValue clears[2]` = {`common::kClearColor`, `{depth = 1.0f, stencil = 0}}`；`VkRenderPassBeginInfo` 设置 `renderPass = m_renderPass`、`framebuffer = m_framebuffers[frame.imageIndex]`、`clearValueCount = 2`；`vkCmdBeginRenderPass`；`vkCmdBindPipeline`；计算同样的 `mvp`；`vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform)`；`vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset)`；`vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16)`；`vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)`；`vkCmdEndRenderPass`。
8. 清理（`Shutdown`）—— 创建的反序：`vkDestroyPipeline`、`vkDestroyPipelineLayout`、顶点/索引缓冲的 `vkDestroyBuffer` + `vkFreeMemory`、`vkDestroyFramebuffer`（全部）、`vkDestroyImageView`（深度）、`vkDestroyImage`、`vkFreeMemory`、`vkDestroyImageView`（demo 的颜色视图）、`vkDestroyRenderPass` —— 全部在 `Context::Shutdown` 销毁 swap chain 之前完成。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 每帧矩阵绑定 | 含 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`（b0，16 个 DWORD）的根签名 + `SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)` | `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 }` + `vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform)` |
| 深度资源 | `CreateCommittedResource`：`DXGI_FORMAT_D32_FLOAT`、`D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`、初始状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE` | `vkCreateImage`：`VK_FORMAT_D32_SFLOAT`、`VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、`VK_IMAGE_TILING_OPTIMAL` + `vkBindImageMemory`（`VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`） |
| 深度视图 | `D3D12_DESCRIPTOR_HEAP_TYPE_DSV` 堆 + `CreateDepthStencilView`（`D3D12_DSV_DIMENSION_TEXTURE2D`） | `vkCreateImageView`（`VK_IMAGE_VIEW_TYPE_2D`、`VK_IMAGE_ASPECT_DEPTH_BIT`） |
| 声明深度目标 | PSO `DSVFormat = DXGI_FORMAT_D32_FLOAT` + `OMSetRenderTargets(1, &rtv, FALSE, &dsv)` | render pass 附件 1 + `VkSubpassDescription::pDepthStencilAttachment` + `VkFramebuffer` 的 `pAttachments = {color, depth}` |
| 深度清为 1.0 | `ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ...)` | `VkClearValue.depthStencil.depth = 1.0f` + 附件 `loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR` |
| 深度测试状态 | `DepthStencilState.DepthEnable = TRUE`、`DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL`、`DepthFunc = D3D12_COMPARISON_FUNC_LESS` | `VkPipelineDepthStencilStateCreateInfo.depthTestEnable = VK_TRUE`、`depthWriteEnable = VK_TRUE`、`depthCompareOp = VK_COMPARE_OP_LESS` |
| 深度生命周期 | 资源保持 `D3D12_RESOURCE_STATE_DEPTH_WRITE`（无需转换） | `initialLayout = VK_IMAGE_LAYOUT_UNDEFINED` → `finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，`storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE` |
| 顶点缓冲 | `D3D12_VERTEX_BUFFER_VIEW`（`StrideInBytes = sizeof(common::VertexPC)` = 24）+ `IASetVertexBuffers(0, 1, &m_vertexBufferView)` | `VkVertexInputBindingDescription` + `VkVertexInputAttributeDescription`（`common::VertexPCAttributes()`）+ `vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset)` |
| 索引缓冲 | `D3D12_INDEX_BUFFER_VIEW`（`Format = DXGI_FORMAT_R16_UINT`）+ `IASetIndexBuffer(&m_indexBufferView)` | `vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16)` |
| 索引绘制 | `DrawIndexedInstanced(36, 1, 0, 0, 0)` | `vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)` |
| 剔除与正面 | `RasterizerState.CullMode = D3D12_CULL_MODE_BACK`、`FrontCounterClockwise = TRUE` | `cullMode = VK_CULL_MODE_BACK_BIT`、`frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE` |
| 上传路径 | `D3D12_HEAP_TYPE_UPLOAD` + `Map` / `memcpy` / `Unmap`（`D3D12_RESOURCE_STATE_GENERIC_READ`） | `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT \| VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` + `vkMapMemory` / `memcpy` / `vkUnmapMemory` |
| Render pass / 附件 | `ResourceBarrier` `PRESENT → RENDER_TARGET`、`ClearRenderTargetView`、`ClearDepthStencilView`、`ResourceBarrier` `RENDER_TARGET → PRESENT` | `vkCmdBeginRenderPass`（2 个 `VkClearValue`，布局转换由 render pass 完成）、`vkCmdEndRenderPass` |
| 着色器字节码 | `LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso")` → `D3D12_GRAPHICS_PIPELINE_STATE_DESC.VS/PS` | `LoadBinaryFile(SHADER_DIR "/depth_test.vs.spv")` → `VkShaderModuleCreateInfo`，`pName = "main"` |

## 踩坑

- **立方体被渲染成内外翻转（六边形轮廓相同，内部不同：近面被剔除，只看到远面的内侧）** —— Vulkan 的 `frontFace` 起初设成 `VK_FRONT_FACE_CLOCKWISE`，误以为负高度视口会反转绕序。实际不会。推理链如下：
  1. **投影矩阵：** `CommonMath.h` 的 `Perspective()` 保持裁剪空间 Y 向上——它不会为任何 API 翻转 Y。两个后端使用同一矩阵和同一份顶点/索引数据（从外侧看各面均为 CCW）。
  2. **D3D12：** `FrontCounterClockwise = TRUE` 是在 D3D 的 y 向下屏幕空间绕序约定下判断的，该约定已经包含一次 Y 向下镜像——所以从外侧看 CCW 的面就是正面，`D3D12_CULL_MODE_BACK` 剔除另外三个面。
  3. **Vulkan：** NDC 的 Y 向下，因此本示例（与仓库中所有 Vulkan 示例一样）使用负高度 `VkViewport`（`y = extent.height`、`height = -extent.height`）把 Y 翻回来，使画面与 D3D12 相同。该视口翻转抵消了 Vulkan 的 Y 向下 NDC 约定，于是光栅化器判断面绕序时与 D3D12 的测试一样都处于未镜像的方向：正确匹配是 `cullMode = VK_CULL_MODE_BACK_BIT` 配 `frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE`。
  4. **实测证据：** 使用 `frontFace = VK_FRONT_FACE_CLOCKWISE` 时，Vulkan 帧与 D3D12 帧有 17.5% 像素不同，且与反向剔除的 CPU 参考光栅化器仅差 0.0001%（1 px）—— 正好是内外翻转的立方体。使用 `COUNTER_CLOCKWISE` 后，同一时刻 Vulkan 帧与 D3D12 只差约 0.01–0.06%（仅轮廓边缘取整）。关闭剔除（`cullMode = VK_CULL_MODE_NONE`）时整个问题不可见——只有开启剔除后绕序才会暴露。
  最初的冻结契约写的是 `CLOCKWISE`，依据上述证据改为 `COUNTER_CLOCKWISE`（D3D12 侧不变：`FrontCounterClockwise = TRUE` 本来就正确）。
- **深度测试静默失效** —— 颜色缓冲看起来像按绘制顺序覆盖（最后画的面盖住一切）。在 Vulkan 上原因是 render pass 的 `VkSubpassDescription` 没有 `pDepthStencilAttachment`（即使 framebuffer 绑定了深度视图，附件 1 也会被忽略）。在 D3D12 上原因是 `OMSetRenderTargets` 没传 DSV，或 PSO 中 `DepthEnable`/`DepthWriteMask` 仍为 0，或 `DSVFormat` 与资源格式不匹配。多数情况 validation layer 会报错；先检查附件接线。
- **报附件格式不匹配 / framebuffer 创建失败** —— `VkFramebuffer` 附件列表写成了 `{depth view, color view}` 而不是 `{color view, depth view}`；顺序必须与 render pass 附件索引（`VkAttachmentReference::attachment`，0 = 颜色，1 = 深度）一致。
- **`VK_FORMAT_D32_FLOAT` 编译不过** —— Vulkan 格式名是 `VK_FORMAT_D32_SFLOAT`；`D32_FLOAT` 是 D3D 写法（`DXGI_FORMAT_D32_FLOAT`）。同一格式，两个名字。
- **`depth_test` 用自己的 render pass，而不是 `vk::Context` 的** —— `VkContext::RenderPass()` 只有一个附件（颜色）。在 framebuffer 中绑定深度视图时使用它会被 validation 拒绝，而且 `RenderPass()` 没有可以清屏的深度附件。demo 用同一批 swap chain 图像自行构建 `m_renderPass`、`m_colorViews` 和 `m_framebuffers`；`DepthTestDemo.h` 顶部有说明。
- **两个后端 `--frames 30` 截图姿态不同** —— `info.time` 是墙上时钟（`glfwGetTime()`），没有 `--freeze-time` 时两个进程到达第 30 帧的时刻不同，立方体旋转角度不同；这类截图比较会出现约 19.9% 的相位差像素，并非后端缺陷。任何截图比较都要使用 `--freeze-time <seconds>`（两侧取相同值）。
- **Vulkan 捕获模式曾经很慢（已在 37c6844 修复）** —— 在 `--freeze-time` / 末帧捕获改动之前，`--screenshot` / `--self-test` 会让 Vulkan 每帧都捕获并等待：`--frames 120` 约 61.8 s，而无捕获约 3 s。只捕获最后一帧后，30 帧截图约 1 s；如果捕获耗时再次随 `--frames` 线性增长，说明捕获路径又在逐帧运行。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 仅 Vulkan 出现的 validation layer 警告，来自 `vk::Context` 零初始化的 flags。共享白名单中的已知误报（见 `docs/verification.md`），不是本 demo 的缺陷。

## 验证

以下为 zh 分支（commit 基线 + 中文注释，tag `zhmgr`）实测结果：

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（`build.bat clean zhmgr`） | PASS —— exit 0，95 步构建，日志无 `[ERROR]`/`[WARN]` | PASS —— 同一次构建产出 `vulkan_depth_test.exe` |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| 最后日志行 | `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--screenshot` 输出 | 1280x720 PPM P6，2,764,816 字节 | 1280x720 PPM P6，2,764,816 字节 |
| `--self-test`（`--frames 30 --freeze-time 0.723`） | PASS —— 170120 个像素与清屏色不同 | PASS —— 170120 个像素与清屏色不同 |
| 截图比较（`--frames 30 --freeze-time 0.723`，99.5% 像素 `ΔRGB ≤ 8`） | `d3d.ppm`：SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121` | **0 个不同像素（0.000%）**，与 D3D12 的 PPM 逐字节一致（`vk.ppm`，SHA-256 同为 `DE0748E7…0E9121`，2,764,816 字节）—— **PASS** |

结果：PASS —— 冻结时刻两个后端生成逐字节一致的帧（0 个不同像素）；两个后端 `--frames 120` 均为 exit 0 / 0 `[ERROR]`，D3D12 无警告，Vulkan 仅 1 条白名单内的已知误报。

历史快照（截至 master@9d23930，2026-12-29 实测，位于 `shadow_map` 与 `gpu_timing` 落地之前）：20 个目标 / 9 个像素对 / 2 个功能检查。当前门禁基线见 [verification.md](verification.md)（由 `scripts/ci-check.ps1` 与 README.md、docs/learning-path.md 保持同步）。
工具：`scripts/verify.ps1` 负责构建与全部 demo 的 `--frames` 门禁；上面的截图比较用两条 `--frames 30 --freeze-time 0.723 --screenshot …` 命令加 PPM 比较即可复现。

---

### 提交本页前的自查清单

- [x] 七个章节保持不变：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / D3D12 ↔ Vulkan 对照表 / 踩坑 / 验证。
- [x] demo 名与目录 `source/depth_test/`、着色器 `shaders/depth_test.hlsl`、目标 `d3d12_depth_test` / `vulkan_depth_test` 一致。
- [x] 页面中的 API 名都在源码中原样出现。
- [x] 验证数字来自 zh 分支实测，不是估算。
- [x] `docs/learning-path.md` 链接到本页，状态板不再把该 demo 标为 pending。