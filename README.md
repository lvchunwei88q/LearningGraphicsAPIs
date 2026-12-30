# LearningGraphicsAPIs

> **zh 分支语言策略**
>
> - **代码**：注释用中文；标识符、API 名、宏、结构体名、日志文本与命令行参数一律保留英文，避免照抄 API 名出错。
> - **文档**：`docs/*.md` 正文用中文，但 API 名、宏、结构体名、函数名和文件名保留英文原样。
> - **命令与产物路径**：与 `master` 完全一致（例如 `build.bat clean`、`out/debug/bin/...`、`out/<tag>/debug/...`、`scripts/verify.ps1`），不设 zh 专属目录。
> - **基线同步**：本分支整体对齐 `master` 的公共骨架、CMake、`build.bat`、`scripts` 与 docs 基线；逐 demo 的中文注释与中文文档正文正在按批次补齐。除语言与本节说明外，代码行为、命令和路径均与 `master` 保持一致。

一套最小可运行、可对照阅读的 **Direct3D 12** 与 **Vulkan** 学习示例：同一种着色器，同一幅画面。
每个主题是一对 demo —— `d3d12_<demo>` 和 `vulkan_<demo>`——使用同一份 HLSL 和同一套命令行参数完成同样的事，因此可以逐行对照阅读两个 API。当前覆盖：最小三角形、资源绑定、深度测试、纹理采样、实例化、离屏渲染到纹理、计算着色器、混合与 MSAA、交换链缩放重建、计算缓冲回读数值校验、阴影贴图、基于时间戳查询的 GPU 帧计时、带多渲染目标的两趟延迟 G-buffer、带环境反射的程序化立方体贴图天空盒，以及在一张纹理上走完整资源状态循环（渲染目标 → 采样 → 拷贝源 → UAV → 采样 → 渲染目标）并包含就地计算调色的示例。

## 目录

下面每个 demo 都以**一对**可执行文件发布 —— `d3d12_<demo>.exe` 和 `vulkan_<demo>.exe`——由同一份 HLSL 构建，并接受同一套命令行参数。顺序与 [docs/learning-path.md](docs/learning-path.md) 的阅读顺序一致；该页还会标明哪些 demo 仍在推进中。

当前门禁（截至 master@a1a19e8，2026-12-30 实测）：`VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS` —— 30 个目标 = 15 对 demo × 2 后端；13 个像素对；3 个功能检查（`resize_swapchain_rebuild` 按 demo 计 1 个 + `compute_buffer_readback` 负向对照计 1 个 + `gpu_timing` 结构化计时检查计 1 个）；完整基线见 [docs/verification.md](docs/verification.md)。

