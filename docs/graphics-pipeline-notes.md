# D3D12 / Vulkan 最小管线示例

两个可执行文件做同一件事：打开窗口、创建设备、构建管线（PSO）、画一个三角形，并在退出时干净释放所有资源。
代码刻意写成可以并排阅读；D3D12 与 Vulkan 的字段名一一对应。

## 目录结构

```
source/            all code that gets compiled lives here (CMake variable SOURCE_DIR)
  common/            platform-independent shared code (static library common)
    CommonConfig.h     window size, frames in flight, clear color — shared by both backends
    Window.h/.cpp      GLFW window: only opens a window, creates no graphics context; provides the HWND for D3D12
    Log.h/.cpp         tiny logger that also switches the console to UTF-8
    Check.h            HR() macro: throws when an HRESULT fails
    ShaderIO.h/.cpp    loads .cso / .spv binaries
    AppCommon.h/.cpp   command-line parsing + exit condition (--frames N frame limit)
  common/d3d12/      D3D12 foundation (static library d3d12_common)
    D3D12Context.h/.cpp  debug layer, factory, device, queue, swap chain, RTVs, frame slots, fence
  common/vulkan/     Vulkan foundation (static library vulkan_common)
    VkContext.h/.cpp     instance, validation layers, surface, device, swap chain, image views, render pass,
                         framebuffers, command pool/buffers, semaphores and fences
    VkCheck.h            VK_CHECK macro: throws when a VkResult fails (symmetric to HR())
  min_triangle/              minimal triangle (vertices computed in the shader, touches no resources)
    d3d12/main.cpp             D3D12 version: just root signature + PSO + record and draw
    vulkan/main.cpp            Vulkan version: just VkPipelineLayout + VkPipeline + record and draw
  resource_binding/          resource binding test (vertex buffer + per-frame constants + descriptors)
    d3d12/main.cpp             D3D12 version: only owns the PSO, command list, and main loop
    d3d12/ShaderBinding.h/.cpp D3D12 version: root signature, vertex/constant buffers, CBV descriptor heap, Bind()
    vulkan/main.cpp            Vulkan version: only owns the VkPipeline, command recording, main loop
    vulkan/ShaderBinding.h/.cpp Vulkan version: set layout, pipeline layout, vertex/UBO, descriptor set, Bind()
shaders/
  triangle.hlsl        shader for the minimal triangle, compiled twice by dxc (DXIL / SPIR-V)
  resource_binding.hlsl shader for the resource binding test (VSInput + b0 + b1)
```

（上面的目录树保留英文注释原样，便于与源码目录一一对照。）

分界线是“能画任何东西之前需要的一切”：设备、交换链、RTV/Framebuffer 和同步对象放在 `common/<backend>/`；
每个 demo 只拥有自己的 PSO 和每帧记录的命令。**这里没有共享抽象接口**（没有 `IRenderDevice` 之类的虚基类）：
两个基础设施分别编写，因为两个 API 之间的差异正是我们要学习的内容——把它们包进接口会把差异藏起来。

## 构建

生成器是 **Ninja**（单配置），而不是 MSBuild。原因：`CMAKE_EXPORT_COMPILE_COMMANDS` 只被 Makefile / Ninja 生成器支持，
并且单配置下每个源文件在 `compile_commands.json` 中只有一条 Debug 条目，语言服务器不会误选 Release 编译选项。

```powershell
.\build.bat                 # one shot: find VS, run vcvars64, configure + build (Debug)
.\build.bat release         # Release
.\build.bat clean           # wipe out/ and rebuild
```

手动命令（在 x64 Developer Command Prompt 中）：

```powershell
cmake --preset debug            # -> out/debug/
cmake --build --preset debug

cmake --preset release          # -> out/release/
cmake --build --preset release
```

输出（全部位于 `out/` 下，仓库根目录保持没有构建目录）：

```
out/debug/bin/d3d12_min_triangle.exe              # Debug
out/debug/bin/vulkan_min_triangle.exe
out/debug/bin/d3d12_resource_binding.exe
out/debug/bin/vulkan_resource_binding.exe
out/release/bin/...                              # same names for Release
```

`out/debug/compile_commands.json` 是 clice / clangd 使用的文件。由于构建树不在它们默认查找的 `<project>/build/` 位置，
Debug 构建还会把它拷贝到仓库根目录（`compile_commands.json`），编辑器一打开项目就能找到；Release 不会覆盖根目录的副本。

