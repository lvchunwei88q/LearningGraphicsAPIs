# `depth_test` —— 带索引的 3D 立方体 + 真正的深度缓冲

屏幕上能看到：一个彩色立方体绕 Y 轴缓慢自转、同时绕 X 轴点头；开启背面剔除并用 D32 深度缓冲，所以只有朝向相机的面会显示出来。
target：`d3d12_depth_test`、`vulkan_depth_test` —— HLSL：`shaders/depth_test.hlsl` —— 源码：`source/depth_test/d3d12/`、`source/depth_test/vulkan/`。

## 展示什么

- **索引缓冲 + 带索引绘制** —— 8 个立方体角点只在顶点缓冲里存一份，12 个三角形通过 36 个 `uint16` 索引复用它们。之前那几个平面示例每个三角形都单独写顶点（或用 `SV_VertexID` 现算）；如果立方体用 36 个独立顶点，顶点数据会多出两倍，而且共享角点处的颜色渐变也会断掉。
- **真正的深度缓冲** —— 只有颜色缓冲根本不知道哪个片元在前：后画的面会把先画的整个盖住。`D32` 深度附件（清为 `1.0`、`LESS` 比较、开启深度写入）让每个像素只保留最近的片元，被遮挡的面由硬件直接剔除，与三角形绘制顺序无关。
- **MVP 变换** —— 每个顶点在 GPU 上乘以 `projection * view * world`，把前三个 2D 示例带进 3D。矩阵用 `common/CommonMath.h` 构建，两端上传的是同样的 64 字节。
- **背面剔除** —— 6 个面从外侧看都是逆时针（CCW）绕序；光栅化器在片元着色器运行之前就把顺时针的背面剔掉（D3D12 侧 `CullMode = BACK` + `FrontCounterClockwise = TRUE`，Vulkan 侧 `VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE`）。