| 目录 | 文档页 | 说明 |
| --- | --- | --- |
| `source/common/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | 平台无关的共享代码（GLFW 窗口、日志、HRESULT 断言、着色器加载、命令行解析、`DemoRunner.h` 主循环、`CommonMath.h`/`Vertex.h`、`--screenshot`/`--self-test`/`--freeze-time`）+ 共享常量 |
| `source/common/d3d12/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | D3D12 基础设施：debug layer、device、命令队列、swap chain、RTV、帧槽与同步 |
| `source/common/vulkan/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | Vulkan 基础设施：instance、validation layer、surface、device、swap chain、render pass、命令缓冲、同步 |
| `source/min_triangle/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | 最小三角形：`d3d12/` 和 `vulkan/` 下各有一个 `TriangleDemo.h` + 薄 `main.cpp`（根签名/管线布局 -> PSO -> 绘制；共享循环位于 `common/DemoRunner.h`）—— **D3D12 + Vulkan** |
| `source/resource_binding/` | [graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md) | 资源绑定：顶点缓冲 + 逐帧常量 + 描述符表/描述符集；`ResourceBindingDemo.h` 负责管线，`main.cpp` 是薄入口，`ShaderBinding.*` 负责资源 —— **D3D12 + Vulkan** |
| `source/depth_test/` | [depth_test.md](docs/depth_test.md) | 深度测试：带 `D32_FLOAT` 深度缓冲、背面剔除和 MVP 常量的旋转 3D 立方体 —— **D3D12 + Vulkan** |
| `source/texture_sampling/` | [texture_sampling.md](docs/texture_sampling.md) | 纹理采样：程序生成的 64x64 RGBA8 纹理 + staging 上传 + SRV/图像视图 + `LINEAR`+`WRAP` 采样器，贴图旋转立方体 —— **D3D12 + Vulkan** |
| `source/instancing/` | [instancing.md](docs/instancing.md) | 实例化：5x5x5 共 125 个立方体，通过一次 `DrawIndexedInstanced(36, 125)` / `vkCmdDrawIndexed(36, 125)` 调用绘制；逐实例 float4x4 模型矩阵 + 颜色放在 80 字节步长的 instance buffer（输入槽 1），每帧共享一个 RotateY 矩阵 —— **D3D12 + Vulkan** |
| `source/render_to_texture/` | [render_to_texture.md](docs/render_to_texture.md) | 渲染到纹理：pass 1 把立方体画进带独立 D32_FLOAT 深度的离屏 RGBA8_UNORM 纹理，pass 2 用 `SV_VertexID` 全屏三角形采样该离屏 SRV 呈现（render-target -> shader-resource -> render-target barrier / `initialLayout`-`finalLayout`）—— **D3D12 + Vulkan** |
| `source/compute_shader/` | [compute_shader.md](docs/compute_shader.md) | 计算着色器：`compute_plasma.hlsl`（`[numthreads(8,8,1)]`、`Dispatch` / `vkCmdDispatch` 160x90x1）把动态等离子 + 坐标刻度写入 RGBA8_UNORM UAV/storage image，再由未修改的 `render_to_texture_present.hlsl` 作为 SRV 采样呈现（UAV -> shader-resource -> UAV barrier）—— **D3D12 + Vulkan** |
| `source/blending_msaa/` | [blending_msaa.md](docs/blending_msaa.md) | 混合 + MSAA：不透明旋转立方体（关闭 blend，深度写入 ALL），再按由远到近绘制 5 个半透明朝向视口的四边形（`SRC_ALPHA`/`INV_SRC_ALPHA` + `ADD`，深度写入 ZERO，共用 `blending_msaa.hlsl`），全部渲染到 4x MSAA RGBA8_UNORM + D32_FLOAT 目标并解析到单采样后备缓冲（D3D12：`ResolveSubresource` 加显式 barrier；Vulkan：多采样 render pass 后 `vkCmdResolveImage`）—— **D3D12 + Vulkan** |
| `source/resize_swapchain_rebuild/` | [resize_swapchain_rebuild.md](docs/resize_swapchain_rebuild.md) | 交换链缩放重建：可缩放窗口（`WM_ENTERSIZEMOVE` 延迟、`WM_SIZE` 记录、`WM_EXITSIZEMOVE` 一次提交；最小化 0x0 跳过）；`Resize()` 等待 GPU、释放 RTV + 后备缓冲、调用 `ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)`、重建 RTV 与 D32_FLOAT 深度/DSV，并更新 viewport/scissor/投影；PSO、根签名和着色器复用未修改的 `depth_test.hlsl`。Vulkan 的 `Resize()`/`RebuildSwapChain` 等待 `vkDeviceWaitIdle`，以 `oldSwapchain` 交接重建 `VkSwapchainKHR`，重建图像视图、framebuffer、每图像信号量与 D32_SFLOAT 深度目标，使用动态 viewport/scissor 并复用 `VkRenderPass`、管线、管线布局和顶点/索引缓冲；OUT_OF_DATE/SUBOPTIMAL 走同一重建核心。`--resize-test` 脚本化执行 1280x720 -> 960x540 -> 1600x900 -> 1280x720（每个尺寸 10 帧），逐尺寸捕获后备缓冲/自检；`--resize-out-dir <dir>` 每个尺寸保存一张 PPM —— **D3D12 + Vulkan** |
| `source/compute_buffer_readback/` | [compute_buffer_readback.md](docs/compute_buffer_readback.md) | 计算缓冲回读：确定性的 1024 x float4 输入放在 UPLOAD StructuredBuffer -> 计算着色器（`compute_readback.hlsl`，`[numthreads(64,1,1)]`，每线程 8 个元素，`Dispatch(2,1,1)`，`out = in * 2 + float4(1,2,3,4)`）-> DEFAULT UAV StructuredBuffer -> UAV barrier + `CopyBufferRegion` 拷贝到 READBACK 堆 -> fence 等待 -> Map/Unmap -> CPU 以容差 0 逐元素比较 `common::ComputeReadbackExpected()`；`--expect-failure` 让最后一个元素的 X 少加 1，必须返回非零退出码（反向对照）；呈现 pass 把输出缓冲画成 32x32 色块；Vulkan 用 host-visible coherent 输入存储缓冲、device-local 输出存储缓冲、16 字节计算 push constants、`vkCmdDispatch(2,1,1)`、`VkBufferMemoryBarrier` `SHADER_WRITE` -> `TRANSFER_READ`、`vkCmdCopyBuffer` 拷到 host-visible coherent staging、`vkWaitForFences` -> `vkMapMemory` -> 比较，完成同一验证 —— **D3D12 + Vulkan** |
| `source/shadow_map/` | [shadow_map.md](docs/shadow_map.md) | 阴影贴图：pass 1 从固定方向光（正交 `LookAt` × `Orthographic`，`lightViewProj * world`）把深度渲染进 1024x1024 `D32_FLOAT` 阴影贴图，清屏 1.0，无颜色目标（仅 VS 的 PSO / 仅顶点阶段的 pipeline）；pass 2 渲染相机视角下的地面 + 旋转立方体 + 柱子 + 低盒，把片元的光源裁剪坐标映射为 `uv`/`refDepth`，减去 `kShadowBias + kShadowSlopeBias * slope`，再用固定的 3x3 `SampleCmpLevelZero` PCF 对 `LESS_EQUAL` + 点采样 + clamp 的比较采样器求和（D3D12 静态采样器 `s0` / Vulkan `VkSampler compareEnable = VK_TRUE`）；每个 pass 4 次索引绘制，共用 192 字节 `b0` `{viewProj, lightViewProj, world}`；阴影贴图状态切换 `DEPTH_WRITE <-> PIXEL_SHADER_RESOURCE` / `DEPTH_STENCIL_ATTACHMENT_OPTIMAL <-> SHADER_READ_ONLY_OPTIMAL` —— **D3D12 + Vulkan** |
| `source/gpu_timing/` | [gpu_timing.md](docs/gpu_timing.md) | GPU 计时：复用未修改的 `depth_test` 旋转立方体（`REUSE_SHADER_SET depth_test`，没有新增 HLSL）；每帧两个硬件时间戳查询 —— D3D12 用 `D3D12_QUERY_HEAP_TYPE_TIMESTAMP` 查询堆 + `EndQuery(D3D12_QUERY_TYPE_TIMESTAMP, 0/1)` + `ResolveQueryData(0, 2)` 拷进 16 字节 READBACK 缓冲 → `WaitForGpu` → `Map` → `ms = (end - begin) * 1000.0 / GetTimestampFrequency`；Vulkan 用 `VkQueryPool(VK_QUERY_TYPE_TIMESTAMP, 2)` + `vkCmdResetQueryPool` + `vkCmdWriteTimestamp(TOP_OF_PIPE/BOTTOM_OF_PIPE)` → `WaitIdle` → `vkGetQueryPoolResults`（64 位，按 `timestampValidBits` 掩码）→ `ms = ticks * timestampPeriod * 1e-6`；每渲染一帧打印一行裸 `[TIMING] frame=<N> ms=<0.0000>`（帧号从 0 开始），外加一行 `summary` / `min` / `max`；帧时间非正或非有限时以 1 退出 —— **D3D12 + Vulkan** |
| `source/deferred_mrt/` | [deferred_mrt.md](docs/deferred_mrt.md) | 延迟 G-buffer + 多渲染目标：pass 1 把 `depth_test` 立方体画一次，写入两张颜色目标 —— albedo `R8G8B8A8_UNORM`（`SV_Target0`）和编码为 `n*0.5+0.5` 的世界法线 `R16G16B16A16_FLOAT`（`SV_Target1`，逐片元从 cube-local 位置重建）—— 外加保留的 `D32_FLOAT` 深度缓冲（`storeOp = STORE`）；D3D12 用 `OMSetRenderTargets(2, ...)` + 一个 `ResourceBarrier(3, ...)` 批次（`RENDER_TARGET`/`DEPTH_WRITE` → `PIXEL_SHADER_RESOURCE`）、静态 POINT+CLAMP 采样器 `s0`、覆盖 `D32_FLOAT` 深度的 `R32_FLOAT` SRV；Vulkan 用 2 颜色附件 + 深度的 G-buffer `VkRenderPass`、每图像两个视图（附件 + 采样）、显式 `VkImageMemoryBarrier` 在 `SHADER_READ_ONLY_OPTIMAL` 之间转换（颜色和 `DEPTH` aspect）、`D32_SFLOAT` 深度视图作 `SAMPLED_IMAGE`；pass 2 是全屏三角形采样 albedo + normal + depth（`deferred_mrt_lighting.hlsl`）：左半边 = 光照 `N.L`，右半边 = 线性化深度渐变；pass 2 后三张 G-buffer 图像切回附件布局 —— **D3D12 + Vulkan** |
| `source/cubemap_skybox/` | [cubemap_skybox.md](docs/cubemap_skybox.md) | 立方体天空盒 + 环境反射：程序化 6 × 64x64 RGBA8 立方体贴图（`CubemapSkyboxData.h`，面 `+X,-X,+Y,-Y,+Z,-Z`，行顶优先，98304 字节 staging 上传），每帧采样两次 —— pass 1 全屏 `SV_VertexID` 天空（深度关闭）用相机视线采样，pass 2 旋转立方体（`POSITION` + `NORMAL`，深度 LESS + 写入，背面剔除）采样 `reflect(-V, N)`；`LINEAR` + `CLAMP` 采样器；D3D12 `Texture2D DepthOrArraySize=6` + `D3D12_SRV_DIMENSION_TEXTURECUBE`，Vulkan `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` `arrayLayers=6` + `VK_IMAGE_VIEW_TYPE_CUBE`；64 字节天空 / 128 字节物体常量（`b0` 根常量 / push constants）；跨后端差异 4 像素 ±1 LSB（`maxDelta 1`，超容差 0.000%）—— **D3D12 + Vulkan** |
| `source/resource_states/` | [resource_states.md](docs/resource_states.md) | 资源状态 / 布局：一张离屏 `R8G8B8A8_UNORM` 纹理每帧走完整状态循环 —— 场景 pass 把 `depth_test` 立方体渲染进去 + `D32` 深度 → `RENDER_TARGET → PIXEL_SHADER_RESOURCE` / `COLOR_ATTACHMENT_OPTIMAL → SHADER_READ_ONLY_OPTIMAL` → display 1 采样（`1 - rgb` 到后备缓冲）→ `PIXEL_SHADER_RESOURCE → COPY_SOURCE` / `SHADER_READ_ONLY_OPTIMAL → TRANSFER_SRC_OPTIMAL` → `CopyTextureRegion` / `vkCmdCopyImage` 到 `copyTarget`（保持 `COPY_DEST` / `TRANSFER_DST_OPTIMAL`，从不转换）→ `COPY_SOURCE → UNORDERED_ACCESS` / `TRANSFER_SRC_OPTIMAL → GENERAL` → 计算着色器（`resource_states_compute.hlsl`，8x8 组，`Dispatch` / `vkCmdDispatch(160, 90, 1)`）通过 `u0`（UAV / storage image，`set 0 binding 0`）原地调色 `rgb * 0.8 + (0.10, 0.04, 0)` + UAV 屏障 / 内存屏障（不是 `[STATE]` 行）→ `UNORDERED_ACCESS → PIXEL_SHADER_RESOURCE` / `GENERAL → SHADER_READ_ONLY_OPTIMAL` → display 2 再次采样 → `PIXEL_SHADER_RESOURCE → RENDER_TARGET` / `SHADER_READ_ONLY_OPTIMAL → COLOR_ATTACHMENT_OPTIMAL`；每帧五行 `[STATE] offscreen: <from> -> <to>`（D3D12 状态名 ↔ Vulkan 布局名）；全新像素对：`0.000%` 超容差、`MaxDelta 0` —— 冻结截图逐字节一致（SHA-256 `FC78FF17…97BF79`）—— **D3D12 + Vulkan** |
| `shaders/` | 各 demo 页面 | 由 `dxc` 编译两次的 HLSL 源：`triangle.hlsl`、`resource_binding.hlsl`、`depth_test.hlsl`、`texture_sampling.hlsl`、`instancing.hlsl`、`render_to_texture_scene.hlsl` + `render_to_texture_present.hlsl`、`compute_plasma.hlsl`、`blending_msaa.hlsl`、`compute_readback.hlsl` + `compute_readback_present.hlsl`、`shadow_map.hlsl` + `shadow_map_depth.hlsl`、`deferred_mrt_gbuffer.hlsl` + `deferred_mrt_lighting.hlsl`、`cubemap_skybox.hlsl` + `cubemap_skybox_sky.hlsl`、`resource_states_scene.hlsl` + `resource_states_display.hlsl` + `resource_states_compute.hlsl`（D3D12 用 DXIL，Vulkan 用 SPIR-V）；`resize_swapchain_rebuild` 和 `gpu_timing` 复用 `depth_test.hlsl` |
| `ThirdParty/` | — | 本地第三方库（预编译 GLFW 二进制 + volk 源码），各自带有 LICENSE |
| `VERSION` | — | 由 `vcalc` 根据 git 历史计算的版本号，在 CMake 配置时读取 |
| `docs/` | [verification.md](docs/verification.md) | 设计笔记、两个 API 的对应关系、逐 demo 页面，以及回归/像素门禁结果 |

