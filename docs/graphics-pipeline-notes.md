# D3D12 / Vulkan 最小管线示例

两个可执行文件，干同一件事：开窗口、建设备、建管线（PSO）、画一个三角形、退出时干净释放。
代码刻意写成"能对照着读"的形式，中英文字段名一一对应。

## 目录

```
source/            被编译的代码都在这里（CMake 变量 SOURCE_DIR）
  common/            平台无关的公共代码（静态库 common）
    CommonConfig.h     窗口尺寸、帧在飞数量、清屏色，两个后端共用一份
    Window.h/.cpp      GLFW 窗口，只开窗、不建图形上下文；给 D3D12 提供 HWND
    Log.h/.cpp         极简日志，顺手把控制台切到 UTF-8
    Check.h            HR() 宏：HRESULT 失败抛异常
    ShaderIO.h/.cpp    读 .cso / .spv 二进制
    AppCommon.h/.cpp   命令行解析 + 退出条件（--frames N 限帧）
  common/d3d12/      D3D12 底座（静态库 d3d12_common）
    D3D12Context.h/.cpp  调试层、工厂、设备、队列、交换链、RTV、帧槽、fence
  common/vulkan/     Vulkan 底座（静态库 vulkan_common）
    VkContext.h/.cpp     实例、校验层、表面、设备、交换链、图像视图、RenderPass、
                         Framebuffer、命令池/缓冲、信号量与围栏
    VkCheck.h            VK_CHECK 宏：VkResult 失败抛异常（和 HR() 对称）
  min_triangle/              最小三角形（顶点在着色器里现算，不碰任何资源）
    d3d12/main.cpp              D3D12 版：只剩根签名 + PSO + 录制绘制
    vulkan/main.cpp             Vulkan 版：只剩 VkPipelineLayout + VkPipeline + 录制绘制
  resource_binding/          资源绑定测试（顶点缓冲 + 每帧常量 + 描述符）
    d3d12/main.cpp              D3D12 版：只管 PSO、命令列表、主循环
    d3d12/ShaderBinding.h/.cpp  D3D12 版：根签名、顶点/常量缓冲、CBV 描述符堆、Bind()
    vulkan/main.cpp             Vulkan 版：只管 VkPipeline、命令录制、主循环
    vulkan/ShaderBinding.h/.cpp Vulkan 版：set layout、pipeline layout、顶点/UBO、descriptor set、Bind()
shaders/
  triangle.hlsl        最小三角形的着色器，dxc 编两次（DXIL / SPIR-V）
  resource_binding.hlsl 资源绑定测试的着色器（VSInput + b0 + b1）
```

分界线是"建完还画不了东西"的部分：设备、交换链、RTV/Framebuffer、同步对象都进了 `common/<backend>/`，
每个 demo 只负责自己那一套 PSO 和每帧录什么命令。**没有做统一的抽象接口**（没有 IRenderDevice 那种虚基类），
两个底座各写各的，因为两个 API 的差异正是要学的东西，套一层接口就看不见了。

## 构建

生成器是 **Ninja**（单配置），不是 MSBuild。原因：`CMAKE_EXPORT_COMPILE_COMMANDS`
只有 Makefile / Ninja 生成器支持，而且单配置下同一个源文件在 `compile_commands.json`
里只有一条 Debug 条目，语言服务器不会误选成 Release 的编译选项。

```powershell
.\build.bat                 # 一键：找 VS、vcvars64、configure + build（Debug）
.\build.bat release         # Release
.\build.bat clean           # 清掉 out/ 再重建
```

手写命令（需要在 x64 Developer Command Prompt 里）：

```powershell
cmake --preset debug            # -> out/debug/
cmake --build --preset debug

cmake --preset release          # -> out/release/
cmake --build --preset release
```

产物（全部收在 `out/`，仓库根目录不堆构建目录）：

```
out/debug/bin/d3d12_min_triangle.exe              # Debug
out/debug/bin/vulkan_min_triangle.exe
out/debug/bin/d3d12_resource_binding.exe
out/debug/bin/vulkan_resource_binding.exe
out/release/bin/...                              # Release 同名
```

`out/debug/compile_commands.json` 就是给 clice / clangd 的。因为构建树不在它们默认找的
`<工程>/build/` 位置，Debug 构建时还会把它复制一份到仓库根目录（`compile_commands.json`），
编辑器打开工程即可直接命中；Release 不会覆盖根目录那份。

