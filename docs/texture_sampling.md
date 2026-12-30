# `texture_sampling` —— 带纹理的立方体：64x64 RGBA8 上传、SRV / sampled image 与 LINEAR+WRAP 采样器

你会看到：一个立方体绕 Y 轴缓慢自转、同时绕 X 轴倾斜，每个面都覆盖着一张 64x64 程序生成的棋盘格纹理，纹理随旋转滚动 —— 8x8 个单元格、每格 8x8 纹素，蓝/黄交替，左上角有白色标记、右上角红色、左下角绿色、右下角黑色，单元格边界使用平滑的 LINEAR 过滤。
目标：`d3d12_texture_sampling`、`vulkan_texture_sampling` —— HLSL：`shaders/texture_sampling.hlsl` —— 源码：`source/texture_sampling/d3d12/`、`source/texture_sampling/vulkan/`。

## 展示什么

- **通过 staging 拷贝上传纹理** —— 64x64 RGBA8 像素由 CPU 通过 `GenerateCheckerTexture` 生成，先拷入临时 host-visible staging 缓冲，再由传输命令（D3D12 上 `CopyTextureRegion`，Vulkan 上 `vkCmdCopyBufferToImage`）搬进 GPU 本地纹理图像。前面 demo 的颜色缓冲和深度缓冲都是没有任何内容的普通目标；这是第一种始于 CPU 字节、最终必须变成着色器可采样对象的资源。
- **纹理视图 + 采样器** —— pixel shader 调用 `gTexture.Sample(gSampler, uv)`，因此 API 需要两个对象：描述如何读取纹理的视图（`CreateShaderResourceView` / `VkImageView`），以及描述当 UV 离开纹素中心时如何过滤与寻址的采样器（LINEAR min/mag，U/V/W 为 REPEAT 寻址，无各向异性、不比较）。D3D12 中采样器是烘焙进根签名的 `D3D12_STATIC_SAMPLER_DESC`（`s0`）；Vulkan 中则是写入描述符的 `VkSampler` 对象。
- **着色器可见绑定中的纹理描述符** —— D3D12 把 SRV 放进 `D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV` 堆，并通过描述符表绑定（`SetDescriptorHeaps` + `SetGraphicsRootDescriptorTable`）。Vulkan 使用含两个绑定的描述符集：`VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`（binding 0）和 `VK_DESCRIPTOR_TYPE_SAMPLER`（binding 1）。两者都只填充一次，每帧绑定。
- **逐顶点 UV（24 个顶点而不是 8 个）** —— 每个面都需要自己完整的 0..1 UV 方块，因此立方体每个面存 4 个顶点（`common::VertexPT`，20 字节：`float3 position` + `float2 uv`），采用左上角原点、v 向下约定。这是第一个使用 `common::VertexPT` / `common::VertexPTInputLayout()` / `common::VertexPTAttributes()` 的 demo。