更多细节见 [docs/graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md)；第三方组件与许可证见 [ThirdPartyNotices.md](ThirdPartyNotices.md)。

## 环境要求

- Windows 10/11 x64
- Visual Studio 2026（含 MSVC v145 和 Windows SDK）
- Vulkan SDK 1.4.x，并设置 `VULKAN_SDK` 环境变量（构建使用其中的 `dxc.exe`）
- CMake 3.25+
- Ninja（随 VS 安装；`build.bat` 会自动定位）
- 支持 D3D12 和 Vulkan 1.1+ 的 GPU 驱动

第三方库（GLFW、volk）已放在 `ThirdParty/` 中，因此配置和构建**完全不需要网络**：

| 组件 | 形式 | 路径 |
| --- | --- | --- |
| GLFW 3.5.1 | 官方预编译二进制（`glfw3.dll` + `glfw3dll.lib` + 头文件） | `ThirdParty/GLFW/` |
| volk 1.4.363 | 源码（`volk.c` / `volk.h`），作为本项目的静态库构建 | `ThirdParty/volk/` |

每次构建后 `glfw3.dll` 会被复制到可执行文件旁边，因此可以直接双击运行。

## 构建

最简单的方式是使用仓库根目录的 `build.bat`（自动定位 VS、调用 vcvars64，默认构建 Debug）：