本示例的核心只在**深度附件**：其余部分（索引缓冲、MVP、剔除）都是为了造出一个 3D 物体，让它的正面和反面必须靠深度来区分。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_depth_test.exe --frames 120
.\out\debug\bin\vulkan_depth_test.exe --frames 120
```

- 预期画面：黑色窗口正中一个立方体，边长 2（半边长 1），相机在 `(2.6, 2.0, 3.4)` 看向原点，垂直视场角 0.9 弧度。立方体绕 Y 轴以 0.8 rad/s 自转，同时绕 X 轴以 0.8 × 0.6 rad/s 点头（都来自 `info.time`），可见的三个面持续变化。
- 操作：`ESC` 或关闭窗口退出；`--frames N` 渲染 N 帧后自动退出（`0` = 一直跑到关窗）。`--screenshot <out.ppm>` 保存最后一帧（1280x720 PPM P6），`--self-test` 检查画面不全是清屏色。`--freeze-time <秒>` 会把每一帧的 `info.time` 钉在固定值（delta time 为 0），立方体姿态不动，两端截图可以直接对比：
  ```powershell
  .\out\debug\bin\d3d12_depth_test.exe --frames 30 --freeze-time 0.723 --screenshot d3d.ppm
  .\out\debug\bin\vulkan_depth_test.exe --frames 30 --freeze-time 0.723 --screenshot vk.ppm
  ```
- 成功时退出码 `0`；失败会向 stdout 打印 `[ERROR] ...` 并返回 `1`。
- 除仓库 README 所述外无额外要求。

## D3D12 关键步骤

1. `CreateGraphicsPipelineState` → 根签名：`CreateRootSignature` 带一个 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS` 参数（`ShaderRegister = 0`、`Num32BitValues = 16` 即 64 字节、`D3D12_SHADER_VISIBILITY_VERTEX`），用 `D3D12SerializeRootSignature` 序列化，标志为 `D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`。不需要 CBV 描述符堆，也不需要 256 字节的上传缓冲：矩阵直接内联在命令流里。
2. `CreateCommittedResource`（深度）—— `D3D12_HEAP_TYPE_DEFAULT`、`D3D12_RESOURCE_DIMENSION_TEXTURE2D`、格式 `DXGI_FORMAT_D32_FLOAT`、`D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`、初始状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE`，并带 `D3D12_CLEAR_VALUE{ .Format = DXGI_FORMAT_D32_FLOAT, .DepthStencil = {1.0f, 0} }`。
3. `CreateDescriptorHeap` + `CreateDepthStencilView` —— 一个 `D3D12_DESCRIPTOR_HEAP_TYPE_DSV` 描述符堆（一个描述符，非着色器可见）和一个 `D3D12_DEPTH_STENCIL_VIEW_DESC`：`Format = DXGI_FORMAT_D32_FLOAT`、`ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D`、`Flags = D3D12_DSV_FLAG_NONE`。只在 `Init` 里创建一次；窗口固定大小，不需要每帧重建。
4. `CreateCommittedResource`（几何）—— 顶点缓冲（`sizeof(common::VertexPC) * 8 = 192` 字节）和索引缓冲（36 × `uint16` = 72 字节），放在 `D3D12_HEAP_TYPE_UPLOAD` 堆、初始状态 `D3D12_RESOURCE_STATE_GENERIC_READ`；`Map` → `memcpy` → `Unmap`。`D3D12_VERTEX_BUFFER_VIEW.StrideInBytes = 24`；`D3D12_INDEX_BUFFER_VIEW.Format = DXGI_FORMAT_R16_UINT`。
5. `CreateGraphicsPipelineState` —— 一个 `D3D12_GRAPHICS_PIPELINE_STATE_DESC`，其中 `InputLayout` 是 `common::VertexPCInputLayout()` 返回的 `D3D12_INPUT_LAYOUT_DESC`（`POSITION` R32G32B32_FLOAT @ 0、`COLOR` R32G32B32_FLOAT @ 12），`RasterizerState.CullMode = D3D12_CULL_MODE_BACK`、`RasterizerState.FrontCounterClockwise = TRUE`、`DepthStencilState.DepthEnable = TRUE`、`DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL`、`DepthFunc = D3D12_COMPARISON_FUNC_LESS`、`DSVFormat = DXGI_FORMAT_D32_FLOAT`、`RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM`。
6. 每帧的 `RenderFrame` —— 命令列表在 `Init` 里创建一次（`CreateCommandList`，直接类型，创建时已关闭），这里先复位；`ResourceBarrier` 把后备缓冲从 `PRESENT → RENDER_TARGET`；`OMSetRenderTargets(1, &rtv, FALSE, &dsv)`（第三个参数就是 DSV）；`ClearRenderTargetView(rtv, common::kClearColor, ...)`；`ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ...)`；`RSSetViewports` / `RSSetScissorRects`；`SetGraphicsRootSignature`；`SetPipelineState`；计算 `mvp = Multiply(projection, Multiply(view, world))`；`SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)`；`IASetVertexBuffers(0, 1, &m_vertexBufferView)`；`IASetIndexBuffer(&m_indexBufferView)`；`IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST)`；`DrawIndexedInstanced(36, 1, 0, 0, 0)`；再用 `ResourceBarrier` 把后备缓冲切回 `RENDER_TARGET → PRESENT`；帧最后由 `m_context->EndFrame(slot, m_cmdList.Get())` 执行命令列表并呈现。
7. 释放 —— `Shutdown` 在 `DemoRunner` 的 `WaitForGpu()` 之后、`Context::Shutdown` 之前，依次重置 `m_cmdList`、`m_pipelineState`、`m_rootSignature`、`m_vertexBuffer`、`m_indexBuffer`、`m_depthBuffer`、`m_dsvHeap`。

## Vulkan 关键步骤

1. `vkCreateRenderPass`（`CreateRenderPass`），`VkRenderPassCreateInfo` 里带两个 `VkAttachmentDescription`：
   - 附件 0，颜色：交换链格式，`loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR`、`storeOp = VK_ATTACHMENT_STORE_OP_STORE`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`、`finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`；
   - 附件 1，深度：`VK_FORMAT_D32_SFLOAT`，`loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR`、`storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`、`finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`。

   `VkAttachmentReference colorRef {attachment = 0, COLOR_ATTACHMENT_OPTIMAL}` 与 `depthRef {attachment = 1, DEPTH_STENCIL_ATTACHMENT_OPTIMAL}`；`VkSubpassDescription` 的 `pColorAttachments` 指向 `colorRef`、`pDepthStencilAttachment` 指向 `depthRef`；来自 `VK_SUBPASS_EXTERNAL` 的 `VkSubpassDependency` 覆盖 `COLOR_ATTACHMENT_OUTPUT` 和 `EARLY/LATE_FRAGMENT_TESTS`。