本示例的重点是**采样图像路径**：纹理字节 → 传输拷贝 → 着色器可读图像 → 描述符 → 用已知采样器执行 `Texture2D` 采样。深度缓冲、MVP、剔除和索引立方体都原样沿用自 `depth_test`，只是表面颜色现在来自纹理查询而不是顶点属性。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_texture_sampling.exe --frames 120
.\out\debug\bin\vulkan_texture_sampling.exe --frames 120
```

- 屏幕上预期：一个带纹理的立方体，姿态和速度与 `depth_test` 相同（半边长 1 单位、相机位于 `(2.6, 2.0, 3.4)`、0.9 rad 垂直 FOV、Y 轴 0.8 rad/s、X 轴倾斜 0.8 × 0.6 rad/s）。每个可见面显示完整的棋盘格：亮蓝与暗蓝单元格交替，R 从左到右递增，G 从上到下递增，四角标记分别为白（左上）、红（右上）、绿（左下）、黑（右下）。
- 操作：`ESC` 或关闭窗口退出；`--frames N` 渲染 N 帧后自动退出（`0` = 一直运行到关闭）。`--screenshot <out.ppm>` 保存最后一帧（1280x720 PPM P6），`--self-test` 检查画面不只是清屏色。`--freeze-time <seconds>` 每帧固定 `info.time`，使两个后端可以逐像素比较：
  ```powershell
  .\out\debug\bin\d3d12_texture_sampling.exe --frames 30 --freeze-time 0.723 --screenshot d3d.ppm --self-test
  .\out\debug\bin\vulkan_texture_sampling.exe --frames 30 --freeze-time 0.723 --screenshot vk.ppm --self-test
  ```
- 成功时退出码为 `0`；失败向 stdout 打印 `[ERROR] ...` 并返回 `1`。
- 依赖：除仓库 README 外没有其他依赖。

## D3D12 关键步骤

1. `CreateRootSignature` —— 两个根参数加一个静态采样器，由 `D3D12SerializeRootSignature` 序列化，带 `D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`：
   - 参数 0：`D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`（`b0`，16 个 DWORD，`D3D12_SHADER_VISIBILITY_VERTEX`）—— `mvp` 矩阵，与 `depth_test` 相同；
   - 参数 1：`D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE`，含一个 `D3D12_DESCRIPTOR_RANGE`，类型 `D3D12_DESCRIPTOR_RANGE_TYPE_SRV`（`t0`，1 个描述符，`D3D12_SHADER_VISIBILITY_PIXEL`）—— 纹理；
   - 静态采样器（`s0`，`D3D12_SHADER_VISIBILITY_PIXEL`）：`Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR`、`AddressU/V/W = D3D12_TEXTURE_ADDRESS_MODE_WRAP`、`MipLODBias = 0`、`MaxAnisotropy = 1`、`ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER`、`BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK`、`MinLOD = 0`、`MaxLOD = D3D12_FLOAT32_MAX`。
2. `CreateCommittedResource`（深度）—— 与 `depth_test` 相同：`D3D12_HEAP_TYPE_DEFAULT`、格式 `DXGI_FORMAT_D32_FLOAT`、`D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`、状态 `D3D12_RESOURCE_STATE_DEPTH_WRITE`，清为 `1.0`；另加 `D3D12_DESCRIPTOR_HEAP_TYPE_DSV` 堆与 `CreateDepthStencilView`。
3. `CreateGeometry` —— 24 个 `common::VertexPT` 顶点（`sizeof = 20`）和 36 个 `uint16` 索引放在 `D3D12_HEAP_TYPE_UPLOAD` 缓冲中（`CreateUploadBuffer`，状态 `D3D12_RESOURCE_STATE_GENERIC_READ`，`Map` → `memcpy` → `Unmap`）。`D3D12_VERTEX_BUFFER_VIEW.StrideInBytes = sizeof(common::VertexPT)`，`D3D12_INDEX_BUFFER_VIEW.Format = DXGI_FORMAT_R16_UINT`。
4. `CreateTextureAndSrv` —— 用 `CreateCommittedResource` 创建纹理：`D3D12_HEAP_TYPE_DEFAULT`、`D3D12_RESOURCE_DIMENSION_TEXTURE2D`、64x64、1 mip、格式 `DXGI_FORMAT_R8G8B8A8_UNORM`、初始状态 `D3D12_RESOURCE_STATE_COPY_DEST`。`GetCopyableFootprints` 给出 staging 布局（`RowPitch`），UPLOAD 堆的 `stagingBuffer` 通过 `Map` 接收每一行；临时 `CreateCommandList` 从 placed footprint 向子资源 0 录制 `CopyTextureRegion`，然后用 `D3D12_RESOURCE_BARRIER_TYPE_TRANSITION` 把纹理从 `D3D12_RESOURCE_STATE_COPY_DEST` 转到 `D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE`；关闭并 `ExecuteCommandLists` 提交命令列表，`WaitForGpu` 后即可安全释放 staging 缓冲。随后创建 1 个描述符、带 `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE` 的 `D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV` 堆，并以 `D3D12_SHADER_RESOURCE_VIEW_DESC`（`Format = DXGI_FORMAT_R8G8B8A8_UNORM`、`ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D`、`Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING`、`MostDetailedMip = 0`、`MipLevels = 1`）调用 `CreateShaderResourceView`。
5. `CreatePipelineState` —— `D3D12_GRAPHICS_PIPELINE_STATE_DESC`：`VS`/`PS` 来自 `texture_sampling.vs.cso` / `texture_sampling.ps.cso`；`InputLayout = common::VertexPTInputLayout()`（`POSITION` `R32G32B32_FLOAT` @ 0，`TEXCOORD` `R32G32_FLOAT` @ 12）；`CullMode = D3D12_CULL_MODE_BACK`、`FrontCounterClockwise = TRUE`；深度开 / `D3D12_DEPTH_WRITE_MASK_ALL` / `D3D12_COMPARISON_FUNC_LESS`；`DSVFormat = DXGI_FORMAT_D32_FLOAT`、`NumRenderTargets = 1`、关闭混合。
6. 每帧 `RenderFrame` —— `ResourceBarrier` 后备缓冲 `PRESENT → RENDER_TARGET`；`OMSetRenderTargets(1, &rtv, FALSE, &dsv)`；`ClearRenderTargetView` / `ClearDepthStencilView(..., D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ...)`；`SetGraphicsRootSignature`；`SetPipelineState`；用 `mvp = Multiply(projection, Multiply(view, world))` 调用 `SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)`；在 `SetGraphicsRootDescriptorTable(1, m_resources.SrvTableHandle())` **之前**调用 `SetDescriptorHeaps(1, heaps)`；`IASetVertexBuffers`；`IASetIndexBuffer`；`IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST)`；`DrawIndexedInstanced(36, 1, 0, 0, 0)`；barrier 后备缓冲 `RENDER_TARGET → PRESENT`；`EndFrame`。
7. 清理 —— `Shutdown` 在 `Context::Shutdown` 之前、runner 的 `WaitForGpu()` 之后重置 `m_cmdList`、`m_pipelineState`、`m_rootSignature`、`m_srvHeap`、`m_texture`、`m_vertexBuffer`、`m_indexBuffer`、`m_depthBuffer`、`m_dsvHeap`。

## Vulkan 关键步骤

1. `vkCreateImage` + `vkAllocateMemory`（`CreateTextureResources`）—— 纹理：`VkImageCreateInfo` 使用 `VK_IMAGE_TYPE_2D`、`VK_FORMAT_R8G8B8A8_UNORM`、extent `64x64x1`、`mipLevels = 1`、`arrayLayers = 1`、`samples = VK_SAMPLE_COUNT_1_BIT`、`tiling = VK_IMAGE_TILING_OPTIMAL`、`usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED`；`vkGetImageMemoryRequirements` → 用第一个 `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` 类型调用 `vkAllocateMemory` → `vkBindImageMemory`。`GenerateCheckerTexture` 填充 16384 字节 CPU 数组，拷入临时 `CreateHostBuffer` staging 缓冲（`VK_BUFFER_USAGE_TRANSFER_SRC_BIT`，host-visible + coherent，`vkMapMemory` → `memcpy` → `vkUnmapMemory`）。
2. 上传（`CreateTextureResources`）—— 从私有 transient `vkCreateCommandPool`（`VK_COMMAND_POOL_CREATE_TRANSIENT_BIT`，图形队列族）分配一次性命令缓冲，录制拷贝后用 `vkQueueSubmit` 提交到 `vkGetDeviceQueue(..., 0)`；`vkQueueWaitIdle` 等待完成后销毁命令池和 staging 缓冲。录制内容（`RecordImageBarrier` → `VkImageMemoryBarrier` + `vkCmdPipelineBarrier`）：
   - barrier 1 `UNDEFINED → VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL`：`VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT` / `0` → `VK_PIPELINE_STAGE_TRANSFER_BIT` / `VK_ACCESS_TRANSFER_WRITE_BIT`；
   - `vkCmdCopyBufferToImage`，一个 `VkBufferImageCopy`：`bufferOffset = 0`、`bufferRowLength = 0`、`bufferImageHeight = 0`（行紧密排列、无补齐）、`imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}`、`imageExtent = {64, 64, 1}`；
   - barrier 2 `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL → VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`：`VK_PIPELINE_STAGE_TRANSFER_BIT` / `VK_ACCESS_TRANSFER_WRITE_BIT` → `VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT` / `VK_ACCESS_SHADER_READ_BIT`（采样图像不是 render-pass 附件，pass 无法替我们完成该转换）。
   然后用 `vkCreateImageView`（`VkImageViewCreateInfo`：`VK_IMAGE_VIEW_TYPE_2D`、`VK_FORMAT_R8G8B8A8_UNORM`、`VK_IMAGE_ASPECT_COLOR_BIT`，仅 level 0）包装上传目标。
3. `vkCreateSampler`（`CreateSampler`、`VkSamplerCreateInfo`）—— `magFilter = VK_FILTER_LINEAR`、`minFilter = VK_FILTER_LINEAR`、`mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR`、`addressModeU/V/W = VK_SAMPLER_ADDRESS_MODE_REPEAT`、`mipLodBias = 0`、`anisotropyEnable = VK_FALSE`、`maxAnisotropy = 1.0f`、`compareEnable = VK_FALSE`、`compareOp = VK_COMPARE_OP_NEVER`、`minLod = 0`、`maxLod = VK_LOD_CLAMP_NONE`、`borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK`、`unnormalizedCoordinates = VK_FALSE`。
4. `vkCreateDescriptorSetLayout` + `vkCreateDescriptorPool` + `vkAllocateDescriptorSets` + `vkUpdateDescriptorSets`（`CreateDescriptorResources`）—— set 0 有两个 `VkDescriptorSetLayoutBinding`，阶段均为 `VK_SHADER_STAGE_FRAGMENT_BIT`：binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`（匹配 `gTexture` 的 SPIR-V `OpTypeImage`，`t0`）和 binding 1 `VK_DESCRIPTOR_TYPE_SAMPLER`（匹配 `gSampler` 的 `OpTypeSampler`，`s0`）。`VkDescriptorPool` 用两个 `VkDescriptorPoolSize`（1 image + 1 sampler，`maxSets = 1`）。用两个 `VkWriteDescriptorSet` 写入一次：binding 0 为 `VkDescriptorImageInfo{ imageView = m_textureView, imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }`，binding 1 为 `VkDescriptorImageInfo{ sampler = m_sampler }`。
5. `vkCreatePipelineLayout` + `vkCreateGraphicsPipelines`（`CreatePipeline`）—— render pass、深度附件（`VK_FORMAT_D32_SFLOAT`）、负高度 `VkViewport`、`VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE`、`VK_COMPARE_OP_LESS` 深度状态以及 `VkPushConstantRange { VK_SHADER_STAGE_VERTEX_BIT, 0, 64 }` 都与 `depth_test` 相同。新增：顶点输入使用 `common::VertexBindingDescription(sizeof(common::VertexPT))`（步长 20）+ `common::VertexPTAttributes()`（location 0 `VK_FORMAT_R32G32B32_SFLOAT` @ 0，location 1 `VK_FORMAT_R32G32_SFLOAT` @ 12）；shader module 读取 `texture_sampling.vs.spv` / `texture_sampling.ps.spv`；`VkPipelineLayoutCreateInfo.setLayoutCount = 1`，`pSetLayouts = &m_descriptorSetLayout`，与 push constant 范围并列。
6. 每帧 `RenderFrame`（`vkBeginCommandBuffer` … `vkEndCommandBuffer`）—— `vkCmdBeginRenderPass`（2 个 `VkClearValue`）；`vkCmdBindPipeline`；`vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_descriptorSet, 0, nullptr)`；用同样的 64 字节 `mvp` 调用 `vkCmdPushConstants`；`vkCmdBindVertexBuffers`；`vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16)`；`vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)`；`vkCmdEndRenderPass`。
7. 清理（`Shutdown`）—— 创建的反序：`vkDestroyPipeline`、`vkDestroyPipelineLayout`、`vkDestroyDescriptorPool`（释放 set）、`vkDestroyDescriptorSetLayout`、`vkDestroySampler`、`vkDestroyImageView` / `vkDestroyImage` / `vkFreeMemory`（纹理），然后是顶点/索引缓冲、framebuffer、深度视图/图像/内存、demo 的颜色视图和 `vkDestroyRenderPass` —— 全部在 `Context::Shutdown` 之前完成。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 纹理资源 | `CreateCommittedResource`：`D3D12_HEAP_TYPE_DEFAULT`、`DXGI_FORMAT_R8G8B8A8_UNORM`、64x64、1 mip、初始状态 `D3D12_RESOURCE_STATE_COPY_DEST` | `vkCreateImage`：`VK_FORMAT_R8G8B8A8_UNORM`、`VK_IMAGE_TILING_OPTIMAL`、`VK_IMAGE_USAGE_TRANSFER_DST_BIT \| VK_IMAGE_USAGE_SAMPLED_BIT`、`initialLayout = VK_IMAGE_LAYOUT_UNDEFINED` + `vkBindImageMemory`（`VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT`） |
| Staging 缓冲 | `CreateUploadBuffer`（`D3D12_HEAP_TYPE_UPLOAD`），大小来自 `GetCopyableFootprints` 总字节数，`Map` → 按 `footprint.Footprint.RowPitch` 逐行拷贝 → `Unmap` | `CreateHostBuffer`（`VK_BUFFER_USAGE_TRANSFER_SRC_BIT`、`VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT \| VK_MEMORY_PROPERTY_HOST_COHERENT_BIT`），`vkMapMemory` → 一次 `memcpy` 16384 个紧凑字节 → `vkUnmapMemory` |
| 上传拷贝 | `D3D12_TEXTURE_COPY_LOCATION`（placed footprint → 子资源 0）+ 临时命令列表上的 `CopyTextureRegion` | `VkBufferImageCopy`（`bufferRowLength = 0`，紧密排列）+ 一次性 `vkCreateCommandPool` 命令缓冲上的 `vkCmdCopyBufferToImage` |
| 上传同步 | `ExecuteCommandLists` + `WaitForGpu`，然后释放 staging | `vkQueueSubmit` + `vkQueueWaitIdle`，然后销毁 staging 缓冲和命令池 |
| 上传后的布局/状态转换 | `D3D12_RESOURCE_BARRIER_TYPE_TRANSITION`：`D3D12_RESOURCE_STATE_COPY_DEST → D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE` | `VkImageMemoryBarrier`（`RecordImageBarrier`）：`VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL → VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`（`TRANSFER`/`TRANSFER_WRITE` → `FRAGMENT_SHADER`/`SHADER_READ`） |
| 上传前的布局 | 无（初始状态 `COPY_DEST` 在创建时声明） | `VkImageMemoryBarrier`：`VK_IMAGE_LAYOUT_UNDEFINED → VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL`（`TOP_OF_PIPE`/0 → `TRANSFER`/`TRANSFER_WRITE`） |
| 纹理视图 | `D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV` 堆（`D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE`）+ `CreateShaderResourceView`（`D3D12_SRV_DIMENSION_TEXTURE2D`、`D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING`） | `vkCreateImageView`（`VK_IMAGE_VIEW_TYPE_2D`、`VK_IMAGE_ASPECT_COLOR_BIT`、`VK_FORMAT_R8G8B8A8_UNORM`，level 0） |
| 采样器 | 根签名中的 `D3D12_STATIC_SAMPLER_DESC`（`D3D12_FILTER_MIN_MAG_MIP_LINEAR`、`D3D12_TEXTURE_ADDRESS_MODE_WRAP`、`s0`）—— 不占堆槽位、无绑定调用 | `vkCreateSampler`（`VkSamplerCreateInfo`：`VK_FILTER_LINEAR` min/mag、`VK_SAMPLER_ADDRESS_MODE_REPEAT`、`VK_COMPARE_OP_NEVER`、`VK_LOD_CLAMP_NONE`），写入描述符 |
| 绑定模型 | 根签名参数 1 `D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE`（SRV `t0`）+ 静态采样器 `s0` | `VkDescriptorSetLayout` set 0：binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`，binding 1 `VK_DESCRIPTOR_TYPE_SAMPLER` |
| 描述符存储 | `m_srvHeap`（`D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV`，1 个描述符） | `VkDescriptorPool`（两个 `VkDescriptorPoolSize`）+ `vkAllocateDescriptorSets` |
| 写描述符 | `CreateShaderResourceView(m_texture.Get(), &srvDesc, handle)` | `vkUpdateDescriptorSets`，两个 `VkWriteDescriptorSet`（分别带图像和采样器的 `VkDescriptorImageInfo`） |
| 每帧绑定 | `SetDescriptorHeaps(1, heaps)` + `SetGraphicsRootDescriptorTable(1, m_resources.SrvTableHandle())` | `vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_descriptorSet, 0, nullptr)` |
| 顶点格式 | `common::VertexPT`（`sizeof = 20`）+ `common::VertexPTInputLayout()`（`POSITION` / `TEXCOORD`），`D3D12_VERTEX_BUFFER_VIEW.StrideInBytes = sizeof(common::VertexPT)` | `common::VertexBindingDescription(sizeof(common::VertexPT))` + `common::VertexPTAttributes()`（location 0 `VK_FORMAT_R32G32B32_SFLOAT` @ 0，location 1 `VK_FORMAT_R32G32_SFLOAT` @ 12） |
| 索引缓冲 | `D3D12_INDEX_BUFFER_VIEW`（`DXGI_FORMAT_R16_UINT`）+ `IASetIndexBuffer` | `vkCmdBindIndexBuffer(cmd, m_indexBuffer, 0, VK_INDEX_TYPE_UINT16)` |
| 索引绘制 | `DrawIndexedInstanced(36, 1, 0, 0, 0)` | `vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0)` |
| 每帧矩阵 | `SetGraphicsRoot32BitConstants(0, 16, &mvp, 0)` | `vkCmdPushConstants(cmd, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(transform), &transform)` |
| 剔除与深度 | `D3D12_CULL_MODE_BACK` + `FrontCounterClockwise = TRUE`、`DXGI_FORMAT_D32_FLOAT`、`D3D12_COMPARISON_FUNC_LESS` | `VK_CULL_MODE_BACK_BIT` + `VK_FRONT_FACE_COUNTER_CLOCKWISE`、`VK_FORMAT_D32_SFLOAT`、`VK_COMPARE_OP_LESS` |
| 着色器字节码 | `LoadBinaryFile(SHADER_DIR "/texture_sampling.vs.cso")` / `.ps.cso` | `LoadBinaryFile(SHADER_DIR "/texture_sampling.vs.spv")` / `.ps.spv` |

## 踩坑

- **binding 0 使用 `COMBINED_IMAGE_SAMPLER` 会 validation 失败 / 采样到垃圾** —— 共享 HLSL 把 `Texture2D gTexture`（`t0`）和 `SamplerState gSampler`（`s0`）声明为两个独立对象；dxc 的 SPIR-V 编译（带 `-DSPIRV_PUSH_CONSTANTS=1`，绑定由 `shaders/texture_sampling.hlsl` 中的 `[[vk::binding(0, 0)]]` / `[[vk::binding(1, 0)]]` 固定）生成两个独立变量：`set = 0, binding = 0` 为 `OpTypeImage`（sampled = 1），`set = 0, binding = 1` 为 `OpTypeSampler`。因此描述符集布局必须包含 binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` + binding 1 `VK_DESCRIPTOR_TYPE_SAMPLER`（均为 `VK_SHADER_STAGE_FRAGMENT_BIT`），并且 `vkUpdateDescriptorSets` 必须把 `VkImageView` 写到前者、把 `VkSampler` 写到后者。不匹配时的症状：validation 报告描述符类型与着色器变量不一致，或关闭 validation 时采样结果全黑/未定义。（可用 `spirv-dis out/debug/shaders/texture_sampling.ps.spv` 确认类型。）
- **采样图像始终不可读：validation 抱怨图像布局，或立方体采样为黑色** —— 三种独立错误都会表现于此：
  1. 拷贝前缺少 barrier（`VK_IMAGE_LAYOUT_UNDEFINED → VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL`），驱动没有理由把图像当成拷贝目标；
  2. 拷贝后缺少 barrier（`VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL → VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`，`VK_PIPELINE_STAGE_TRANSFER_BIT` / `VK_ACCESS_TRANSFER_WRITE_BIT` → `VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT` / `VK_ACCESS_SHADER_READ_BIT`），纹素写入对采样器不可见（D3D12 的单次 `COPY_DEST → PIXEL_SHADER_RESOURCE` barrier 是同一思路，但 Vulkan 的显式 `VkImageMemoryBarrier` 必须同时包含布局和访问掩码）；
  3. `VkDescriptorImageInfo.imageLayout` 与图像最终布局不匹配 —— 必须是 `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`，与第二个 barrier 的 `newLayout` 一致。纹理不是 render pass 的附件，因此 pass 不会替我们完成此转换。
  另外 `usage` 必须同时包含 `VK_IMAGE_USAGE_TRANSFER_DST_BIT` 和 `VK_IMAGE_USAGE_SAMPLED_BIT`；缺任何一个标志都会导致 validation 错误或采样结果未定义。
