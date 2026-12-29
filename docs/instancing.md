# `instancing` — 用一次索引实例化绘制画出 125 个立方体

你会看到：一个 5x5x5 网格共 125 个小立方体（随机大小、随机 Y 轴朝向、随机颜色并带逐面位置明暗）保持固定网格布局，作为一个整体绕世界 Y 轴缓慢旋转——只调用一次 `DrawIndexedInstanced`/`vkCmdDrawIndexed` 就画出所有立方体，近处与远处行之间有深度遮挡。
目标：`d3d12_instancing`、`vulkan_instancing` —— HLSL：`shaders/instancing.hlsl` —— 源码：`source/instancing/d3d12/`、`source/instancing/vulkan/`。

## 展示什么

- **实例化绘制** —— `depth_test` 和 `texture_sampling` 用一个 8 顶点 + 36 索引的立方体画一次。这里同样的 8 顶点 / 36 索引立方体只通过一次绘制调用（`DrawIndexedInstanced(36, 125, 0, 0, 0)` / `vkCmdDrawIndexed(36, 125, 0, 0, 0)`）画出 125 份，而不是 125 次绘制调用。顶点着色器执行 36 × 125 = 4500 次，但真正上传的只有 8 个顶点和 125 × 80 字节的实例数据。
- **两个不同 step rate 的顶点流** —— 立方体几何与逐立方体数据放在两个同时绑定的缓冲里：逐顶点流（`common::VertexP`，12 字节：`float3 position`）在每个实例中重复读取；逐实例流（`common::InstanceData`，80 字节：转置后的 4x4 模型矩阵拆成四个 `float4` 行 + `float4 color`）每处理一个实例前进一次。D3D12 在 `common::VertexPInstancingInputLayout()` 中用两个输入槽表达（`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA`，step rate 1）；Vulkan 用 `common::InstancingBindingDescriptions()` / `common::InstancingAttributes()` 的两个 vertex binding 表达同一件事（binding 0 为 `VK_VERTEX_INPUT_RATE_VERTEX`，binding 1 为 `VK_VERTEX_INPUT_RATE_INSTANCE`）。
- **逐实例数据只生成一次** —— 125 个矩阵与颜色在 `Init` 中由确定性 xorshift32（`GenerateInstancingData`）生成，上传一次后不再触碰。每帧 CPU 工作恰好是 ONE 个矩阵：128 字节 `Scene { viewProj, fieldRotation }` 常量块中的 `fieldRotation = RotateY(time * 0.25)`（D3D12 为 `SetGraphicsRoot32BitConstants(0, 32, &scene, 0)`，Vulkan 为 `vkCmdPushConstants`）。
- **整个立方体场的常量来自一个共享矩阵** —— VS 先把每个立方体的局部位置乘以其实例模型矩阵，再乘共享的 `fieldRotation`，最后乘固定的 `viewProj`（`P * V`）：`world = fieldRotation * (model * position)`，`clip = viewProj * world`。