```powershell
.\build.bat                    # Debug
.\build.bat release            # Release
.\build.bat clean              # 删除 out/debug 并从零重建（默认 Debug）
.\build.bat clean release
.\build.bat clean orion        # 隔离构建树：out/orion/debug
.\build.bat release orion      # out/orion/release
```

`clean` 只删除当前正在构建的配置，不会清空整个 `out/`。可选的 tag 为每个人/构建任务提供独立构建树（见下方「产物」），从而支持安全并行构建。

等价的手动命令（在 **x64 Developer Command Prompt** 中运行，或直接使用 `build.bat`）：

```powershell
cmake --preset debug           # 配置 Debug；输出到 out/debug/
cmake --build --preset debug

cmake --preset release         # 配置 Release；输出到 out/release/
cmake --build --preset release
```

生成器是 **Ninja**（不是 MSBuild）。这样可以导出 `compile_commands.json`，而且每个源文件只有一个 Debug 条目，语言服务器不会误用 Release 编译选项。Debug 和 Release 是两个独立目录，不会互相覆盖缓存。所有构建输出都在 `out/` 下，仓库根目录保持干净。

产物：

```
out/debug/bin/d3d12_<demo>.exe                 # Debug
out/debug/bin/vulkan_<demo>.exe
out/release/bin/...                            # Release 同名文件
out/<tag>/debug/bin/...                        # 带 tag 的构建，见下文
```