- **「Vulkan 是 Y 翻转的，所以要翻转 UV 或图像」—— 不：原样复制 UV** —— 冻结的 UV 契约是左上角原点、v 向下。`GenerateCheckerTexture` 先写第 `y = 0` 行（顶部行，包含白色和红色标记）；`vkCmdCopyBufferToImage` 把缓冲第 0 行放入图像第 0 行 = 纹素 `y = 0`，Vulkan 在 `uv = (0, 0)` 处采样纹素 `(0, 0)` —— 与 D3D12 所称的左上角纹素相同。由于本示例也使用负高度视口，屏幕几何方向与 D3D12 相同，因此顶点 UV 无需修改、纹理行无需翻转。翻转任意一个都会把红/绿/白/黑标记上下颠倒，破坏跨后端截图的匹配（实测：UV 与行都不动时，冻结截图逐字节一致，见「验证」）。
- **只有在释放 staging 缓冲前等待上传完成，第 1 帧才可见** —— `vkQueueSubmit` 是异步的；提交后立刻销毁 staging 缓冲/内存或命令池属于 use-after-free，validation 会报销毁对象错误，画面表现为黑色或纹理只填了一部分。`CreateTextureResources` 在 `vkDestroyCommandPool` 以及 staging 的 `vkDestroyBuffer` / `vkFreeMemory` 之前调用 `vkQueueWaitIdle(queue)`，因此第一帧录制前上传已经完成（D3D12：`ExecuteCommandLists` 后 `WaitForGpu()`）。
- **每帧只绑定一次描述符集时，纹理在第一帧后消失** —— 描述符绑定（与顶点缓冲、管线一样）属于命令缓冲状态，而每帧 `BeginFrame()` 都会开启新的命令缓冲，因此 `vkCmdBindDescriptorSets` 必须在每个 `RenderFrame` 中录制（D3D12 规则相同：重置后的命令列表会忘记根签名、PSO 和描述符堆，因此每帧都要执行 `SetDescriptorHeaps` + `SetGraphicsRootDescriptorTable`）。描述符*内容*只在 `Init` 中写一次，因为图像视图和采样器从不改变。
- **D3D12 行步长 vs Vulkan 紧密排布** —— D3D12 `GetCopyableFootprints` 会把每行补齐到 256 字节，staging 拷贝必须按 `footprint.Footprint.RowPitch` 前进，除非二者恰好相等，否则不能按 `kTextureWidth * 4` 前进（这里 64 × 4 = 256，所以 D3D12 日志打印 `RowPitch 256`）。Vulkan 的 staging 缓冲没有这种补齐：`VkBufferImageCopy.bufferRowLength = 0` 表示「各行紧密排列」，因此 16384 字节的 staging 缓冲与图像一一对应。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 仅 Vulkan 出现的 validation layer 警告，来自 `vk::Context` 零初始化的 flags。共享白名单中的已知误报（`docs/verification.md`），不是本 demo 的缺陷（同 `depth_test`）。
- **texture_sampling demo 自行构建 render pass、framebuffer 和 swap chain 视图** —— 原因与 `depth_test` 相同：`vk::Context::RenderPass()` 只有颜色附件，而本 demo 需要深度。纹理本身不增加附件；它只通过描述符由 pixel shader 读取。