仓库不保存 `.sln` / `.vcxproj`：这些本来就是生成产物，且已在 `.gitignore` 中排除。要逐步调试，用 Visual Studio 的
“Open Folder”打开仓库根目录（它会读取 `CMakePresets.json`）。**不要**手工编辑生成的项目属性——请修改 `CMakeLists.txt`。

运行：

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe
.\out\debug\bin\d3d12_resource_binding.exe
.\out\debug\bin\vulkan_resource_binding.exe
.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # renders 120 frames then exits automatically, handy for scripted verification
```

按 ESC 或关闭窗口退出。

## 关键设计要点

**1. 一份 HLSL 源，两种输出**

CMake 用 Vulkan SDK 中的 `dxc.exe` 对 `shaders/triangle.hlsl` 编译两次：

| 目标 | 命令 | 输出 |
| --- | --- | --- |
| D3D12 | `dxc -T vs_6_0 -E VSMain ...` | `triangle.vs.cso`（DXIL） |
| Vulkan | `dxc -T vs_6_0 -E VSMain -spirv -fspv-entrypoint-name=main ...` | `triangle.vs.spv`（SPIR-V） |

`-fspv-entrypoint-name=main` 至关重要：默认情况下 DXC 会把 HLSL 入口名（`VSMain`）写进 SPIR-V，
而 Vulkan 创建管线时传入的是 `"main"`。不重命名为 main，就会立刻得到“entry point not found”错误。

**2. 顶点不放进缓冲**

两个顶点着色器都只接受一个 `SV_VertexID` 参数，从着色器内部的表查顶点位置。好处是：D3D12 的 `InputLayout` 为空，
Vulkan 的 `VkPipelineVertexInputStateCreateInfo` 全零，跳过围绕顶点缓冲、上传堆和内存分配的大段样板代码，
注意力留在设备/管线上。

**3. 坐标系的 Y 方向**

HLSL 裁剪空间 Y 向上，而 Vulkan NDC 的 Y 向下。Vulkan 版本用负高度 viewport（`viewport.height = -h`，Vulkan 1.1+ 核心特性）
翻转一次，两个窗口看起来完全一样。

**4. 色彩空间**

Vulkan 交换链优先选 `B8G8R8A8_UNORM` 而不是 `_SRGB`。sRGB 交换链会把清屏色和着色器输出再编码一次，
使同样的 0.06 在屏幕上变为约 0.25，与 D3D12 的 UNORM 不匹配。若要做正确的色彩管理，
请把 `source/common/vulkan/VkContext.cpp` 中 `CreateSwapChain()` 的格式切换为 `_SRGB` 变体，并同步修改
`source/common/d3d12/D3D12Context.h` 中的 `kBackBufferFormat`。

**5. 同步**

- D3D12：每帧一个 `ID3D12CommandAllocator`，用 fence + Win32 event 等待 GPU（在 `D3D12Context` 内部）。
- Vulkan：命令缓冲必须“每帧一个在途”（提交后处于 pending，直到 fence 信号才能重置）；`imageAvailable` 信号量按帧分配，
  而 `renderFinished` 必须按**交换链图像**分配——呈现是异步的，在呈现真正用完信号量之前不能复用。
  按帧分配会触发验证层错误 `VUID-vkQueueSubmit-pSignalSemaphores-00067`（在 `VkContext` 内部）。

**6. 每帧接口**

两个基础设施暴露同一对方法；demo 只在其间记录命令：

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 开始一帧 | `BeginFrame()` → 帧槽索引（等待 fence + 重置分配器） | `BeginFrame()` → `Frame{frameIndex, imageIndex, cmd}`（等待 fence + 获取图像 + 重置命令缓冲） |
| 结束一帧 | `EndFrame(slot, cmdList)`（执行 + Present + 记录 fence） | `EndFrame(frame)`（提交 + 呈现） |
| 销毁前 | `WaitForGpu()` | `WaitIdle()` |

## 资源绑定测试（resource_binding）

最小三角形刻意回避“资源”：顶点在着色器中计算，完全没有常量。本 demo 补上这块空缺，展示两个 API 的
**资源入口**如何对应：

| 目标 | D3D12 | Vulkan |
| --- | --- | --- |
| 声明资源入口 | root signature（`ID3D12RootSignature`） | pipeline layout（`VkPipelineLayout`）+ descriptor set layout |
| 每帧小数据（offset/scale，16 字节） | root constants `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`、`SetGraphicsRoot32BitConstants(0, 4, ...)` | push constant、`vkCmdPushConstants(...)` |
| 常规常量缓冲（tint） | descriptor table + 描述符堆里的一个 CBV、`SetGraphicsRootDescriptorTable(1, ...)` | descriptor set、`binding = 1` 的 `UNIFORM_BUFFER`、`vkCmdBindDescriptorSets(...)` |
| 顶点数据 | `IASetVertexBuffers` + PSO 中的 `D3D12_INPUT_ELEMENT_DESC` | `vkCmdBindVertexBuffers` + `VkVertexInputBinding/AttributeDescription` |
| CPU 写、GPU 读 | `D3D12_HEAP_TYPE_UPLOAD` + 持久映射 `Map` | `HOST_VISIBLE | HOST_COHERENT` + 持久映射 `vkMapMemory` |

几个容易踩的点，代码中都有注释：

- `register(b1)` 被 dxc 直接映射为 SPIR-V `binding = 1`，所以使用 binding 1 的 Vulkan 描述符正好对齐；不需要 `-fvk-bind-register`。
- push constant 是 Vulkan 独有概念；着色器按构建宏 `SPIRV_PUSH_CONSTANTS` 分支：SPIR-V 编译定义
  `-DSPIRV_PUSH_CONSTANTS=1` 并把常量块标记为 `[[vk::push_constant]]`；DXIL 编译不定义。
- 在 D3D12 中要使用 descriptor table，根参数类型必须是 `DESCRIPTOR_TABLE` + `DESCRIPTOR_RANGE`
  （写成 `TYPE_CBV` 时只能用 `SetGraphicsRootConstantBufferView` 设置，无法使用表）；并且描述符堆必须带
  `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE`，否则即使绑定了也无法读取。
- Vulkan uniform buffer 要调用 `vkGetBufferMemoryRequirements`，再用 `FindMemoryType` 选择内存类型，不能凭空指定。
- 三角形通常会铺满窗口；这里 `scale` 常量（约 0.38，带轻微呼吸运动）把它缩成小图形，`offset` 让它缓慢漂移——
  **画面在动意味着常量确实每帧被读取**，而顶点颜色来自顶点缓冲。这两点正是本 demo 要验证的。

## 依赖

一切都在本地 `ThirdParty/` 中；配置不需要网络。

| 库 | 用途 | 形式 |
| --- | --- | --- |
| GLFW 3.5.1 | 窗口 + Win32 消息循环 + `glfwCreateWindowSurface` | 官方预编译二进制：`glfw3.dll` + `glfw3dll.lib` + 头文件 |
| volk 1.4.363 | Vulkan 函数指针加载器 | 源码 `volk.c`/`volk.h`，构建为静态库 |
| DirectXMath | 数学（这些示例尚未使用） | 随 Windows SDK 提供 |

为什么 GLFW 用 DLL 而不是静态库：官方二进制只有一种 CRT 口味（`/MD`），在 Debug 配置（`/MDd`）下链接静态库会报 `LNK4098`
（MSVCRT 冲突）。用 DLL 时两种 CRT 互相独立，两种构建都干净。在 CMake 中，`copy_glfw_dll()` 在每次构建后把 DLL 拷到可执行文件旁边。

D3D12 侧只链接系统库 `d3d12.lib` / `dxgi.lib`，不使用 `d3dx12.h` 之类的辅助头；每个结构体字段都写出来，方便看清哪些字段是必填的。

## 已知观察

- **AMD + 验证层**：`vkCreateSwapchainKHR` 偶尔报告 `pCreateInfo->flags has VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)`。
  实际传入的 `flags` 是 0；这是误报，不影响执行。
- **窗口固定 1280x720**：为回避 Vulkan 交换链重建（几十行样板），目前禁用缩放。若增加缩放支持，需要处理
  `VK_ERROR_OUT_OF_DATE_KHR` 并重建 swapchain / imageView / framebuffer / renderPass 的关联。
  （当前 `resize_swapchain_rebuild` 示例已实现可缩放窗口与重建路径，见其文档。）