2. `vkGetSwapchainImagesKHR` + `vkCreateImageView`（`CreateColorImageViews`、`VkImageViewCreateInfo`）—— 每张交换链图像一个 `VK_IMAGE_ASPECT_COLOR_BIT` 视图；由示例自己建，因为 `vk::Context` 的渲染通道只有颜色附件（见「踩坑」）。
3. `vkCreateImage`（`CreateDepthResources`，`VkImageCreateInfo` + `VkMemoryAllocateInfo`）—— `VK_IMAGE_TYPE_2D`、`VK_FORMAT_D32_SFLOAT`、extent = `context->Extent()`、`mipLevels = 1`、`arrayLayers = 1`、`samples = VK_SAMPLE_COUNT_1_BIT`、`tiling = VK_IMAGE_TILING_OPTIMAL`、`usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`。内存：`vkGetImageMemoryRequirements` → 取第一个 `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` 的内存类型 `vkAllocateMemory` → `vkBindImageMemory`。视图：`vkCreateImageView`，`viewType = VK_IMAGE_VIEW_TYPE_2D`、`format = VK_FORMAT_D32_SFLOAT`、`subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT`。
4. `vkCreateFramebuffer`（`CreateFramebuffers`、`VkFramebufferCreateInfo`）—— `attachmentCount = 2`、`pAttachments = {color view, depth view}`（顺序必须与渲染通道下标 0/1 一致）、`width/height` = 交换链尺寸、`layers = 1`，每张交换链图像一个帧缓冲。
5. `vkCreateBuffer`（`CreateGeometryBuffers` → `CreateHostBuffer`，`VkBufferCreateInfo`）—— 顶点缓冲（`VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`，192 字节）和索引缓冲（`VK_BUFFER_USAGE_INDEX_BUFFER_BIT`，72 字节），都用 `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`；`vkMapMemory` → `memcpy` → `vkUnmapMemory`。管线顶点输入：`VkPipelineVertexInputStateCreateInfo`，绑定描述来自 `common::VertexBindingDescription(sizeof(common::VertexPC))`（步长 24），属性来自 `common::VertexPCAttributes()`（location 0 `VK_FORMAT_R32G32B32_SFLOAT` @ 0，location 1 `VK_FORMAT_R32G32B32_SFLOAT` @ 12）。
6. `vkCreateShaderModule` + `vkCreatePipelineLayout`（`VkPipelineLayoutCreateInfo`）+ `vkCreateGraphicsPipelines`（`CreatePipeline`、`VkGraphicsPipelineCreateInfo`）—— 阶段用 `VkPipelineShaderStageCreateInfo` 读取 `depth_test.vs.spv` / `depth_test.ps.spv`，入口点 `"main"`；`VkPipelineInputAssemblyStateCreateInfo.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST`；`VkPipelineViewportStateCreateInfo` 里是负高度的 `VkViewport`（`y = extent.height`、`height = -extent.height`）；`VkPipelineRasterizationStateCreateInfo.cullMode = VK_CULL_MODE_BACK_BIT`、`.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE`；`VkPipelineDepthStencilStateCreateInfo.depthTestEnable = VK_TRUE`、`.depthWriteEnable = VK_TRUE`、`.depthCompareOp = VK_COMPARE_OP_LESS`、`.stencilTestEnable = VK_FALSE`；`VkPipelineMultisampleStateCreateInfo`（1 个采样）；`VkPipelineColorBlendStateCreateInfo` 里带一个 `VkPipelineColorBlendAttachmentState`（`blendEnable = VK_FALSE`）；管线布局带一个 `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(TransformData) = 64 }`。管线是拿示例自己的 `m_renderPass` 创建的，所以深度附件的格式（`VK_FORMAT_D32_SFLOAT`）也在这里定死。
7. 每帧的 `RenderFrame`（`vkBeginCommandBuffer` 带 `VkCommandBufferBeginInfo` …… `vkEndCommandBuffer`）—— `VkClearValue clears[2]` = {`common::kClearColor`, `{depth = 1.0f, stencil = 0}}`；`VkRenderPassBeginInfo` 的 `renderPass = m_renderPass`、`framebuffer = m_framebuffers[frame.imageIndex]`、`clearValueCount = 2`；`vkCmdBeginRenderPass`；`vkCmdBindPipeline`；算出同一个 `mvp`；`vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform)`；`vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset)`；`vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16)`；`vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)`；`vkCmdEndRenderPass`。
8. 释放（`Shutdown`）—— 与创建顺序相反：`vkDestroyPipeline`、`vkDestroyPipelineLayout`、顶点/索引缓冲 `vkDestroyBuffer` + `vkFreeMemory`、所有 `vkDestroyFramebuffer`、深度 `vkDestroyImageView`、`vkDestroyImage`、`vkFreeMemory`、示例自己的颜色 `vkDestroyImageView`、`vkDestroyRenderPass` —— 全部在 `Context::Shutdown` 销毁交换链之前完成。

## 双端对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 每帧矩阵绑定 | 带 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`（b0，16 个 DWORD）的根签名 + `SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)` | `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 }` + `vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform)` |
| 深度资源 | `CreateCommittedResource`：`DXGI_FORMAT_D32_FLOAT`、`D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`、初始状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE` | `vkCreateImage`：`VK_FORMAT_D32_SFLOAT`、`VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、`VK_IMAGE_TILING_OPTIMAL` + `vkBindImageMemory`（`VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`） |
| 深度视图 | `D3D12_DESCRIPTOR_HEAP_TYPE_DSV` 堆 + `CreateDepthStencilView`（`D3D12_DSV_DIMENSION_TEXTURE2D`） | `vkCreateImageView`（`VK_IMAGE_VIEW_TYPE_2D`、`VK_IMAGE_ASPECT_DEPTH_BIT`） |
| 声明深度目标 | PSO `DSVFormat = DXGI_FORMAT_D32_FLOAT` + `OMSetRenderTargets(1, &rtv, FALSE, &dsv)` | 渲染通道附件 1 + `VkSubpassDescription::pDepthStencilAttachment` + `VkFramebuffer` 的 `pAttachments = {color, depth}` |
| 深度清为 1.0 | `ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ...)` | `VkClearValue.depthStencil.depth = 1.0f` + 附件 `loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR` |
| 深度测试状态 | `DepthStencilState.DepthEnable = TRUE`、`DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL`、`DepthFunc = D3D12_COMPARISON_FUNC_LESS` | `VkPipelineDepthStencilStateCreateInfo.depthTestEnable = VK_TRUE`、`depthWriteEnable = VK_TRUE`、`depthCompareOp = VK_COMPARE_OP_LESS` |
| 深度生命周期 | 资源一直停在 `D3D12_RESOURCE_STATE_DEPTH_WRITE`（无需转换） | `initialLayout = VK_IMAGE_LAYOUT_UNDEFINED` → `finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`，`storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE` |
| 顶点缓冲 | `D3D12_VERTEX_BUFFER_VIEW`（`StrideInBytes = sizeof(common::VertexPC)` = 24）+ `IASetVertexBuffers(0, 1, &m_vertexBufferView)` | `VkVertexInputBindingDescription` + `VkVertexInputAttributeDescription`（`common::VertexPCAttributes()`）+ `vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertexBuffer, &vertexOffset)` |
| 索引缓冲 | `D3D12_INDEX_BUFFER_VIEW`（`Format = DXGI_FORMAT_R16_UINT`）+ `IASetIndexBuffer(&m_indexBufferView)` | `vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16)` |
| 带索引绘制 | `DrawIndexedInstanced(36, 1, 0, 0, 0)` | `vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)` |
| 剔除与正面 | `RasterizerState.CullMode = D3D12_CULL_MODE_BACK`、`FrontCounterClockwise = TRUE` | `cullMode = VK_CULL_MODE_BACK_BIT`、`frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE` |
| 上传路径 | `D3D12_HEAP_TYPE_UPLOAD` + `Map` / `memcpy` / `Unmap`（`D3D12_RESOURCE_STATE_GENERIC_READ`） | `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT \| VK_MEMORY_PROPERTY_HOST_COHERENT_BIT` + `vkMapMemory` / `memcpy` / `vkUnmapMemory` |
| 渲染通道 / 附件 | `ResourceBarrier` `PRESENT → RENDER_TARGET`、`ClearRenderTargetView`、`ClearDepthStencilView`、`ResourceBarrier` `RENDER_TARGET → PRESENT` | `vkCmdBeginRenderPass`（2 个 `VkClearValue`，布局转换由渲染通道处理）、`vkCmdEndRenderPass` |
| 着色器字节码 | `LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso")` → `D3D12_GRAPHICS_PIPELINE_STATE_DESC.VS/PS` | `LoadBinaryFile(SHADER_DIR "/depth_test.vs.spv")` → `VkShaderModuleCreateInfo`，`pName = "main"` |

## 踩坑

- **立方体被画成里外翻（外轮廓还是同一个六边形，但里面不对：近处的面被剔除，看到的是远端面的内侧）** —— Vulkan 的 `frontFace` 一开始按「负高度视口会翻转绕序」的推测写成了 `VK_FRONT_FACE_CLOCKWISE`。这是错的。链条按顺序是：
  1. **投影矩阵：** `CommonMath.h` 的 `Perspective()` 保持裁剪空间 Y 朝上——它不为任何一端翻转 Y。两端用同一个矩阵、同一份顶点/索引数据（面从外侧看是 CCW 绕序）。
  2. **D3D12：** `FrontCounterClockwise = TRUE` 是在 D3D 的 y 向下屏幕空间绕序约定下判定的，这个约定自身已经包含了 Y 向下那一次镜像——所以从外侧看 CCW 的面就是正面；`D3D12_CULL_MODE_BACK` 剔除另外三个面。
  3. **Vulkan：** NDC 的 Y 朝下，所以本示例（和仓库里所有 Vulkan 示例一样）用负高度的 `VkViewport`（`y = extent.height`、`height = -extent.height`）把 Y 翻回去，得到与 D3D12 相同的画面。这个视口翻转把 Vulkan 的 Y 向下 NDC 约定抵消掉了，光栅化器判定的绕序因此回到与 D3D12 相同的「未镜像」状态：配套的取值是 `cullMode = VK_CULL_MODE_BACK_BIT` 配 `frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE`。
  4. **证据（实测，不是推测）：** 用 `frontFace = VK_FRONT_FACE_CLOCKWISE` 时，Vulkan 画面与 D3D12 画面有 17.5% 的像素不同，而与「剔除方向相反」的 CPU 参考光栅器只差 0.0001%（1 像素）——也就是它画出来的正好就是那个里外翻的立方体。改成 `COUNTER_CLOCKWISE` 后，同时间的 Vulkan 画面与 D3D12 只差 0.01–0.06% 的像素（只是轮廓边缘的舍入）。如果 `cullMode = VK_CULL_MODE_NONE`，这个问题完全看不出来——绕序只有开了剔除才会暴露。
  冻结契约原本写的是 `CLOCKWISE`，基于上述证据改成了 `COUNTER_CLOCKWISE`（D3D12 侧不动：`FrontCounterClockwise = TRUE` 本来就是对的）。
- **深度测试悄无声息地没起作用** —— 颜色缓冲看起来就像按绘制顺序涂上去的（最后画的面盖住一切）。Vulkan 上的原因是渲染通道的 `VkSubpassDescription` 没填 `pDepthStencilAttachment`（即使帧缓冲挂了深度视图，附件 1 也会被忽略）。D3D12 上的原因是 `OMSetRenderTargets` 没传 DSV，或 PSO 里 `DepthEnable`/`DepthWriteMask` 留了 0，或 `DSVFormat` 与资源格式不一致。两个校验层大多能报出这类错；先查附件接线。
- **校验层报附件格式不匹配 / 帧缓冲创建失败** —— `VkFramebuffer` 的附件列表写成了 `{depth view, color view}` 而不是 `{color view, depth view}`；顺序必须与 `VkAttachmentReference::attachment` 用的渲染通道附件下标一致（0 = 颜色，1 = 深度）。
- **`VK_FORMAT_D32_FLOAT` 编译不过** —— Vulkan 的格式名是 `VK_FORMAT_D32_SFLOAT`；`D32_FLOAT` 是 D3D 的拼法（`DXGI_FORMAT_D32_FLOAT`）。同一个格式，两个名字。
- **`depth_test` 画进自己建的渲染通道，而不是 `vk::Context` 的** —— `VkContext::RenderPass()` 只有一个附件（颜色）。用它又在帧缓冲里绑深度视图会校验失败，而且 `RenderPass()` 没有深度附件可清。示例自己用同一组交换链图像建了 `m_renderPass`、`m_colorViews` 和 `m_framebuffers`；`DepthTestDemo.h` 文件头有解释。
- **两端各跑一次 `--frames 30` 截出来的图姿态不一样** —— `info.time` 是墙钟（`glfwGetTime()`），不指定 `--freeze-time` 时两个进程到达第 30 帧的时刻不同，立方体转到的角度也不同：D3D12 到第 30 帧约 0.9 s，而 Vulkan 在曾每帧截图时约 15.9 s，把这两张图逐像素比对会看到约 19.9% 的像素差异，纯粹来自相位差——不是后端的缺陷。任何截图比对都要用 `--freeze-time <秒>`（两端取同一个值）；不用它，跨后端的差异最多只能当 smoke 信号。
- **Vulkan 截图模式曾经很慢（已在 37c6844 修复）** —— 在 `--freeze-time` / 末帧截图改动之前，带 `--screenshot` / `--self-test` 时 Vulkan 会每帧截图并等待：`--frames 120` 要 ~61.8 s（约 0.5 s 一帧），不带截图只要 ~3 s。改成只在最后一帧截图后，30 帧降到 ~1 s；如果你又看到截图耗时随 `--frames` 线性增长，那就是截图路径又在每帧执行了。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 只在 Vulkan 出现的校验层警告，来自 `vk::Context` 零初始化的 flags。属于共享白名单里的已知误报（`docs/verification.md`），不是本示例的缺陷。

## 验证

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（`build.bat clean`） | PASS —— T8（commit `4922cd7`）clean 构建通过 | PASS —— 加入 `source/depth_test/vulkan/*` 后 `build.bat`（MSVC 14.52 / Ninja）输出 `Build OK`；整体 clean 重建由门禁 `scripts/verify.ps1` 负责 |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / 校验层输出 | 0 | 1 —— 白名单里的 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| 最后一行日志 | `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--screenshot` 输出 | 1280x720 PPM P6，2764816 字节 | 1280x720 PPM P6，2764816 字节 |
| `--self-test` | PASS —— 170120 个像素与清屏色不同（`--frames 30 --freeze-time 0.723 --self-test`）；T8 墙钟运行那次为 169856 | PASS —— 170120 个像素与清屏色不同（`--frames 30 --freeze-time 0.723 --self-test`）；更早的墙钟 `--frames 120` 为 166176 |
| 截图比对（`99.5%` 像素 `ΔRGB ≤ 8`） | `d3d12_depth_test --frames 30 --freeze-time 0.723 --screenshot d3d.ppm` | `vulkan_depth_test --frames 30 --freeze-time 0.723 --screenshot vk.ppm` → **0 个不同像素（0.000%）**，PPM 文件逐字节相同（SHA-256 同为 `DE0748E7…0E9121`，2764816 字节），各约 1 s —— **PASS** |
| `--freeze-time` 落地前（T10，`37c6844`）的临时测量：外部工具钉住相位，`ΔRGB > 8` 的 PPM 差异 | 以 t ≈ 0.723 s 的 D3D12 画面为参照 | Vulkan 钉到同相位：t = 0.723 s 差 0.0105%（96 像素，maxΔRGB 255，meanAbs 0.0277）；0.724 s 0.0219%、0.725 s 0.0339%、0.726 s 0.0458%、0.727 s 0.0575%，全在轮廓边缘；旧的 `CLOCKWISE` 版本与 D3D12 差 17.5% |
| CPU 参考光栅器核对（同样的 8 顶点 / 36 索引 / `CommonMath.h` 矩阵；正面 = 外侧看 CCW；z 缓冲 `LESS`；透视校正颜色） | D3D12 画面 vs 其自身相位的 CPU 参考：**0.034%** 不同（313 像素，轮廓边缘） | 旧 `CLOCKWISE` 的 Vulkan 画面 vs「剔除反向」的 CPU 参考（里外翻版）：**0.0001%**（1 像素）→ 证明旧画面正是里外翻的立方体。新 `COUNTER_CLOCKWISE` 在 t = 0.723 s vs D3D12：**0.0105%**（CPU 参考自身相位下为 0.034%） |

结论：PASS —— 冻结时间下两端生成逐字节相同的帧（0 个不同像素）；`--freeze-time` 出现之前，同相位临时比对也在 0.06% 以内（仅轮廓边缘舍入），且 D3D12 画面与独立的 CPU 参考光栅器只差 0.034%。
工具：`scripts/verify.ps1` 可跑构建 + 全部示例的 `--frames` 表（基线见 [verification.md](verification.md)）。截图那几行就是两条普通命令（两端各跑 `--frames 30 --freeze-time 0.723 --screenshot …`）加一次 PPM 比对；临时测量那几行是在 `--freeze-time` 落地前用外部工具测的（阈值 `ΔRGB > 8` 的 PPM 比对、按轮廓包围盒推相位的脚本、JS 写的 CPU 参考光栅器）。**不带** `--freeze-time` 直接各跑 `--frames 30` 会落在旋转的不同位置（仅相位差就约 19.9% 像素不同）——那只能当 smoke 信号，不能当回归证据。

---

### 提交本页前的自查清单

- [x] 小节标题严格为：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / 双端对照表 / 踩坑 / 验证。
- [x] 示例名与目录 `source/depth_test/`、着色器 `shaders/depth_test.hlsl`、target `d3d12_depth_test` / `vulkan_depth_test` 一致。
- [x] 页面中出现的每个 API 名字都在源码里原样出现。
- [x] 验证数字来自真实运行，不是估算。
- [x] `docs/learning-path.md` 已链接到本页，且状态板已把 `depth_test` 标为已完成。