## 验证

以下为 zh 分支（tag `zhmgr`）实测结果：

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（`build.bat clean zhmgr`；注释中文化后 `build.bat debug zhmgr`） | PASS —— exit 0，无 `[ERROR]`/`[WARN]` | PASS —— 同一构建产出 `vulkan_texture_sampling.exe` |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| 最后日志行 | `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--screenshot` 输出 | 1280x720 PPM P6，2,764,816 字节 | 1280x720 PPM P6，2,764,816 字节 |
| `--self-test`（`--frames 30 --freeze-time 0.723 --screenshot … --self-test`） | PASS —— 167722 个像素与清屏色不同 | PASS —— 167722 个像素与清屏色不同 |
| 截图比较（99.5% 像素 `ΔRGB ≤ 8`） | `d3d.ppm`：SHA-256 `3106D391E9BC4B7A4A3AE1D1AC000DF64E7B601762ED7867B9A71F13F7EA4444` | **0 个不同像素（0.000%）**，与 D3D12 的 PPM 逐字节一致（`vk.ppm`，SHA-256 同为 `3106D391…F7EA4444`，2,764,816 字节）—— **PASS** |

结果：PASS —— 冻结时刻两个后端生成逐字节一致的帧（0 个不同像素，非清屏像素数同为 167722）：相同几何、相同剔除、相同纹理上传与采样，UV 和纹素行都原样复制（无翻转）。