`<demo>` 是「目录」表中的每个 demo —— 当前共 30 个可执行文件（15 对：包括 `resource_states` 在内的每个 demo 现在都同时提供两个后端；上面的 dated 门禁基线记录的是 master@a1a19e8、2026-12-30 实测的 30 目标运行结果）。带 tag 的构建保留独立构建树（`build.bat clean orion` -> `out/orion/debug`），因此两个人可以同时构建而不会删除对方的二进制文件；`pwsh scripts/verify.ps1 -BuildTag orion` 使用同一构建树。默认的 `out/debug` 保持不变。

当前验证状态：15 个示例（30 个目标）的 D3D12 与 Vulkan 双端均已实现。当前门禁（截至 master@a1a19e8，2026-12-30 实测）：`VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS` —— 30 个目标 = 15 对 demo × 2 后端；13 个像素对；3 个功能检查 = resize 四阶段按 demo 计 1 个 + `compute_buffer_readback` 负向对照计 1 个 + `gpu_timing` 结构化计时检查计 1 个。`shadow_map` pair 超容差 0.001%、maxDelta 29（6 像素已知边界，详见 [docs/shadow_map.md](docs/shadow_map.md) 与 [docs/verification.md](docs/verification.md)）；完整基线见 [docs/verification.md](docs/verification.md)。