本 demo 的重点是**作为第二顶点流的实例数据**：一个网格缓冲 + 一个逐实例缓冲 + 一次绘制调用。深度测试、背面剔除和 8 角点立方体索引都与 `depth_test` 保持一致。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_instancing.exe --frames 120
.\out\debug\bin\vulkan_instancing.exe --frames 120
```

- 屏幕预期：125 个立方体以原点为中心、网格间距 2.0（每轴坐标 `-4, -2, 0, 2, 4`），从 `(9.0, 7.2, 11.5)` 观察，垂直 FOV 0.9 rad。每个立方体各轴缩放 0.36–0.52，并绕 Y 轴随机旋转；整个场（来自 `info.time`）以 0.25 rad/s 绕世界 Y 轴旋转，因此立方体始终留在相同的网格单元中，只是整体转动。
- 操作：`ESC` 或关闭窗口退出；`--frames N` 在 N 帧后自动退出（`0` = 一直运行到关闭）。`--screenshot <out.ppm>` 保存最后一帧（1280x720 PPM P6），`--self-test` 检查画面不只是清屏色。`--freeze-time <seconds>` 在每一帧固定 `info.time`，便于逐像素比较两个后端：
  ```powershell
  .\out\debug\bin\d3d12_instancing.exe --frames 30 --freeze-time 0.723 --screenshot d3d.ppm --self-test
  .\out\debug\bin\vulkan_instancing.exe --frames 30 --freeze-time 0.723 --screenshot vk.ppm --self-test
  ```
- 成功时退出码为 `0`；失败会向 stdout 打印 `[ERROR] ...` 并返回 `1`。
- 要求：除仓库 README 外没有额外要求。D3D12 与 Vulkan 必须生成相同的 125 个实例（相同种子、相同循环顺序、相同七浮点公式、相同列布局），冻结截图才能匹配。

## D3D12 关键步骤

1. `CreateRootSignature` —— 一个 `D3D12_ROOT_PARAMETER`，类型为 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`：`ShaderRegister = 0`（`b0`）、`Num32BitValues = 32`（= 128 字节 = `sizeof(SceneConstants)`）、`ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX`；完全没有 SRV/UAV/sampler。用 `D3D12SerializeRootSignature` 序列化，并指定 `D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`。
2. `CreateDepthBuffer` —— 同 `depth_test`：在 `D3D12_HEAP_TYPE_DEFAULT` 上 `CreateCommittedResource`，`DXGI_FORMAT_D32_FLOAT`，`D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`，初始状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE`，`D3D12_CLEAR_VALUE{ .Format = DXGI_FORMAT_D32_FLOAT, .DepthStencil = {1.0f, 0} }`；`D3D12_DESCRIPTOR_HEAP_TYPE_DSV` 堆 + `CreateDepthStencilView`。
3. `CreateGeometry` —— 共享立方体网格：8 个 `common::VertexP`（96 字节）和 36 个 `uint16` 索引（72 字节）放在 `D3D12_HEAP_TYPE_UPLOAD` 缓冲（`CreateUploadBuffer`，初始状态 `D3D12_RESOURCE_STATE_GENERIC_READ`，`Map` → `memcpy` → `Unmap`）。`D3D12_VERTEX_BUFFER_VIEW.StrideInBytes = sizeof(common::VertexP)`（12），`D3D12_INDEX_BUFFER_VIEW.Format = DXGI_FORMAT_R16_UINT`。
4. `CreateInstances` —— `common::GenerateInstancingData` 返回 125 条的 `std::vector<common::InstanceData>`（5x5x5 网格，xorshift32 种子 `0x12345678`，每条由 `common::MakeInstanceData` 构建），并把 10,000 字节拷贝进另一个 upload 缓冲，绑定为 `m_instanceBufferView`，`StrideInBytes = sizeof(common::InstanceData)`（80）。`LOG_INFO` 报告 `125 instances uploaded (10000 bytes, stride 80, InstanceDataStepRate 1)`。
5. `CreatePipelineState` —— `D3D12_GRAPHICS_PIPELINE_STATE_DESC`：`VS`/`PS` 来自 `instancing.vs.cso` / `instancing.ps.cso`，`InputLayout = common::VertexPInstancingInputLayout()`（槽 0：`POSITION` R32G32B32_FLOAT 逐顶点；槽 1：`INSTANCE0..3` + `COLOR`，R32G32B32A32_FLOAT，偏移 0/16/32/48/64，`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA`，step rate 1），`CullMode = D3D12_CULL_MODE_BACK`，`FrontCounterClockwise = TRUE`，开启深度 / `D3D12_DEPTH_WRITE_MASK_ALL` / `D3D12_COMPARISON_FUNC_LESS`，`DSVFormat = DXGI_FORMAT_D32_FLOAT`，关闭混合。
6. `RenderFrame` 每帧 —— `ResourceBarrier` 把后台缓冲从 `PRESENT → RENDER_TARGET`；`OMSetRenderTargets(1, &rtv, FALSE, &dsv)`；`ClearRenderTargetView` / `ClearDepthStencilView(..., D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ...)`；`RSSetViewports` / `RSSetScissorRects`；`SetGraphicsRootSignature`；`SetPipelineState`；`scene = m_scene; scene.fieldRotation = common::RotateY(time * kFieldSpinSpeed);` 然后 `SetGraphicsRoot32BitConstants(0, 32, &scene, 0)`（32 个 DWORD = 128 字节；`viewProj` 始终不变）；`IASetVertexBuffers(0, 2, vertexBuffers)`，`{VertexBufferView(), InstanceBufferView()}`；`IASetIndexBuffer(&m_resources.IndexBufferView())`；`IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST)`；`DrawIndexedInstanced(36, 125, 0, 0, 0)` —— 本帧唯一的绘制调用；`ResourceBarrier` 把后台缓冲从 `RENDER_TARGET → PRESENT`；`EndFrame`。
7. 清理 —— `Shutdown` 在 runner 的 `WaitForGpu()` 之后、`Context::Shutdown` 之前依次重置 `m_cmdList`、`m_pipelineState`、`m_rootSignature`、`m_instanceBuffer`、`m_vertexBuffer`、`m_indexBuffer`、`m_depthBuffer`、`m_dsvHeap`。

## Vulkan 关键步骤

1. `vkCreateRenderPass`（`CreateRenderPass`）—— 与 `depth_test` / `texture_sampling` 相同的双附件 pass：两个 `VkAttachmentDescription` —— 附件 0 颜色（swap chain 格式，`VK_ATTACHMENT_LOAD_OP_CLEAR` / `VK_ATTACHMENT_STORE_OP_STORE`，`VK_IMAGE_LAYOUT_UNDEFINED` → `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`），附件 1 深度（`VK_FORMAT_D32_SFLOAT`，`VK_ATTACHMENT_LOAD_OP_CLEAR` / `VK_ATTACHMENT_STORE_OP_DONT_CARE`，`VK_IMAGE_LAYOUT_UNDEFINED` → `VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`）。`VkAttachmentReference colorRef` / `depthRef` 填入 `VkSubpassDescription.pColorAttachments` 和 `.pDepthStencilAttachment`；从 `VK_SUBPASS_EXTERNAL` 出发的 `VkSubpassDependency` 覆盖 `COLOR_ATTACHMENT_OUTPUT` 与 `EARLY/LATE_FRAGMENT_TESTS`。
2. `vkGetSwapchainImagesKHR` + `vkCreateImageView`（`CreateColorImageViews`）—— 每张 swap chain 图像创建一个 `VK_IMAGE_ASPECT_COLOR_BIT` 视图，由 demo 自行创建，因为 `vk::Context` 的 render pass 只有颜色附件。
3. `vkCreateImage`（`CreateDepthResources`，`VkImageCreateInfo`）—— `VK_IMAGE_TYPE_2D`、`VK_FORMAT_D32_SFLOAT`、extent = `context->Extent()`、`mipLevels = 1`、`arrayLayers = 1`、`VK_SAMPLE_COUNT_1_BIT`、`VK_IMAGE_TILING_OPTIMAL`、`usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`；`vkGetImageMemoryRequirements` → `vkAllocateMemory`（`VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`）→ `vkBindImageMemory`；`vkCreateImageView` 使用 `VK_IMAGE_ASPECT_DEPTH_BIT`。（Vulkan 写作 `VK_FORMAT_D32_SFLOAT`，而不是 D3D 写法 `D32_FLOAT`。）
4. `vkCreateFramebuffer`（`CreateFramebuffers`，`VkFramebufferCreateInfo`）—— `attachmentCount = 2`，`pAttachments = {color view, depth view}`（顺序必须与 render pass 索引 0/1 一致），每张 swap chain 图像一个。
5. `vkCreateBuffer`（`CreateGeometryBuffers`、`CreateInstanceBuffer` → `CreateHostBuffer`）—— 三个 host-visible + coherent 缓冲（`VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`，`vkMapMemory` → `memcpy` → `vkUnmapMemory`）：立方体顶点缓冲（`VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`，96 字节）、索引缓冲（`VK_BUFFER_USAGE_INDEX_BUFFER_BIT`，72 字节）、实例缓冲（`VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`，125 × 80 = 10,000 字节）。`GenerateInstancingData` 产生与 D3D12 孪生实现相同的数组；`LOG_INFO` 报告 `125 instances uploaded (10000 bytes, stride 80, VK_VERTEX_INPUT_RATE_INSTANCE)`。
6. `vkCreateShaderModule` + `vkCreatePipelineLayout` + `vkCreateGraphicsPipelines`（`CreatePipeline`）—— 阶段读取 `instancing.vs.spv` / `instancing.ps.spv`（入口 `"main"`）。新增部分是 `VkPipelineVertexInputStateCreateInfo`：`common::InstancingBindingDescriptions()` 返回两个 `VkVertexInputBindingDescription` —— binding 0（`stride = sizeof(common::VertexP)` = 12，`VK_VERTEX_INPUT_RATE_VERTEX`）与 binding 1（`stride = sizeof(common::InstanceData)` = 80，`VK_VERTEX_INPUT_RATE_INSTANCE`）；`common::InstancingAttributes()` 返回六个 `VkVertexInputAttributeDescription`：location 0 为 `VK_FORMAT_R32G32B32_SFLOAT`（binding 0，偏移 0），location 1–4 为 `VK_FORMAT_R32G32B32A32_SFLOAT`（binding 1，偏移 0/16/32/48），location 5 为 `VK_FORMAT_R32G32B32A32_SFLOAT`（binding 1，偏移 64）。与 `depth_test` 相同：负高度 `VkViewport`、`VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE`、`depthTestEnable = VK_TRUE` / `depthWriteEnable = VK_TRUE` / `depthCompareOp = VK_COMPARE_OP_LESS`、`VkPipelineColorBlendAttachmentState.blendEnable = VK_FALSE`。管线布局：`setLayoutCount = 0`（完全没有描述符）和一个 `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(SceneConstants) = 128 }`；`VkGraphicsPipelineCreateInfo.renderPass = m_renderPass`。
7. `RenderFrame` 每帧（`vkBeginCommandBuffer` … `vkEndCommandBuffer`）—— `VkClearValue clears[2]` = {`common::kClearColor`, `{depth = 1.0f, stencil = 0}}`；`VkRenderPassBeginInfo`（`renderPass = m_resources.RenderPass()`、`framebuffer = m_resources.Framebuffer(frame.imageIndex)`、`clearValueCount = 2`）；`vkCmdBeginRenderPass`；`vkCmdBindPipeline`；`scene = m_scene; scene.fieldRotation = common::RotateY(time * kFieldSpinSpeed);` 然后 `vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(scene), &scene)`；`vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, vertexOffsets)`，`vertexBuffers = {m_resources.VertexBuffer(), m_resources.InstanceBuffer()}`，偏移 `{0, 0}`；`vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16)`；`vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0)`；`vkCmdEndRenderPass`。
8. 清理（`Shutdown`）—— 与创建相反：`vkDestroyPipeline`、`vkDestroyPipelineLayout`，实例/顶点/索引缓冲的 `vkDestroyBuffer` + `vkFreeMemory`，`vkDestroyFramebuffer`（全部），`vkDestroyImageView` / `vkDestroyImage` / `vkFreeMemory`（深度），`vkDestroyImageView`（demo 的颜色视图），`vkDestroyRenderPass` —— 全部在 `Context::Shutdown` 销毁 swap chain 之前完成。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 每帧常量 | 根签名 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`（b0，32 个 DWORD = 128 字节）+ `SetGraphicsRoot32BitConstants(0, 32, &scene, 0)`，`SceneConstants { viewProj, fieldRotation }` | `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 128 }` + `vkCmdPushConstants(cmd, m_resources.PipelineLayout(), VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(scene), &scene)`，`SceneConstants` |
| 着色器常量绑定 | `ConstantBuffer<SceneData> Scene : register(b0)`；D3D12 根常量 | `[[vk::push_constant]] ConstantBuffer<SceneData> Scene : register(b0)`（dxc `-DSPIRV_PUSH_CONSTANTS=1`）；push constant range VERTEX 偏移 0 |
| 立方体顶点格式 | `common::VertexP`（12 字节）+ `common::VertexPInstancingInputLayout()` 槽 0（`POSITION`，`D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA`） | `common::InstancingBindingDescriptions()` binding 0（步长 `sizeof(common::VertexP)`，`VK_VERTEX_INPUT_RATE_VERTEX`）+ `common::InstancingAttributes()` location 0（`VK_FORMAT_R32G32B32_SFLOAT`） |
| 逐实例格式 | `common::InstanceData`（80 字节），槽 1 `INSTANCE0..3` + `COLOR`（`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA`，step rate 1） | `common::InstancingBindingDescriptions()` binding 1（步长 `sizeof(common::InstanceData)`，`VK_VERTEX_INPUT_RATE_INSTANCE`）+ location 1–4 `INSTANCE0..3`（`VK_FORMAT_R32G32B32A32_SFLOAT` @ 0/16/32/48）和 location 5 `COLOR`（@ 64） |
| Step rate 控制 | `common::VertexPInstancingInputLayout()` 中的槽 1（`D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA`，step rate 1） | binding 1 的 `VkVertexInputBindingDescription.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE` |
| 实例缓冲 | `CreateUploadBuffer` + `CreateCommittedResource`（`D3D12_HEAP_TYPE_UPLOAD`，状态 `D3D12_RESOURCE_STATE_GENERIC_READ`）+ `Map` / `memcpy` / `Unmap`，125 × 80 = 10,000 字节 | `CreateHostBuffer`（`vkCreateBuffer` `VK_BUFFER_USAGE_VERTEX_BUFFER_BIT`，`VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT \| VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`）+ `vkMapMemory` / `memcpy` / `vkUnmapMemory`，10,000 字节 |
| 实例缓冲视图 | `D3D12_VERTEX_BUFFER_VIEW`（`StrideInBytes = sizeof(common::InstanceData)`）`m_instanceBufferView` | binding 1 的步长来自 `common::InstancingBindingDescriptions()`；没有视图对象 |
| 同时绑定两个流 | `IASetVertexBuffers(0, 2, vertexBuffers)`，`{VertexBufferView(), InstanceBufferView()}` | `vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, vertexOffsets)`，`{VertexBuffer(), InstanceBuffer()}`，偏移 `{0, 0}` |
| 索引缓冲 | `D3D12_INDEX_BUFFER_VIEW`（`DXGI_FORMAT_R16_UINT`）+ `IASetIndexBuffer` | `vkCmdBindIndexBuffer(cmd, m_resources.IndexBuffer(), 0, VK_INDEX_TYPE_UINT16)` |
| 核心：一次绘制调用 | `DrawIndexedInstanced(36, 125, 0, 0, 0)` | `vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0)` |
| 实例生成 | `GenerateInstancingData`（xorshift32 种子 `0x12345678`，5x5x5，每实例七个浮点）→ `MakeInstanceData` 把转置后的模型矩阵存入 `transform[16]` | 相同的 `GenerateInstancingData` / `MakeInstanceData`（逐字复制），相同种子与顺序，在 `CreateInstanceBuffer` 中一次写入 host-visible 缓冲 |
| 每帧旋转 | `scene.fieldRotation = common::RotateY(time * kFieldSpinSpeed)`（0.25 rad/s），每帧一个矩阵 | `RenderFrame` 中相同表达式；125 个实例矩阵从不重算 |
| 相机 / 固定矩阵 | `MakeBaseSceneConstants`：`LookAt({9.0, 7.2, 11.5}, {0, 0, 0}, {0, 1, 0})`、`Perspective(0.9f, aspect, 0.1f, 100.0f)`、`viewProj = Multiply(projection, view)` | 相同的 `MakeBaseSceneConstants` |
| 剔除与深度 | `D3D12_CULL_MODE_BACK` + `FrontCounterClockwise = TRUE`，`DXGI_FORMAT_D32_FLOAT`，`D3D12_COMPARISON_FUNC_LESS`，`D3D12_DEPTH_WRITE_MASK_ALL` | `VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE`，`VK_FORMAT_D32_SFLOAT`，`VK_COMPARE_OP_LESS`，`depthWriteEnable = VK_TRUE` |
| 根签名 vs 管线布局 | `CreateRootSignature`：1 个根参数（b0，32 个 DWORD），0 个静态采样器，无描述符表 | `vkCreatePipelineLayout`：只有 `VkPushConstantRange`，`setLayoutCount = 0` |
| 着色器字节码 | `LoadBinaryFile(SHADER_DIR "/instancing.vs.cso")` / `.ps.cso` | `LoadBinaryFile(SHADER_DIR "/instancing.vs.spv")` / `.ps.spv` |

