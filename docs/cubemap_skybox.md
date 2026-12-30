# `cubemap_skybox` —— 程序化立方体贴图：既作天空盒，也作旋转立方体上的环境反射

你会看到：6 个面的程序化立方体贴图铺满屏幕作为 cubemap 天空盒（左侧绿色、右侧青色、底部蓝色、顶部黄色），中间的旋转立方体通过 `reflect(-V, N)` 反射同一张立方体贴图——它的顶面映出黄色天空，朝向相机的面映出蓝色地面。两个后端画面完全一致。
目标：`d3d12_cubemap_skybox`、`vulkan_cubemap_skybox` —— HLSL：`shaders/cubemap_skybox.hlsl`（物体 pass）+ `shaders/cubemap_skybox_sky.hlsl`（天空 pass）—— 源码：`source/cubemap_skybox/d3d12/`、`source/cubemap_skybox/vulkan/`，共享场景数据 `source/cubemap_skybox/CubemapSkyboxData.h`。

## 展示什么

- **立方体贴图是一种纹理类型，不是六张 2D 纹理。** 单个资源容纳 6 个面（`+X, -X, +Y, -Y, +Z, -Z`），用 3D 方向向量而不是 UV 坐标采样。D3D12 用 `DepthOrArraySize = 6` 的 `Texture2D` 加 `D3D12_SRV_DIMENSION_TEXTURECUBE` SRV；Vulkan 用 `arrayLayers = 6`、`VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` 的 2D 图像和 `VK_IMAGE_VIEW_TYPE_CUBE` 视图。
- **同一帧里两个观察者。** Pass 1 是全屏 `SV_VertexID` 三角形（无顶点缓冲，深度测试/写入关闭），其像素 shader 用每个像素的相机视线方向采样立方体贴图。Pass 2 是 `depth_test` 的旋转立方体，顶点带 `POSITION + NORMAL`，深度 LESS + 写入并背面剔除；像素 shader 计算 `R = reflect(-V, N)` 并采样同一张立方体贴图。
- **两个 API 都用 CLAMP_TO_EDGE + LINEAR**：立方体贴图的面边界必须 clamp 而不是 wrap，线性过滤在每个面内部混合 texel。
- **一份共享的程序化立方体贴图。** `source/cubemap_skybox/CubemapSkyboxData.h` 在 CPU 上生成 6 x 64x64 RGBA8 面（逐面底色 + u/v 渐变 + 8 texel 棋盘格 + 16 texel 网格线），以及 24 个立方体顶点（位置 + 法线）、36 个索引和相机常量，因此两个后端上传逐位相同的 texel，并使用完全相同的变换。