历史快照（截至 master@9d23930，2026-12-29 实测，位于 `shadow_map` 与 `gpu_timing` 落地之前）：20 个目标 / 9 个像素对 / 2 个功能检查。当前门禁基线见 [verification.md](verification.md)（由 `scripts/ci-check.ps1` 与 README.md、docs/learning-path.md 保持同步）。
工具：`scripts/verify.ps1` 负责全部 demo 的构建与 `--frames` 门禁（基线见 [verification.md](verification.md)）。截图比较用两条 `--frames 30 --freeze-time 0.723 --screenshot … --self-test` 命令加 PPM 比较（阈值 `ΔRGB > 8`）；没有 `--freeze-time` 时两个进程会落在不同旋转角度，只能作为烟雾信号。

---

### 提交本页前的自查清单

- [x] 七个章节保持不变：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / D3D12 ↔ Vulkan 对照表 / 踩坑 / 验证。
- [x] demo 名与目录 `source/texture_sampling/`、着色器 `shaders/texture_sampling.hlsl`、目标 `d3d12_texture_sampling` / `vulkan_texture_sampling` 一致。
- [x] 页面中的 API 名都在源码中原样出现。
- [x] 验证数字来自 zh 分支实测，不是估算。
- [x] `docs/learning-path.md` 链接到本页，状态板不再把该 demo 标为 pending。