## 踩坑

- **立方体不见了、颜色错乱，或 validation 报某个属性偏移超出绑定的步长** —— 两个流必须位于两个 binding：binding 0 是 `VK_VERTEX_INPUT_RATE_VERTEX`、步长 12，binding 1 是 `VK_VERTEX_INPUT_RATE_INSTANCE`、步长 80。如果把 `INSTANCE0..3` / `COLOR` 放在 binding 0（步长 12），输入装配器会从 96 字节的立方体缓冲里按 80 字节记录读取——得到无意义的位置或直接被剔除的三角形。D3D12 从另一侧强制同样的拆分：一个输入槽只有一种分类，因此顶点放槽 0、实例放槽 1（`common::VertexPInstancingInputLayout()`）；Vulkan 的对应物就是 binding 的 `inputRate`。
- **location 编号并不跟随 D3D 语义** —— dxc 完全按 `VSInput` 的声明顺序分配 SPIR-V location（`instancing.hlsl`）：`position` → location 0，`instance0..instance3` → location 1..4，`color` → location 5（`INSTANCE0` 不是 location 0）。管线的 `VkVertexInputAttributeDescription` 必须匹配这个编号（`common::InstancingAttributes()` 已经匹配）；如果按 D3D12 语义名猜 location，就会把位置和实例数据对调，画不出正常画面。可用 `spirv-dis out/debug/shaders/instancing.vs.spv` 验证。
- **模型矩阵要按转置存储（列存为行），否则立方体场散掉** —— HLSL 把 `float4x4(input.instance0, ...)` 当作四个 ROW 构造，并左乘行向量：`mul(float4(pos, 1), model)`。由于行向量 × 行主序 = `pos * M^T`，CPU 必须把 `M = T * RotateY * S` 的四列存成四个 float4（`transform[0..3]` = col0，`transform[4..7]` = col1，……）。如果存成行，平移会落到错误位置：旋转/剪切/平移全部出错（冻结截图会完全不一致）。cbuffer 矩阵靠 HLSL 默认列主序免费获得同样的转置约定；顶点属性没有 cbuffer 布局这一步，因此转置必须显式完成。
- **push constants 正好卡在 128 字节可移植上限** —— `SceneConstants` 是 `viewProj`（64 B）+ `fieldRotation`（64 B）= 128 B，这是 Vulkan 设备必须暴露的最小 `maxPushConstantsSize`（D3D12 更宽松：一个 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS` 参数最多 64 个 DWORD = 256 字节，所以同样 128 字节在 D3D12 上很宽裕）。再传更多逐帧数据（例如第三个矩阵）就不再可移植；设计上把 125 个实例矩阵留在实例缓冲里正是因为这个原因。字节内容是原始 `CommonMath` 行主序浮点，与 `depth_test` / `texture_sampling` 约定相同。
- **两个后端必须生成完全相同的 125 个实例** —— 不同的 PRNG（`std::rand()`）、不同种子、不同循环嵌套（例如 `ix` 在外而不是 `iz` 在外）或七个随机数的不同取用顺序，都会让立方体的摆放/颜色不同；单独看每个后端画面都合理，但冻结时间截图不再匹配（像素门禁失败）。`GenerateInstancingData` / `MakeInstanceData` 从 D3D12 孪生实现逐字复制：种子 `0x12345678u`，`index = (iz * 5 + iy) * 5 + ix`，七个随机数按 scaleX、scaleY、scaleZ、angleY、colorR、colorG、colorB 顺序取。
- **实例化是绘制调用方式的改变，不是逐立方体循环** —— 每帧必须只有 ONE 次 `vkCmdBindVertexBuffers(..., 0, 2, ...)` + ONE 次 `vkCmdDrawIndexed(cmd, 36, 125, 0, 0, 0)`（D3D12：一次 `DrawIndexedInstanced(36, 125, 0, 0, 0)`）。用 `FirstInstance` 循环 125 次绘制（或逐立方体重新上传矩阵）也能得到同样的画面，但违背了 demo 的意义：一次 CPU 调用、一对顶点缓冲、零逐实例状态切换。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 只在 Vulkan 出现的 validation layer 警告，来自 `vk::Context` 零初始化的 flags。共享白名单中的已知误报（`scripts/known-warnings.txt`、`docs/verification.md`），不是本 demo 的缺陷（同 `depth_test` / `texture_sampling`）。
- **instancing demo 自行构建 render pass、framebuffer 和 swap chain 视图** —— 原因与 `depth_test` 相同：`vk::Context::RenderPass()` 只有颜色附件，而 125 个重叠立方体需要深度附件。

## 验证

以下为 zh 分支（tag `zhmgr`）实测结果：

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（注释中文化后 `build.bat debug zhmgr`） | PASS —— exit 0，无 `[ERROR]`/`[WARN]` | PASS —— 同一构建产出 `vulkan_instancing.exe` |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| 最后日志行 | `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--screenshot` 输出 | 1280x720 PPM P6，2,764,816 字节 | 1280x720 PPM P6，2,764,816 字节 |
| `--self-test`（`--frames 30 --freeze-time 0.723 --screenshot … --self-test`） | PASS —— 233363 个像素与清屏色不同 | PASS —— 233363 个像素与清屏色不同 |
| 截图比较（99.5% 像素 `ΔRGB ≤ 8`） | `d3d.ppm`：SHA-256 `4B9CCA51BBAE10F0EB2F355498CA37AE69BFCE4B26E79D5EAB4A3F58186AEE8F` | **0 个不同像素（0.000%）**，与 D3D12 的 PPM 逐字节一致（`vk.ppm`，SHA-256 同为 `4B9CCA51BBAE10F0EB2F355498CA37AE69BFCE4B26E79D5EAB4A3F58186AEE8F`，2,764,816 字节）—— **PASS** |
| 回归门禁（`pwsh scripts/verify.ps1 -BuildTag snap -SkipBuild`） | **20 target(s): 20 PASS, 0 FAIL**；跨后端像素表 **9 pair(s): 9 PASS, 0 FAIL**；**2 functional check(s): 2 PASS, 0 FAIL** —— `VERIFY OK, 20 target(s) 20 PASS, 9 pair(s) 9 PASS, 2 functional check(s) 2 PASS`（截至 master@9d23930，2026-12-29 实测）；`instancing` 对 `0.000%` / `maxDelta 0` | 同一次门禁运行 |

结果：PASS —— 冻结时刻两个后端生成逐字节一致的帧（0 个不同像素，非清屏像素数同为 233363），验证了相同几何、相同实例数据生成、相同深度遮挡与一次索引实例化绘制。当前门禁（截至 master@9d23930，2026-12-29 实测）为 20/20 target、9/9 pair、2/2 functional 全 PASS。
工具：`scripts/verify.ps1` 负责全部 demo 的构建与 `--frames` 门禁（基线见 [verification.md](verification.md)）。截图比较用两条 `--frames 30 --freeze-time 0.723 --screenshot … --self-test` 命令加 PPM 比较（阈值 `ΔRGB > 8`）；没有 `--freeze-time` 时两个进程会落在不同旋转角度，只能作为烟雾信号。

---

### 提交本页前的自查清单

- [x] 七个章节保持不变：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / D3D12 ↔ Vulkan 对照表 / 踩坑 / 验证。
- [x] demo 名与目录 `source/instancing/`、着色器 `shaders/instancing.hlsl`、目标 `d3d12_instancing` / `vulkan_instancing` 一致。
- [x] 页面中的 API 名都在源码中原样出现。
- [x] 验证数字来自 zh 分支实测，不是估算。
- [x] `docs/learning-path.md` 链接到本页，状态板不再把该 demo 标为 pending。