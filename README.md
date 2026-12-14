# LearningGraphicsAPIs

用最小可运行的代码对照学习 **Direct3D 12** 与 **Vulkan**：同一份着色器、同一个画面，
两个后端各自从零建设备、建管线（PSO）、画一个三角形；另有 `resource_binding` 一组，
专门演示顶点缓冲 / 每帧常量 / 描述符这些"资源"怎么绑到管线上去。

## 内容

| 目录 | 说明 |
| --- | --- |
| `source/common/` | 平台无关的公共代码（GLFW 窗口、日志、HRESULT 断言、着色器读取、命令行解析）+ 共用常量 |
| `source/common/d3d12/` | D3D12 底座：调试层、设备、命令队列、交换链、RTV、帧槽与同步 |
| `source/common/vulkan/` | Vulkan 底座：实例、校验层、表面、设备、交换链、RenderPass、命令缓冲、同步 |
| `source/min_triangle/` | 最小三角形测试：`d3d12/` 与 `vulkan/` 各自一个 `main.cpp`（根签名 → PSO → 录制绘制） |
| `source/resource_binding/` | 资源绑定测试：顶点缓冲 + 每帧常量 + 描述符表/描述符集，`main.cpp` 管管线、`ShaderBinding.*` 管资源 |
| `shaders/triangle.hlsl` | 最小三角形的 HLSL，构建时用 `dxc` 编出 DXIL（D3D12）和 SPIR-V（Vulkan） |
| `shaders/resource_binding.hlsl` | 资源绑定测试的 HLSL（顶点输入 + b0 常量 + b1 常量缓冲） |
| `ThirdParty/` | 本地第三方库（GLFW 预编译二进制 + volk 源码），带各自 LICENSE |
| `VERSION` | 由 `vcalc` 从 git 历史算出的版本号，CMake configure 时读入 |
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
.\build.bat clean        # 删掉 out/ 从零重建（默认 Debug）
.\build.bat clean release
```

等价的手动命令（需要先在一个 **x64 Developer Command Prompt** 里，或用 `build.bat`）：

```powershell
cmake --preset debug           # 配置 Debug，产物在 out/debug/
cmake --build --preset debug

cmake --preset release         # 配置 Release，产物在 out/release/
cmake --build --preset release
```

用的是 **Ninja** 生成器（不是 MSBuild）。这样 `compile_commands.json` 才能导出，
而且每个源文件只有一条 Debug 条目，语言服务器不会选到 Release 的编译选项。
Debug 和 Release 是两个独立目录，互不覆盖 cache。所有构建产物都收在 `out/` 里，仓库根目录保持干净。

产物：

```
out/debug/bin/d3d12_min_triangle.exe           # Debug
out/debug/bin/vulkan_min_triangle.exe
out/debug/bin/d3d12_resource_binding.exe
out/debug/bin/vulkan_resource_binding.exe
out/release/bin/...                            # Release 同名
```

## 运行

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe

.\out\debug\bin\d3d12_resource_binding.exe            # 资源绑定测试：D3D12
.\out\debug\bin\vulkan_resource_binding.exe           # 资源绑定测试：Vulkan

.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # 跑 120 帧后自动退出，便于脚本验证
```

ESC 或关闭窗口退出。

## 版本号

版本不是手写的，由 `vcalc` 从 git 历史推导：最老的提交是 `0.0.0.0`，
之后每个提交按它自己的变更类型涨一位（`breaking` / `api` / `fix` / `chore`）。
答案存在 `.git/vcalc/` 里，只有 `VERSION` 这个文件进仓库。

```powershell
vcalc list        # 看每个提交算出来的版本（第一次会逐个问变更类型）
vcalc write       # 把最新版本写进 ./VERSION
```

`CMakeLists.txt` 会读 `VERSION` 交给 `project()`，configure 时打印 `-- 项目版本: x.y.z.w`。

## 语言服务器（clice / clangd）

`CMAKE_EXPORT_COMPILE_COMMANDS=ON` 会生成 `out/debug/compile_commands.json`；
因为构建树已经不在 clangd 默认找的 `build/` 位置，Debug 构建时会再**复制一份到仓库根目录**，
所以编辑器直接打开工程就能用，不用配路径：

```
E:\git_project\LearningGraphicsAPIs\compile_commands.json
```

想指向构建目录里的原件也可以，那就是 `E:\git_project\LearningGraphicsAPIs\out\debug\compile_commands.json`。
Release 构建不会覆盖根目录那一份（它只由 Debug 生成），免得编辑器里 `_DEBUG` 的代码块变灰。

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
- `out/` 和根目录的 `compile_commands.json` 都是构建产物，已在 `.gitignore` 中排除，别提交。

## License

MIT，见 [LICENSE.txt](LICENSE.txt)。