仓库里不保存 `.sln` / `.vcxproj`：它们本来也只是生成产物，已在 `.gitignore` 排除。
要单步调试就在 VS 里「打开文件夹」打开仓库根目录（读 `CMakePresets.json`），
**不要**去手改生成的项目属性 —— 要改就改 `CMakeLists.txt`。

运行：

```powershell
.\out\debug\bin\d3d12_min_triangle.exe
.\out\debug\bin\vulkan_min_triangle.exe
.\out\debug\bin\d3d12_resource_binding.exe
.\out\debug\bin\vulkan_resource_binding.exe
.\out\debug\bin\vulkan_min_triangle.exe --frames 120   # 渲染 120 帧后自动退出，方便脚本验证
```

ESC 或关闭窗口退出。

## 关键设计

**1. 一份 HLSL 两套产物**

CMake 里用 Vulkan SDK 自带的 `dxc.exe` 把 `shaders/triangle.hlsl` 编两次：

| 目标 | 命令 | 产物 |
| --- | --- | --- |
| D3D12 | `dxc -T vs_6_0 -E VSMain ...` | `triangle.vs.cso`（DXIL） |
| Vulkan | `dxc -T vs_6_0 -E VSMain -spirv -fspv-entrypoint-name=main ...` | `triangle.vs.spv`（SPIR-V） |

`-fspv-entrypoint-name=main` 很关键：DXC 默认把 HLSL 的入口名（`VSMain`）写进 SPIR-V，
而 Vulkan 创建管线时传的是 `"main"`，不改成 main 会直接报"找不到入口点"。

**2. 顶点不进缓冲区**

两个顶点着色器都只有一个 `SV_VertexID` 参数，顶点位置在着色器里查表。
好处：D3D12 的 `InputLayout` 为空、Vulkan 的 `VkPipelineVertexInputStateCreateInfo` 全零，
省掉顶点缓冲、上传堆、内存分配一大段样板，注意力能放在设备/管线上。

**3. 坐标系的 Y 方向**

HLSL 裁剪空间 Y 朝上，Vulkan 的 NDC Y 朝下。Vulkan 版用负高度视口（`viewport.height = -h`，
Vulkan 1.1+ 核心特性）翻一次，两个窗口的画面就完全一样了。

**4. 颜色空间**

Vulkan 交换链优先选 `B8G8R8A8_UNORM` 而不是 `_SRGB`。sRGB 交换链会对清屏色和着色器输出
再做一次编码，同一个 0.06 在屏幕上变成 ~0.25，会和 D3D12 的 UNORM 对不上。
要做正确色彩管理就把 `source/common/vulkan/VkContext.cpp` 里 `CreateSwapChain()` 的格式换成 `_SRGB` 版本，
`source/common/d3d12/D3D12Context.h` 的 `kBackBufferFormat` 一起换。

**5. 同步**

- D3D12：每帧一个 `ID3D12CommandAllocator`，fence + Win32 事件等 GPU（在 `D3D12Context` 里）。
- Vulkan：命令缓冲必须"每帧在飞一个"（提交后是 pending 状态，fence 通过前不能重置）；
  `imageAvailable` 信号量按帧分配，`renderFinished` 必须按**交换链图像**分配 ——
  呈现是异步的，信号量在呈现真正用完前不能复用，按帧分配会触发校验层报
  `VUID-vkQueueSubmit-pSignalSemaphores-00067`（在 `VkContext` 里）。

**6. 每帧的接口**

两个底座都是同一对方法，demo 只夹在中间录命令：

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 开始一帧 | `BeginFrame()` → 帧槽下标（等 fence + 重置分配器） | `BeginFrame()` → `Frame{frameIndex, imageIndex, cmd}`（等 fence + 取图像 + 重置命令缓冲） |
| 结束一帧 | `EndFrame(slot, cmdList)`（执行 + Present + 记 fence） | `EndFrame(frame)`（提交 + 呈现） |
| 销毁前 | `WaitForGpu()` | `WaitIdle()` |

## 资源绑定测试（resource_binding）

最小三角形故意绕开了"资源"：顶点在着色器里现算，常量一个也没有。这个 demo 把那部分补上，
用来对照两套 API 的**资源入口**到底怎么对应：