## 运行

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe

.\out\debug\bin\d3d12_depth_test.exe                 # 深度测试，D3D12
.\out\debug\bin\vulkan_depth_test.exe                # 深度测试，Vulkan
.\out\debug\bin\d3d12_compute_shader.exe             # 计算 pass，D3D12
.\out\debug\bin\vulkan_compute_shader.exe            # 计算 pass，Vulkan

.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # 渲染 120 帧后自动退出，适合脚本验证
```

所有可执行文件都支持 `--frames N`；`--screenshot <file.ppm>` 写出最后一帧，`--self-test` 在画面只有清屏色时失败，`--freeze-time <s>` 把动画固定在某个相位，便于逐像素比较两个后端。

按 ESC 或关闭窗口退出。

## 版本号

版本号不是手写的；`vcalc` 从 git 历史推导：最早的提交为 `0.0.0.0`，之后的每次提交按自身变更类型（`breaking` / `api` / `fix` / `chore`）递增一位。答案保存在 `.git/vcalc/` 中；版本库只提交 `VERSION` 文件。

```powershell
vcalc list        # 显示每个提交计算出的版本号（首次会询问各提交的变更类型）
vcalc write       # 把最新版本写入 ./VERSION
```

`CMakeLists.txt` 读取 `VERSION` 并传给 `project()`，配置时打印 `-- Project version: x.y.z.w`。

## 语言服务器（clice / clangd）

`CMAKE_EXPORT_COMPILE_COMMANDS=ON` 会生成 `out/debug/compile_commands.json`。由于构建树不在 clangd 默认查找的 `build/` 位置，Debug 构建还会**在仓库根目录复制一份**，因此打开项目后编辑器立刻就能找到，无需配置路径：

```
E:\git_project\LearningGraphicsAPIs\compile_commands.json
```

也可以指向构建目录中的原始文件：`E:\git_project\LearningGraphicsAPIs\out\debug\compile_commands.json`。Release 构建不会覆盖根目录副本（它只由 Debug 生成），因此编辑器中的 `_DEBUG` 块不会变灰。

若要在 VS 中单步调试，用「打开文件夹」打开仓库根目录即可（VS 会读取 `CMakePresets.json`）；不需要 `.sln`。

## 注意事项

- 仓库**不保留任何 VS 工程文件**（`.sln` / `.vcxproj` 是生成产物，已在 `.gitignore` 中排除）。要修改配置请编辑 `CMakeLists.txt`。
- GLFW 以 DLL 方式使用：`glfw3.dll` 必须与可执行文件放在一起（CMake 会自动复制）。官方二进制只有一种 CRT 变体（`/MD`）；Debug 配置链接静态库会触发 `LNK4098`，因此使用 DLL。
- 除 `resize_swapchain_rebuild` 外，所有 demo 的窗口固定为 1280x720 且不可缩放；`resize_swapchain_rebuild` 的窗口可缩放，并在缩放时重建尺寸相关目标：D3D12 重建 swap chain（`ResizeBuffers`）、RTV 和深度目标（PSO、根签名和着色器保持不变）；Vulkan 重建 `VkSwapchainKHR`（`oldSwapchain` 交接）、图像视图、framebuffer 和 `D32_SFLOAT` 深度图像（`VkRenderPass`、管线、管线布局和顶点/索引缓冲保持不变）。
- `compile_commands.json` 由 Ninja / Makefile 生成器产生；Visual Studio 生成器**不**支持它，因此不要用 `-G "Visual Studio ..."` 重新配置，否则它不再更新。
- `out/` 和根目录的 `compile_commands.json` 是构建产物，已在 `.gitignore` 中排除；不要提交。

## 许可证

MIT，见 [LICENSE.txt](LICENSE.txt)。
