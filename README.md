# LearningGraphicsAPIs

用最小可运行的代码对照学习 **Direct3D 12** 与 **Vulkan**：同一份着色器、同一个画面，
两个后端各自从零建设备、建管线（PSO）、画一个三角形。

## 内容

| 目录 | 说明 |
| --- | --- |
| `common/` | 平台无关的公共代码（GLFW 窗口、日志、HRESULT 断言、着色器读取、命令行解析）+ 共用常量 |
| `common/d3d12/` | D3D12 底座：调试层、设备、命令队列、交换链、RTV、帧槽与同步 |
| `common/vulkan/` | Vulkan 底座：实例、校验层、表面、设备、交换链、RenderPass、命令缓冲、同步 |
| `shaders/triangle.hlsl` | 唯一一份 HLSL，构建时用 `dxc` 编出 DXIL（D3D12）和 SPIR-V（Vulkan） |
| `d3d12_demo/` | D3D12 版：根签名 → PSO → 录制绘制 |
| `vulkan_demo/` | Vulkan 版：VkPipelineLayout → VkPipeline → 录制绘制 |
| `ThirdParty/` | 本地第三方库（GLFW 预编译二进制 + volk 源码），带各自 LICENSE |
| `docs/` | 设计说明、两个 API 的对应关系、踩过的坑 |

更详细的说明见 [docs/graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md)，
第三方组件与许可见 [ThirdPartyNotices.md](ThirdPartyNotices.md)。

## 环境要求

- Windows 10/11 x64
- Visual Studio 2026（含 MSVC v145 与 Windows SDK）
- Vulkan SDK 1.4.x，设置 `VULKAN_SDK` 环境变量（构建时要用里面的 `dxc.exe`）
- CMake 3.25+
- Ninja（VS 安装时会自带一份，`build.bat` 会自动找到）
- 显卡驱动支持 D3D12 与 Vulkan 1.1+

第三方库（GLFW、volk）已经放在 `ThirdParty/` 里，configure 和构建**全程不需要联网**：

| 组件 | 形式 | 路径 |
| --- | --- | --- |
| GLFW 3.5.1 | 官方预编译二进制（`glfw3.dll` + `glfw3dll.lib` + 头文件） | `ThirdParty/GLFW/` |
| volk 1.4.363 | 源码（`volk.c` / `volk.h`），编成本工程的静态库 | `ThirdParty/volk/` |

`glfw3.dll` 会在每次构建后自动复制到 exe 旁边，直接双击运行即可。

## 构建

最省事的方式是根目录的 `build.bat`（自动定位 VS、调 vcvars64、默认编 Debug）：

```powershell
.\build.bat              # Debug
.\build.bat release      # Release
.\build.bat clean        # 删掉 build/ 与 build-release/ 从零重建（默认 Debug）
.\build.bat clean release
```

等价的手动命令（需要先在一个 **x64 Developer Command Prompt** 里，或用 `build.bat`）：

```powershell
cmake --preset debug           # 配置 Debug，产物在 build/
cmake --build --preset debug

cmake --preset release         # 配置 Release，产物在 build-release/
cmake --build --preset release
```

用的是 **Ninja** 生成器（不是 MSBuild）。这样 `compile_commands.json` 才能导出，
而且每个源文件只有一条 Debug 条目，语言服务器不会选到 Release 的编译选项。
Debug 和 Release 是两个独立目录，互不覆盖 cache。

产物：

```
build/bin/d3d12_demo.exe           # Debug
build/bin/vulkan_demo.exe
build-release/bin/d3d12_demo.exe   # Release
build-release/bin/vulkan_demo.exe
```

## 运行

```powershell
.\build\bin\d3d12_demo.exe
.\build\bin\vulkan_demo.exe

.\build\bin\vulkan_demo.exe --frames 120   # 跑 120 帧后自动退出，便于脚本验证
```

ESC 或关闭窗口退出。

## 语言服务器（clice / clangd）

Debug 配置会生成 `build/compile_commands.json`（`CMAKE_EXPORT_COMPILE_COMMANDS=ON`）。
`build/` 是 clangd 的默认查找位置，clice 一般不用额外配置就能发现；
如果它要求手填路径，填这个：

```
E:\git_project\LearningGraphicsAPIs\build\compile_commands.json
```

Release 构建对应 `build-release/compile_commands.json`，一般不需要给编辑器用。

在 VS 里想单步调试时，用「打开文件夹」方式打开仓库根目录（VS 会读取 `CMakePresets.json`），
不需要 `.sln`。

## 注意

- 仓库里**不保存任何 VS 工程文件**（`.sln` / `.vcxproj` 都是生成产物，已在 `.gitignore` 中排除）。
  要改配置请改 `CMakeLists.txt`。
- GLFW 用的是 DLL 版本，`glfw3.dll` 必须和 exe 在同一个目录（CMake 已自动复制）。
  官方只提供一种 CRT 配置（`/MD`）的库，Debug 配置去链静态版会触发 `LNK4098`，所以走 DLL。
- 窗口固定 1280×720 不可缩放，暂时没有做交换链重建。
- `compile_commands.json` 由 Ninja / Makefile 生成器产出，Visual Studio 生成器**不支持**这项，
  所以不要随手 `-G "Visual Studio ..."` 重新配置，否则它不会更新。

## License

MIT，见 [LICENSE.txt](LICENSE.txt)。
