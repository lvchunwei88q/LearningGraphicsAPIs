# LearningGraphicsAPIs

一套可对照阅读的 **Direct3D 12** 与 **Vulkan** 学习示例：同一种着色器，同一幅画面。
每个主题是一对 demo（`d3d12_<demo>` / `vulkan_<demo>`），共用同一份 HLSL 和命令行参数，方便逐行对照两个 API。

> **zh 分支语言策略**：代码注释与 `docs/*.md` 正文用中文；标识符、API 名、宏、日志文本、命令行参数与构建命令保持与 `master` 一致。除语言外，代码行为、命令和路径均与 `master` 同步。

## 示例一览

当前共 15 对示例（30 个可执行文件），双后端均已实现。阅读顺序见 [docs/learning-path.md](docs/learning-path.md)。
门禁结果：`VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS`，完整基线见 [docs/verification.md](docs/verification.md)。

| 目录 | 说明 |
| --- | --- |
| `source/min_triangle/` | 最小三角形：根签名/管线布局 → PSO → 绘制 |
| `source/resource_binding/` | 资源绑定：顶点缓冲、逐帧常量、描述符表/描述符集 |
| `source/depth_test/` | 深度测试：带深度缓冲和 MVP 常量的旋转立方体 |
| `source/texture_sampling/` | 纹理采样：程序生成纹理 + 上传 + SRV/采样器 |
| `source/instancing/` | 实例化：一次绘制调用画出 125 个立方体 |
| `source/render_to_texture/` | 渲染到纹理：先画到离屏纹理，再用全屏三角形呈现 |
| `source/compute_shader/` | 计算着色器：compute pass 写入纹理，再采样呈现 |
| `source/blending_msaa/` | 混合 + MSAA：不透明立方体 + 半透明四边形，4x 多重采样解析 |
| `source/resize_swapchain_rebuild/` | 交换链缩放：窗口缩放时重建 RTV/深度缓冲或交换链 |
| `source/compute_buffer_readback/` | 计算缓冲回读：GPU 计算后回读到 CPU 逐元素校验 |
| `source/shadow_map/` | 阴影贴图：深度 pass + 主 pass 的 3x3 PCF 采样 |
| `source/gpu_timing/` | GPU 计时：硬件时间戳查询，逐帧打印 `[TIMING]` 毫秒数 |
| `source/deferred_mrt/` | 延迟渲染 MRT：G-buffer 写 albedo/法线/深度，再全屏光照 |
| `source/cubemap_skybox/` | 立方体贴图天空盒：程序化 cubemap，天空 + 环境反射 |
| `source/resource_states/` | 资源状态循环：一张纹理走完渲染目标→采样→拷贝→UAV→采样→渲染目标 |

公共代码在 `source/common/`（窗口、日志、着色器加载、`DemoRunner.h` 主循环等），着色器在 `shaders/`，第三方库（GLFW、volk）在 `ThirdParty/`，设计与 API 对照笔记在 `docs/`（入口：[graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md)、[verification.md](docs/verification.md)）。许可证见 [ThirdPartyNotices.md](ThirdPartyNotices.md)。

## 环境要求

- Windows 10/11 x64、Visual Studio 2026（MSVC v145 + Windows SDK）、CMake 3.25+、Ninja
- Vulkan SDK 1.4.x，并设置 `VULKAN_SDK` 环境变量（构建用其中的 `dxc.exe`）
- 支持 D3D12 和 Vulkan 1.1+ 的显卡驱动

第三方库已放在 `ThirdParty/`，配置和构建**不需要联网**。

## 构建与运行

```powershell
.\build.bat                    # Debug，产物在 out/debug/bin/
.\build.bat release            # Release，产物在 out/release/bin/
.\build.bat clean orion        # 可选 tag：独立构建树 out/orion/debug，便于并行构建

.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # 渲染 120 帧后自动退出
```

所有可执行文件都支持 `--frames N`、`--screenshot <file.ppm>`、`--self-test`、`--freeze-time <s>`；按 ESC 或关闭窗口退出。

验证命令：`pwsh scripts/verify.ps1`（可加 `-BuildTag <tag>`）；仓库检查：`pwsh scripts/ci-check.ps1 -Branch both`。

## 说明

- 仓库不保存 `.sln` / `.vcxproj`；要改配置请编辑 `CMakeLists.txt`（生成器为 Ninja，可导出 `compile_commands.json` 供 clice/clangd 使用，Debug 构建会在仓库根目录复制一份）。
- `glfw3.dll` 需与可执行文件放在一起（构建时自动复制）。
- 除 `resize_swapchain_rebuild` 外，窗口固定为 1280x720。
- 版本号由 `vcalc` 根据 git 历史计算并写入 `VERSION`（`vcalc list` / `vcalc write`）。
- `out/` 和根目录的 `compile_commands.json` 是构建产物，不要提交。

## 许可证

MIT，见 [LICENSE.txt](LICENSE.txt)。