本示例的重点是：立方体贴图是一个含六层的资源，按方向采样；只要层顺序、行顺序和采样器状态一致，D3D12 与 Vulkan 就会采出相同的像素。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_cubemap_skybox.exe --frames 120
.\out\debug\bin\vulkan_cubemap_skybox.exe --frames 120
.\out\debug\bin\d3d12_cubemap_skybox.exe --frames 30 --freeze-time 0.723 --screenshot d3d12.ppm --self-test
.\out\debug\bin\vulkan_cubemap_skybox.exe --frames 30 --freeze-time 0.723 --screenshot vulkan.ppm --self-test
```

- 屏幕上预期：程序化立方体贴图铺满整个背景（左侧绿色 `-X`，右侧青色 `-Z`，底部蓝色 `-Y`，顶部边缘黄色 `+Y`）；立方体以 `RotateY(t * 0.8) * RotateX(t * 0.48)` 绕原点旋转，相机位于 `(2.6, 2.0, 3.4)`，`Perspective(0.9 rad, aspect, 0.1, 100)`。立方体各面显示反射出的贴图颜色：在冻结时刻朝上的面是黄色，朝向相机的侧面是蓝色。
- 操作：`ESC` 或关闭窗口退出；`--frames N` 渲染 N 帧后自动退出（`0` 表示一直运行到关闭）。
- 成功退出码 `0`；失败会向 stdout 打印 `[ERROR] ...` 并返回 `1`。
- 依赖：除仓库 README 要求外无其他依赖。

## D3D12 关键步骤

源码：`source/cubemap_skybox/d3d12/CubemapSkyboxResources.h`、`CubemapSkyboxDemo.h`。

1. **根签名** —— 一个 `b0` 根参数，32 个 DWORD（128 字节，VERTEX）作根常量；一个根参数指向含 1 个 SRV（`t0`，PIXEL）的描述符表；一个静态采样器 `s0`（`D3D12_FILTER_MIN_MAG_MIP_LINEAR`，`AddressU/V/W = D3D12_TEXTURE_ADDRESS_MODE_CLAMP`，PIXEL）。
2. **立方体贴图资源** —— 在 `D3D12_HEAP_TYPE_DEFAULT` 上 `CreateCommittedResource`：`Dimension = TEXTURE2D`，`Width = Height = 64`，`DepthOrArraySize = 6`，`MipLevels = 1`，`Format = DXGI_FORMAT_R8G8B8A8_UNORM`，初始状态 `COPY_DEST`。`GetCopyableFootprints(desc, 0, 6, 0, footprints, numRows, rowSizeInBytes, &totalBytes)`——注意 `numRows` 和 `rowSizeInBytes` 是 6 个元素、对应 6 个子资源的数组。把每个面的 64 行拷进 UPLOAD staging 缓冲：目标位置 `footprints[face].Offset`，步长 `footprints[face].Footprint.RowPitch`；然后记录 6 次 `CopyTextureRegion`（源为 `D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT` staging，目标为 `D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX`、`SubresourceIndex = face`），用一次 `ResourceBarrier` 把 `COPY_DEST -> PIXEL_SHADER_RESOURCE`，再 `Close`、`ExecuteCommandLists`、`WaitForGpu`。
3. **立方体 SRV** —— `D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV`、`D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE`，1 个描述符；`D3D12_SHADER_RESOURCE_VIEW_DESC` 的 `ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE`、`Format = R8G8B8A8_UNORM`、`TextureCube.MostDetailedMip = 0`、`MipLevels = 1`、`ResourceMinLODClamp = 0`。
4. **共享根签名的两个 PSO** —— 天空 PSO：`InputLayout = {nullptr, 0}`，`CullMode = D3D12_CULL_MODE_NONE`，`DepthEnable = FALSE`，`DepthWriteMask = ZERO`；物体 PSO：`POSITION`（`R32G32B32_FLOAT`，offset 0）+ `NORMAL`（`R32G32B32_FLOAT`，offset 12），`CullMode = D3D12_CULL_MODE_BACK`，`FrontCounterClockwise = TRUE`，`DepthEnable = TRUE`，`DepthWriteMask = ALL`，`DepthFunc = D3D12_COMPARISON_FUNC_LESS`。两者都使用 `DSVFormat = D32_FLOAT`、`RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM`。
5. **逐帧录制** —— `BeginFrame` -> 后备缓冲屏障 `PRESENT -> RENDER_TARGET` -> `OMSetRenderTargets` + 清屏颜色和深度 1.0 -> `SetGraphicsRootSignature`、`SetDescriptorHeaps` + `SetGraphicsRootDescriptorTable(1, ...)` -> 绑定天空 PSO，`SetGraphicsRoot32BitConstants(0, 16, &skyData, 0)`（相机基向量 `right/up/forward/pad`，64 字节），`DrawInstanced(3, 1, 0, 0)` -> 绑定物体 PSO，`SetGraphicsRoot32BitConstants(0, 32, &transform, 0)`（`mvp` + `world`，128 字节），`IASetVertexBuffers` / `IASetIndexBuffer`，`DrawIndexedInstanced(36, 1, 0, 0, 0)` -> 屏障 `RENDER_TARGET -> PRESENT` -> `Close` -> `EndFrame`。
6. **清理** —— 命令列表、两个 PSO、根签名、SRV 堆与立方体贴图、UPLOAD 堆顶点/索引缓冲、深度缓冲 + DSV 堆、shader 字节数组。

## Vulkan 关键步骤

源码：`source/cubemap_skybox/vulkan/CubemapSkyboxDemo.h`。

1. **render pass 与目标** —— 与 `texture_sampling` 相同的双附件 pass（颜色为 swapchain 格式，`LOAD CLEAR` / `STORE` / `finalLayout = PRESENT_SRC_KHR`；深度 `VK_FORMAT_D32_SFLOAT` 清到 1.0），逐 swapchain 图像的颜色视图，D32 深度图像/视图以及 `{colorView, depthView}` framebuffer。
2. **立方体贴图图像 + 上传** —— `vkCreateImage`：`flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`，`imageType = VK_IMAGE_TYPE_2D`，`format = VK_FORMAT_R8G8B8A8_UNORM`，`extent = {64, 64, 1}`，`mipLevels = 1`，`arrayLayers = 6`，`usage = TRANSFER_DST | SAMPLED`，`tiling = OPTIMAL`；分配 `DEVICE_LOCAL` 内存。在一次性命令缓冲中：屏障 `UNDEFINED -> TRANSFER_DST_OPTIMAL` 覆盖全部 6 层，一次 `vkCmdCopyBufferToImage` 带 6 个 `VkBufferImageCopy` 区域（`bufferOffset = face * 64*64*4`，`baseArrayLayer = face`，`layerCount = 1`，`imageExtent = {64, 64, 1}`），屏障 `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL` 覆盖全部 6 层；提交，`vkQueueWaitIdle`，销毁 staging 缓冲和临时池。`vkCreateImageView`：`viewType = VK_IMAGE_VIEW_TYPE_CUBE`，`baseArrayLayer = 0`，`layerCount = 6`，`aspectMask = COLOR`。
3. **采样器** —— min/mag 都是 `VK_FILTER_LINEAR`，`VK_SAMPLER_MIPMAP_MODE_LINEAR`，`addressModeU/V/W = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE`，`anisotropyEnable = VK_FALSE`，`compareEnable = VK_FALSE`，`minLod = 0`，`maxLod = VK_LOD_CLAMP_NONE`。
4. **描述符集 0** —— binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`（立方体视图，`imageLayout = SHADER_READ_ONLY_OPTIMAL`），binding 1 `VK_DESCRIPTOR_TYPE_SAMPLER`，都是 `VK_SHADER_STAGE_FRAGMENT_BIT`，用 `vkUpdateDescriptorSets` 写一次。
5. **管线布局 + 两条图形管线** —— 一个布局：set 0 + 一个 `VkPushConstantRange`（`VK_SHADER_STAGE_VERTEX_BIT`，offset 0，大小 128 字节）。天空管线：无顶点输入，`cullMode = NONE`，`depthTestEnable = FALSE`，`depthWriteEnable = FALSE`，shader `cubemap_skybox_sky.vs/ps.spv`。物体管线：binding 0 步长 24，location 0（`POSITION`，`R32G32B32_SFLOAT` @ 0）和 1（`NORMAL`，`R32G32B32_SFLOAT` @ 12），`cullMode = BACK`，`frontFace = COUNTER_CLOCKWISE`，`depthTestEnable = TRUE`，`depthWriteEnable = TRUE`，`depthCompareOp = LESS`，shader `cubemap_skybox.vs/ps.spv`。两者都用负高度 viewport 和同一个 render pass。
6. **逐帧录制** —— `BeginFrame`，用颜色 + 深度清屏值开始命令缓冲/render pass，绑定一次描述符集 0，绑定天空管线，`vkCmdPushConstants(VERTEX, 0, 64, &sky)`，`vkCmdDraw(3, 1, 0, 0)`，绑定物体管线，`vkCmdPushConstants(VERTEX, 0, 128, &transform)`，绑定顶点/索引缓冲，`vkCmdDrawIndexed(36, 1, 0, 0, 0)`，结束 render pass/命令缓冲，`EndFrame`。
7. **清理顺序** —— 两条管线、管线布局、描述符池、描述符集布局、采样器、立方体视图/图像/内存、顶点/索引缓冲及其内存、framebuffer、深度视图/图像/内存、颜色视图、render pass。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 立方体贴图资源 | `D3D12_RESOURCE_DESC{Texture2D, DepthOrArraySize = 6, R8G8B8A8_UNORM, COPY_DEST}` | `VkImageCreateInfo{flags = CUBE_COMPATIBLE_BIT, arrayLayers = 6, R8G8B8A8_UNORM, TRANSFER_DST \| SAMPLED}` |
| 立方体贴图上传 | 从 UPLOAD staging 发 6 次 `CopyTextureRegion`（`SubresourceIndex = 0..5`）+ `GetCopyableFootprints` | 一次 `vkCmdCopyBufferToImage` 带 6 个 `VkBufferImageCopy` 区域（`baseArrayLayer = 0..5`） |
| 立方体贴图布局 | `ResourceBarrier COPY_DEST -> PIXEL_SHADER_RESOURCE` | `VkImageMemoryBarrier UNDEFINED -> TRANSFER_DST_OPTIMAL`，随后 `TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL`（6 层） |
| 立方体贴图视图 | SRV `D3D12_SRV_DIMENSION_TEXTURECUBE`（`TextureCube.MostDetailedMip/MipLevels`） | `VkImageView{viewType = VK_IMAGE_VIEW_TYPE_CUBE, layerCount = 6}` |
| 采样器 | 根签名里的静态采样器 `s0`：`MIN_MAG_MIP_LINEAR` + U/V/W 用 `CLAMP` | `VkSampler`：`VK_FILTER_LINEAR` + U/V/W 用 `VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE` |
| 纹理绑定 | shader-visible CBV_SRV_UAV 堆中的描述符表 `t0` | 描述符集 0 binding 0 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` |
| 帧常量 | 根常量 `b0`：16 个 DWORD（天空）/ 32 个 DWORD（物体） | push constants `VERTEX` offset 0：64 字节（天空）/ 128 字节（物体） |
| 天空管线 | `InputLayout = {nullptr, 0}`，`CullMode = NONE`，`DepthEnable = FALSE` | `vertexBindingDescriptionCount = 0`，`cullMode = VK_CULL_MODE_NONE`，`depthTestEnable = FALSE` |
| 物体管线 | `POSITION` + `NORMAL` 输入布局，`CullMode = BACK`，`FrontCounterClockwise = TRUE`，`DepthFunc = LESS` | binding 0 步长 24，location 0/1 `R32G32B32_SFLOAT`，`cullMode = BACK`，`frontFace = COUNTER_CLOCKWISE`，`depthCompareOp = LESS` |
| 天空绘制 | `SetPipelineState(skyPso)` + `DrawInstanced(3, 1, 0, 0)` | `vkCmdBindPipeline(skyPipeline)` + `vkCmdDraw(3, 1, 0, 0)` |
| 物体绘制 | `SetPipelineState(objectPso)` + `IASetVertexBuffers` / `IASetIndexBuffer` + `DrawIndexedInstanced(36, ...)` | `vkCmdBindPipeline(objectPipeline)` + `vkCmdBindVertexBuffers` / `vkCmdBindIndexBuffer` + `vkCmdDrawIndexed(36, ...)` |
| 共享场景数据 | `source/cubemap_skybox/CubemapSkyboxData.h`（`GenerateSkyboxFaces`、`kCubeVertices`、`kCubeIndices`、相机常量） | 同一头文件 |

面顺序约定（两个 API 完全相同）：层 0 = `+X`，1 = `-X`，2 = `+Y`，3 = `-Y`，4 = `+Z`，5 = `-Z`；每个面 64 行，按顶行优先上传。两个后端使用相同顺序和相同的相机/反射数学（`source/cubemap_skybox/CubemapSkyboxData.h`），下方跨后端截图比较也确认采样方向一致。

## 踩坑

- **`GetCopyableFootprints` 写的是逐子资源数组，不是标量。** 6 个子资源时，如果传 `&numRows` / `&rowSizeInBytes` 这种标量指针，而函数期望 6 个 `UINT` / `UINT64` 的数组，会栈溢出并破坏周围栈帧。本 demo 实测症状：`d3d12_cubemap_skybox.exe` 打印 `[Cubemap] ... upload ... SRV ready` 后静默挂起，再无日志（被破坏的栈帧在销毁局部变量 / 从 `Init` 返回时挂死，还没走到创建 PSO）。修复：`UINT numRows[kFaceCount]{}` 与 `UINT64 rowSizeInBytes[kFaceCount]{}`；`texture_sampling` 这类单子资源 demo 用标量指针永远碰不到这个问题。
- **Vulkan 立方体视图要求创建图像时带 `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`。** 在没有该标志的图像上创建 `VK_IMAGE_VIEW_TYPE_CUBE` 视图是非法的；validation layer 会报错且视图不可用。图像还要设 `arrayLayers = 6`，视图和布局转换屏障都要设 `layerCount = 6`。
- **别让天空 pass 写深度。** 天空全屏三角形输出 `z = 1.0`；如果开启深度测试/写入，它要么被拒绝，要么把深度缓冲填满 1.0。天空 PSO/管线关闭深度测试和写入；物体 pass 随后在已清为 `1.0` 的深度缓冲上用正常的 `LESS` 深度测试绘制立方体。
- **128 字节 push constant 预算。** 物体 pass 推 `mvp` + `world` = 128 字节，正好是 Vulkan 保证的最小范围，因此 shader 里的相机位置写成编译期常量（`float3(2.6, 2.0, 3.4)`，与 CPU 侧 `kCameraEye` 相同），不再占 push constant。天空 pass 只推 64 字节（`SkyData` 填充到 4 个 float4）到同一个 128 字节范围。D3D12 为 `b0` 预留 32 个 DWORD，天空传 16 个 DWORD，物体传 32 个。
- **面顺序与行方向是跨 API 契约。** 两个后端都上传层 0..5 = `+X, -X, +Y, -Y, +Z, -Z`，第 0 行是顶行，并保留 Vulkan 负高度 viewport；任何一侧都不做翻转或层重排。只在一端重排层或翻转行会立刻改变天空和反射。按上述契约，实测跨后端差异为 4 个像素、±1 LSB（`maxDelta 1`，超容差 8 的像素 0 个），因此本 demo 没有已知的跨 API 边界。
- **Vulkan swapchain validation 警告是白名单里的已知项。** 每次 Vulkan 运行出现一次 `vkCreateSwapchainKHR(): ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR ...`；这是 `scripts/known-warnings.txt` 中共享的白名单误报，不是本 demo 的 bug。

## 验证

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（rebase 到 master 后 `build.bat debug`） | PASS | PASS —— 真实源码（`source/cubemap_skybox/vulkan/main.cpp`），无占位实现 |
| `--frames 120` 退出码 | 0 | 0 |
| stdout 中 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单内 `vkCreateSwapchainKHR` 的 `VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR` 警告 |
| 启动日志 | `[Cubemap] 6 x 64x64 RGBA8 faces uploaded (98304-byte staging, 6 CopyTextureRegion, COPY_DEST -> PIXEL_SHADER_RESOURCE, TEXTURECUBE SRV ready)`；`PSO created (cubemap skybox: ...)` | `[Cubemap] 6 x 64x64 RGBA8 faces uploaded (98304-byte staging, 6 copy regions, TRANSFER_DST -> SHADER_READ_ONLY_OPTIMAL, CUBE view ready)`；`VkPipeline created x2 (cubemap skybox: ...)` |
| 最后日志行 | `Rendered 120 frames in total`、`D3D12 resources released` | `Rendered 120 frames in total`、`Vulkan resources released` |
| `--frames 30 --freeze-time 0.723 --screenshot ... --self-test` | exit 0；`[self-test] PASS: 829616 pixels differ from the clear color`；1280x720 PPM，2,764,816 字节，SHA-256 `E3A282718A9681DA1A4AD3657AAFF4ED78BD3A096283249CD40837C6A2B61CFD` | exit 0；`[self-test] PASS: 829616 pixels differ from the clear color`；1280x720 PPM，2,764,816 字节，SHA-256 `44F37AB9FB84B68C591BCD0213E87AAAF98F1DEAB410A8B4E84A54D29EBB4AB4` |
| 跨后端像素比较（`scripts/compare-ppm.ps1`） | 参考 | **PASS** —— 921,600 像素，差异像素（任意差值）= 4（0.00%），超容差 8 的像素 = 0（0.000%），最大通道差 = 1；4 个差异像素是 `(430,208)`、`(689,484)`、`(611,532)`、`(571,545)`，每个都是立方体轮廓内单通道 ±1 |
| 门禁子集（`pwsh scripts/verify.ps1 -SkipBuild -BuildTag debug -OnlyDemos cubemap_skybox`） | `d3d12_cubemap_skybox` PASS（exit 0，0 errors，0 bad warnings） | `vulkan_cubemap_skybox` PASS（exit 0，0 errors，0 bad warnings）；pair 表 `cubemap_skybox 0.000% maxDelta 1 PASS`；子集汇总：`2 target(s) 2 PASS, 1 pair(s) 1 PASS, 0 functional check(s) 0 PASS`（过滤运行，不是全仓基线） |

结果：PASS —— 两个后端在 `--freeze-time 0.723` 产生相同画面：各 829,616 个非清屏像素，超容差 8 的比例 0.000%，仅立方体轮廓内 4 个像素最大通道差 1 个 LSB（可接受；目标为 maxDelta ≤ 1）。全仓门禁基线见 [verification.md](verification.md)。
工具：`scripts/verify.ps1` 运行整张表；所有 demo 的基线位于 [verification.md](verification.md)。