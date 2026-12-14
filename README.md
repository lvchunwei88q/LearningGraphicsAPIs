# LearningGraphicsAPIs

用最小可运行的代码对照学习 **Direct3D 12** 与 **Vulkan**：同一份着色器、同一个画面，
两个后端各自从零建设备、建管线（PSO）、画一个三角形。

## 内容

| 目录 | 说明 |
| --- | --- |
| `common/` | 两个后端的公共代码（GLFW 窗口、日志、HRESULT 断言、着色器读取、命令行解析） |
| `shaders/triangle.hlsl` | 唯一一份 HLSL，构建时用 `dxc` 编出 DXIL（D3D12）和 SPIR-V（Vulkan） |
| `d3d12_demo/` | D3D12 版：设备 → 根签名 → PSO → 绘制 |
| `vulkan_demo/` | Vulkan 版：实例 → 设备 → 交换链 → 管线 → 绘制 |
| `ThirdParty/` | 本地第三方库（GLFW 预编译二进制 + volk 源码），带各自 LICENSE |
| `docs/` | 设计说明、两个 API 的对应关系、踩过的坑 |

更详细的说明见 [docs/graphics-pipeline-notes.md](docs/graphics-pipeline-notes.md)，
第三方组件与许可见 [ThirdPartyNotices.md](ThirdPartyNotices.md)。

## 环境要求

- Windows 10/11 x64
- Visual Studio 2026（含 MSVC v145 与 Windows SDK）
- Vulkan SDK 1.4.x，设置 `VULKAN_SDK` 环境变量（构建时要用里面的 `dxc.exe`）
- CMake 3.25+
- 显卡驱动支持 D3D12 与 Vulkan 1.1+

第三方库（GLFW、volk）已经放在 `ThirdParty/` 里，configure 和构建**全程不需要联网**：

| 组件 | 形式 | 路径 |
| --- | --- | --- |
| GLFW 3.5.1 | 官方预编译二进制（`glfw3.dll` + `glfw3dll.lib` + 头文件） | `ThirdParty/GLFW/` |
| volk 1.4.363 | 源码（`volk.c` / `volk.h`），编成本工程的静态库 | `ThirdParty/volk/` |

`glfw3.dll` 会在每次构建后自动复制到 exe 旁边，直接双击运行即可。

## 构建

最省事的方式是根目录的 `build.bat`（自动定位 VS、默认编 Debug）：

```powershell
.\build.bat              # Debug
.\build.bat release      # Release
.\build.bat clean        # 删掉 build/ 从零重建（默认 Debug）
.\build.bat clean release
```

等价的手动命令：

```powershell
cmake --preset vs2026          # 配置，产物在 build/
cmake --build --preset debug   # 或 --preset release
```

也可以不用 preset：

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug
```

产物：

```
build/bin/Debug/d3d12_demo.exe
build/bin/Debug/vulkan_demo.exe
```

需要单步调试时，直接打开 `build/LearningGraphicsAPIs.sln`（CMake 自动生成，**不要手改**）。

## 运行

```powershell
.\build\bin\Debug\d3d12_demo.exe
.\build\bin\Debug\vulkan_demo.exe

.\build\bin\Debug\vulkan_demo.exe --frames 120   # 跑 120 帧后自动退出，便于脚本验证
```

ESC 或关闭窗口退出。

## 注意

- 仓库里**不保存任何 VS 工程文件**（`.sln` / `.vcxproj` 都是 CMake 生成的产物，已在 `.gitignore` 中排除）。
  要改配置请改 `CMakeLists.txt`。
- GLFW 用的是 DLL 版本，`glfw3.dll` 必须和 exe 在同一个目录（CMake 已自动复制）。
  官方只提供一种 CRT 配置（`/MD`）的库，Debug 配置去链静态版会触发 `LNK4098`，所以走 DLL。
- 窗口固定 1280×720 不可缩放，暂时没有做交换链重建。

## License

MIT，见 [LICENSE.txt](LICENSE.txt)。