| 想干的事 | D3D12 | Vulkan |
| --- | --- | --- |
| 声明资源入口 | 根签名（`ID3D12RootSignature`） | pipeline layout（`VkPipelineLayout`）+ descriptor set layout |
| 每帧变的小数据（offset/scale，16 字节） | 根常量 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`，`SetGraphicsRoot32BitConstants(0, 4, ...)` | push constant，`vkCmdPushConstants(...)` |
| 常规常量缓冲（tint） | 描述符表 + 描述符堆里的一个 CBV，`SetGraphicsRootDescriptorTable(1, ...)` | descriptor set，`binding = 1` 的 `UNIFORM_BUFFER`，`vkCmdBindDescriptorSets(...)` |
| 顶点数据 | `IASetVertexBuffers` + PSO 里的 `D3D12_INPUT_ELEMENT_DESC` | `vkCmdBindVertexBuffers` + `VkVertexInputBinding/AttributeDescription` |
| CPU 写、GPU 读 | `D3D12_HEAP_TYPE_UPLOAD` + `Map` 持久映射 | `HOST_VISIBLE | HOST_COHERENT` + `vkMapMemory` 持久映射 |

几个容易踩的点，代码里都留了注释：

- `register(b1)` 会被 dxc 直接映射成 SPIR-V 的 `binding = 1`，所以 Vulkan 侧的 descriptor 用 binding 1 就对上，
  不用 `-fvk-bind-register`。
- push constant 是 Vulkan 独有概念，着色器里靠构建宏 `SPIRV_PUSH_CONSTANTS` 分支：
  编 SPIR-V 那趟加 `-DSPIRV_PUSH_CONSTANTS=1`，把常量块标成 `[[vk::push_constant]]`；DXIL 那趟不加。
- D3D12 想用描述符表，根参数类型必须是 `DESCRIPTOR_TABLE` + `DESCRIPTOR_RANGE`
  （写成 `TYPE_CBV` 就只能配 `SetGraphicsRootConstantBufferView`，没法用表）；
  而且描述符堆必须带 `D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE`，否则绑了也读不到。
- Vulkan 的 uniform buffer 要 `vkGetBufferMemoryRequirements` 再 `FindMemoryType` 挑内存类型，
  不能凭空指定。
- 三角形本来会铺满窗口，这里靠常量里的 `scale`（约 0.38，带轻微呼吸）缩成一小块，
  再用 `offset` 让它缓慢漂移 —— **画面在动就说明常量每帧真的被读到了**，
  顶点颜色则来自顶点缓冲。这两点是这个 demo 想验证的东西。

## 依赖

全部放在本地 `ThirdParty/`，configure 不联网。

| 库 | 用途 | 形式 |
| --- | --- | --- |
| GLFW 3.5.1 | 窗口 + Win32 消息循环 + `glfwCreateWindowSurface` | 官方预编译二进制：`glfw3.dll` + `glfw3dll.lib` + 头文件 |
| volk 1.4.363 | Vulkan 函数指针加载器 | 源码 `volk.c`/`volk.h`，编成静态库 |
| DirectXMath | 数学（本例还没用到） | Windows SDK 自带 |

GLFW 为什么用 DLL 而不是静态库：官方只提供一种 CRT 配置（`/MD`）的二进制，
Debug 配置用 `/MDd` 去链静态版会报 `LNK4098`（MSVCRT 冲突）；
换成 DLL 后两份 CRT 各自独立，两次构建都干净。CMake 里用 `copy_glfw_dll()` 在每次构建后
把 dll 复制到 exe 旁边。

D3D12 侧只链接系统库 `d3d12.lib` / `dxgi.lib`，没有用 `d3dx12.h` 之类的 helper，
每个结构体字段都写全，方便看清哪些字段是必填的。

## 已知现象

- **AMD + 校验层**：`vkCreateSwapchainKHR` 偶尔报一条
  `pCreateInfo->flags has VkSwapchainCreateFlagBitsKHR values (MUTABLE_FORMAT)`，
  实测传入的 `flags` 为 0，是误报，不影响运行。
- **窗口固定 1280×720**：为了省掉 Vulkan 交换链重建（几十行样板），暂时不可缩放。
  要加缩放支持，需要处理 `VK_ERROR_OUT_OF_DATE_KHR` 并重建 swapchain / imageView / framebuffer / renderPass 关联。
