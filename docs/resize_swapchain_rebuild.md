# `resize_swapchain_rebuild` — 调整窗口尺寸，只重建真正依赖新尺寸的资源

你将看到：`depth_test` 的旋转彩色立方体，现在位于一个**可调整大小**的窗口中。调整窗口大小（或运行脚本化的 `--resize-test`）时，立方体在每种尺寸下都保持居中且不变形：swap-chain 后台缓冲、RTV、深度缓冲/DSV、viewport、scissor 和投影宽高比都跟随新的客户区尺寸，而 PSO、root signature、顶点/索引缓冲和着色器只创建一次，永不重建。
目标：`d3d12_resize_swapchain_rebuild`、`vulkan_resize_swapchain_rebuild`（Vulkan 目标目前是占位符，等待 Vulkan 实现落地）—— HLSL：`shaders/depth_test.hlsl`（原样复用，不复制）—— 源码：`source/resize_swapchain_rebuild/d3d12/`，`source/resize_swapchain_rebuild/vulkan/`（待实现），共享 resize 钩子位于 `source/common/`。

> **状态：** D3D12 已实现并验证；Vulkan 侧仍是占位目标。
> [Vulkan 对比](#vulkan-comparison-pending-vulkan-implementation) 是根据约定写的，明确**尚未验证** —— Vulkan 侧落地时必须重新核对并修正。

## 概览

之前每个 demo 都只为固定的 1280x720 窗口创建一次 swap chain、渲染目标和深度缓冲。一旦用户拖拽窗口边框、最大化、最小化再还原，或把窗口移到不同 DPI 的显示器，这一点就不再成立。窗口客户区变了；swap chain 后台缓冲仍是旧的像素尺寸；RTV 仍指向那些旧后台缓冲；深度缓冲和 DSV 仍是旧的 extent；viewport、scissor 和投影仍描述旧的宽高比。

本 demo 要回答的问题是：**窗口尺寸变化时，哪些部分必须重建，哪些不能重建？**

答案不是“重建所有东西”，而是一份简短、明确的清单：

- **与尺寸相关的 GPU 资源必须重建：** swap-chain 后台缓冲（通过 `ResizeBuffers`）、它们的 RTV、深度缓冲及其 DSV，以及每帧动态状态中的 viewport、scissor 和投影宽高比。
- **与尺寸无关的对象必须保留：** PSO（`m_pipelineState`）、root signature（`m_rootSignature`）、立方体顶点/索引缓冲（`m_vertexBuffer` / `m_indexBuffer`）、着色器（`depth_test.vs.cso` / `depth_test.ps.cso`）以及每个 slot 的命令分配器。它们都不编码像素尺寸。

后半部分正是初学者容易做错的地方：每次 resize 都重建与尺寸无关的对象（尤其是图形 PSO）是常见的性能事故。PSO 在启动时编译一次，`ResizeBuffers` 之后继续工作；只重建真正拥有像素的对象。

场景特意使用 `depth_test` 立方体 —— 本课讲的是重建生命周期，而不是新渲染特性。`shaders/depth_test.hlsl` 通过 `CMakeLists.txt` 中的 `REUSE_SHADER_SET depth_test` 原样复用。

## 你将看到什么

启动 D3D12 可执行文件：

```powershell
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe
```

一个可调整大小的 1280x720 窗口打开，背景、相机和旋转彩色立方体都与 `depth_test` 相同。拖拽窗口边框时，按住鼠标期间最后一帧已呈现画面被拉伸（拖拽过程中不重建 swap chain）；松开边框后，下一帧按新尺寸渲染，立方体居中且不拉伸。最大化、还原以及最小化/还原也都会以正确尺寸的帧结束。

自动化脚本 `--resize-test` 在不碰鼠标的情况下依次经过四个尺寸，每个 10 帧：

```text
初始 1280x720 -> 960x540 -> 1600x900 -> 1280x720
```

每个阶段在第 10 帧于 `Present` 之前捕获后台缓冲，验证捕获图像的尺寸等于请求尺寸并与 `context.Width()/Height()` 一致，检查画面非空（self-test：与角落清屏色的通道差之和 > 24 的像素），并写出 PPM 文件。日志证明尺寸确实发生了变化，例如：

```text
[resize-test] script: 1280x720 x10 frames -> resize 960x540 -> x10 -> resize 1600x900 -> x10 -> resize 1280x720 -> x10 -> exit
[resize-test] stage 1/4 1280x720: back buffer actual 1280x720, viewport 1280x720, self-test PASS: 167745 pixels differ from clear color
[resize-test] scripted resize (same Resize() path as WM_SIZE/WM_EXITSIZEMOVE): -> 960x540
[resize] back buffers now 960x540, viewport 960x540 (RTV heap recreated, 2 buffers)
[resize] depth target rebuilt: 960x540 D32_FLOAT + DSV (keep depth in DEPTH_WRITE; clear to 1.0 every frame)
[resize] viewport/scissor updated to 960x540, depth target 960x540 recreated; PSO, root signature and vertex/index buffers kept (size-independent)
[resize-test] stage 2/4 960x540: back buffer actual 960x540, viewport 960x540, self-test PASS: 93483 pixels differ from clear color
...
[resize-test] finished: 4 sizes x 10 frames verified, result=PASS
[INFO] Rendered 40 frames in total
```

场景本身从不变化：`world = Multiply(RotateY(angle), RotateX(angle * 0.6f))`，相同的 `LookAt({2.6f, 2.0f, 3.4f}, ...)`，相同的 `Perspective(0.9f, aspect, 0.1f, 100.0f)` —— 只是 `aspect = width / height` 每帧都从**当前**后台缓冲尺寸计算。三个脚本尺寸恰好都是 16:9，所以自动化运行中立方体比例不变；手动拖拽到非 16:9 宽高比时，投影跟随窗口，立方体仍保持方形像素比例而不拉伸。

## 重建清单

这是本 demo 的核心表格。“必须重建”指对象拥有像素存储或编码旧 extent；“保留”指它与尺寸无关并在 `ResizeBuffers` 后继续存活。

| 部分 | 与尺寸相关？ | resize 时 | 本 demo 的 D3D12 调用 | 原因 |
| --- | --- | --- | --- | --- |
| Swap-chain 后台缓冲 | **必须重建** | 重建 | `WaitForGpu()` → 释放旧引用 → `m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)` → 对 `i = 0..kFramesInFlight-1` 执行 `GetBuffer(i, ...)` | 后台缓冲是被呈现的像素表面。`ResizeBuffers` 按新的 `width`/`height` 分配新缓冲；保留旧缓冲会呈现陈旧尺寸的图像。 |
| RTV 描述符堆 + RTV | **必须重建** | 重建 | `m_rtvHeap.Reset()`、`CreateDescriptorHeap`（`D3D12_DESCRIPTOR_HEAP_TYPE_RTV`，`NumDescriptors = kFramesInFlight`）、`GetDescriptorHandleIncrementSize`、`CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, RTV(i))` | RTV 是指向特定后台缓冲资源与视图的描述符。释放后台缓冲会使旧 RTV 失效；获取新缓冲后重建堆和描述符。 |
| 深度缓冲（`D32_FLOAT`） | **必须重建** | 重建 | 在 `ResizeSwapchainResources::RebuildDepthTarget` 中：`m_dsvHeap.Reset()`、`m_depthBuffer.Reset()`、带 `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL` 和 `D3D12_RESOURCE_STATE_DEPTH_WRITE` 的 `CreateCommittedResource`、`D3D12_CLEAR_VALUE` 深度 `1.0f` | 纹理的 `Width`/`Height` 在创建时固定。1280x720 深度缓冲不能作为 960x540 RTV 的深度目标；调试层会报告不匹配。 |
| DSV 堆 + DSV | **必须重建** | 重建 | `CreateDescriptorHeap`（`D3D12_DESCRIPTOR_HEAP_TYPE_DSV`，`NumDescriptors = 1`）、`CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, DsvHandle())`（`D3D12_DSV_DIMENSION_TEXTURE2D`） | DSV 描述符引用旧深度纹理；堆和描述符要与深度缓冲一起替换。 |
| Viewport | **必须重建** | 每帧 | `RSSetViewports(1, &viewport)`，`D3D12_VIEWPORT{0, 0, (float)width, (float)height, 0, 1}`，`width = context.Width()`、`height = context.Height()` | Viewport 是命令列表动态状态。缩小窗口后若仍停留在 1280x720，会超出渲染目标并触发调试层验证；放大后场景只会占据一角。 |
| Scissor 矩形 | **必须重建** | 每帧 | `RSSetScissorRects(1, &scissor)`，`D3D12_RECT{0, 0, (LONG)width, (LONG)height}` | 与 viewport 相同：它是按当前渲染目标尺寸设置的动态状态。 |
| 投影宽高比 | **必须重建** | 每帧 | `const float aspect = (float)width / (float)height; common::Perspective(0.9f, aspect, 0.1f, 100.0f)` | Viewport 以像素度量，因此投影必须使用新 width/height 才能保持立方体像素比例。三个脚本尺寸都是 16:9（所以旧 16:9 宽高比在那里碰巧看起来正确），但任何其他宽高比的手动 resize 若不更新会拉伸立方体。宽高比每帧从 `context.Width()/Height()` 获取。 |
| **PSO**（`m_pipelineState`） | **保留** | **不重建** | 在 `ResizeSwapchainResources::CreatePipelineState` 中由 `CreateGraphicsPipelineState` 创建一次；日志：`PSO created once from depth_test shaders (...); it has no size dependency and is reused across ResizeBuffers` | 图形 PSO 捕获着色器字节码、输入布局、光栅化/深度/混合状态、采样数和 RTV/DSV **格式** —— 而不是像素尺寸。Viewport/scissor 是动态状态；`mvp` 是每帧 root constant。每个拖拽帧重建 PSO 既昂贵又无意义。 |
| **Root signature**（`m_rootSignature`） | **保留** | **不重建** | 由 `D3D12SerializeRootSignature` + `CreateRootSignature` 创建一次：一个 `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`（`b0`，`Num32BitValues = 16`，`D3D12_SHADER_VISIBILITY_VERTEX`，`D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`） | Root signature 描述绑定布局，而不是资源尺寸。每帧用 `SetGraphicsRootSignature` 绑定。 |
| **顶点 + 索引缓冲** | **保留** | **不重建** | 在 `CreateBuffers` 中创建一次的 upload-heap `CreateCommittedResource` 缓冲；视图 `CubeVertexBufferView()` / `CubeIndexBufferView()`；每帧通过 `IASetVertexBuffers` 和 `IASetIndexBuffer` 绑定 | 立方体几何是 8 个 `VertexPC` 顶点（各 24 字节）和 36 个 `uint16` 索引。坐标位于模型空间；resize 改变投影，不改变网格。 |
| **着色器**（`depth_test.vs.cso` / `.ps.cso`） | **保留** | **不重建** | 在 `CreatePipelineState` 中只加载一次 `common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso")` / `".ps.cso"`；运行时不编译着色器 | 着色器字节码没有窗口尺寸常量。HLSL 通过 CMake 的 `REUSE_SHADER_SET depth_test` 与 `depth_test` 共享；本 demo 下不存在 `depth_test.hlsl` 副本。 |
| **命令列表 / 分配器** | **保留** | **不重建** | `m_cmdList` 由 `CreateCommandList(..., m_context->AllocatorOf(0), ...)` 创建一次；`BeginRecording(slot)` 每帧调用 `Reset(m_context->AllocatorOf(slot), nullptr)` | 命令内存由 API 按需分配，不按像素数量；旧分配器在 `WaitForGpu()` 之后复用。 |
| 捕获回读资源 | **失效** | 丢弃并按需重建 | `Context::Resize` 重置 `m_captureCmdList`、`m_captureAllocator`、`m_captureReadback`，清空 `m_capturedRgba`、`m_captureFootprint`、`m_captureTotalBytes`、`m_captureWidth`、`m_captureHeight`、`m_hasCapture`、`m_captureRequested` | 回读缓冲/footprint 是按旧后台缓冲尺寸计算的。丢弃它使下一次 `CaptureBackBuffer` 为新尺寸分配，而不是读取错误尺寸的图像。 |

**为什么“不重建什么”比“重建什么”更重要。** 必须重建的清单很小且便宜：一次 `ResizeBuffers`、几个描述符视图、一张深度纹理。图形 PSO 才是昂贵对象；它编译着色器并验证完整的管线状态。天真的“resize 就重建整个渲染器”实现会在每次 `WM_SIZE` 时调用 `CreateGraphicsPipelineState`，导致拖拽卡死并可能泄漏状态。因为本 demo 让 PSO、root signature、顶点/索引缓冲和着色器跨 resize 存活，日志只打印一次 PSO 创建消息（在第一帧之前），尺寸切换后不再出现。

### `Context::Resize` 内的 D3D12 resize 顺序

`d3d12::Context::Resize(UINT width, UINT height)` 是共享的 context 层路径：

1. `width == 0 || height == 0` → 记录 `[resize] zero-size request %ux%u (minimized) -> skip swap chain rebuild; keeping %ux%u`，返回 `false`。不释放也不调整任何东西。
2. `width == m_width && height == m_height` → 记录 `[resize] request %ux%u equals current size -> nothing to rebuild`，返回 `false`。
3. `WaitForGpu()` —— 让 GPU 空闲并等待所有在途命令列表/围栏。
4. 丢弃捕获资源（见上表）。
5. `m_rtvHeap.Reset()`；重置每个 `m_backBuffers[i]` —— 在 `ResizeBuffers` 之前必须清除对旧后台缓冲的所有引用。
6. `const HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)`。
   - `BufferCount = 0`：保持 `kFramesInFlight`（2）个缓冲。
   - `DXGI_FORMAT_UNKNOWN`：保持现有格式（`Context::kBackBufferFormat`）。
   - `Flags = 0`：保持 swap chain 的创建标志（无）；传入不匹配 swap chain 创建的标志会失败。
   - 若 `FAILED(hr)`：记录 `[resize] IDXGISwapChain::ResizeBuffers(0, %u, %u, UNKNOWN, 0) failed: 0x%08X` 并调用 `HR(hr)`，使失败抛给 `DemoRunner` 并转为非零退出 —— 绝不忽略。
7. 更新 `m_width = width; m_height = height`。
8. 重建 RTV 堆与描述符：`CreateDescriptorHeap`（`D3D12_DESCRIPTOR_HEAP_TYPE_RTV`，`NumDescriptors = common::kFramesInFlight`）、`GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)`、`GetBuffer(i, ...)`、`CreateRenderTargetView`。
9. 记录 `[resize] back buffers now %ux%u, viewport %ux%u (RTV heap recreated, %u buffers)` 并返回 `true`。

随后 `ResizeSwapchainDemo::Resize` 调用 `m_resources.RebuildDepthTarget(context.Device(), context.Width(), context.Height())` 重建深度缓冲 + DSV，检查 `context.Width()/Height()` 等于请求尺寸（不匹配会记录 `[resize] size mismatch after rebuild...` 并把测试标记为失败），并记录
`[resize] viewport/scissor updated to %ux%u, depth target %ux%u recreated; PSO, root signature and vertex/index buffers kept (size-independent)`。

新深度缓冲以 `D3D12_RESOURCE_STATE_DEPTH_WRITE` 创建，每帧由 `ClearDepthStencilView` 清为 `1.0f`；因为它在整个生命周期停留在 `DEPTH_WRITE`，每帧命令列表不需要深度状态转换。

## 生命周期

### 正常 resize 路径：Window 子类 → DemoRunner → `Resize`

只有本 demo 选择可调整大小的窗口：`ResizeSwapchainDemo` 声明
`static constexpr bool kResizableWindow = true;`。`DemoRunner` 用 `requires` 检查检测它，
并调用 `Window::Create(..., /*resizable=*/true)`。其他所有 demo 保持旧的固定尺寸窗口，永远收不到 resize 消息。

`Window::Create` 设置 `glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API)` 和
`glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE)`。当 `resizable` 为 true 时：

1. 用 `glfwGetWin32Window(m_window)` 获取原生 `HWND`。
2. 注册 `WindowRegistry()[hwnd] = this`（保存在 `Window.cpp` 中的 HWND → `Window*` 映射）。
3. 子类化 GLFW 窗口过程：
   `m_prevWndProc = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, &Window::SubclassProc)`。
   `Window::SubclassProc` 查找 `Window*`，调用 `HandleNativeMessage(msg, wParam, lParam)`，
   然后通过 `CallWindowProcW(m_prevWndProc, hwnd, msg, wParam, lParam)` 链接到原过程。
   析构函数在 `glfwDestroyWindow` 之前恢复 `m_prevWndProc` 并擦除映射项。

`HandleNativeMessage` 实现三消息生命周期：

| Win32 消息 | `Window` 的行为 | 原因 |
| --- | --- | --- |
| `WM_ENTERSIZEMOVE` | `m_inSizeMove = true` | 用户抓住了边框或标题栏。从此刻到释放，模态移动/调整循环持续发送 `WM_SIZE`；每次重建都会卡住拖拽。 |
| `m_inSizeMove` 为 true 时的 `WM_SIZE` | 只把 `LOWORD(lParam)` / `HIWORD(lParam)` 读入 `m_pendingWidth` / `m_pendingHeight`；**不提交** | 记住最新尺寸；Windows 拉伸最后一帧已呈现画面时继续渲染旧 swap chain。 |
| `WM_EXITSIZEMOVE` | `m_inSizeMove = false; CommitPendingSize();` | 鼠标松开。把最后一个待处理尺寸**提交一次**。`CommitPendingSize` 在 pending `<= 0` 时跳过，否则设置 `m_resizeRequestWidth/Height`、`m_hasResizeRequest = true`，更新 `m_width/m_height`，并记录 `[window] resize committed: %dx%d -> pending swap chain rebuild`。 |
| 非拖拽时的 `WM_SIZE`（最大化、还原、程序化 `SetWindowPos`） | 记录待处理尺寸并立即调用 `CommitPendingSize()` | 这些操作没有 `WM_ENTERSIZEMOVE`/`WM_EXITSIZEMOVE` 对；否则最大化/还原永远不会重建。 |
| `wParam == SIZE_MINIMIZED` 的 `WM_SIZE` | 设置 `m_pendingWidth = 0; m_pendingHeight = 0;`，记录一次 `[window] WM_SIZE SIZE_MINIMIZED -> keep current swap chain, defer resize`，然后 break 不提交 | 最小化窗口报告 0x0 客户区。用 0 调用 `ResizeBuffers` 无效；最后一个有效后台缓冲保持绑定且不被触碰。窗口还原时，带还原尺寸的正常 `WM_SIZE` 到达并提交重建。 |

在主循环中，`DemoRunner` 调用 `window.PollEvents()`，然后每帧恰好一次地排空已提交请求：

```cpp
int resizeWidth = 0;
int resizeHeight = 0;
while (window.ConsumeResizeRequest(resizeWidth, resizeHeight)) {
    demo.Resize(context, resizeWidth, resizeHeight);
}
```

`ConsumeResizeRequest` 对每个已提交尺寸返回一次 `true` 并清除 `m_hasResizeRequest`。
`demo.Resize(context, width, height)` 是 `--resize-test` 使用的**同一个**入口；脚本从不绕过重建路径。

### 零尺寸请求有三重保护

最小化窗口绝不能以 0 宽或 0 高到达 `ResizeBuffers`。保护是分层的：

1. `Window::HandleNativeMessage` 把 `SIZE_MINIMIZED` 视为“记录 0、打日志、不提交”。
2. `ResizeSwapchainDemo::Resize(context, width, height)` 检查 `width <= 0 || height <= 0`，保存
   `m_pendingWidth`/`m_pendingHeight`，记录
   `[resize] request %dx%d (minimized/zero size): deferred, keeping swap chain %ux%u and depth %ux%u`
   并在不触碰任何东西的情况下返回。
3. `d3d12::Context::Resize(width, height)` 独立检查 `width == 0 || height == 0`，记录 `[resize] zero-size request ...` 消息后返回 `false`。

之后有效尺寸到达（还原）时，正常路径提交它并重建一次。

### 为什么 `WaitForGpu()` 必须在释放任何东西之前

有两帧在途（`common::kFramesInFlight = 2`）。CPU 处理第 N 帧的 `WM_SIZE` 时，GPU 可能仍在执行第 N-1 帧的命令列表。该命令列表仍引用旧后台缓冲、旧 RTV 和旧深度缓冲/DSV。如果 CPU 在那一刻重置 RTV 堆或释放后台缓冲的最后一个引用：

- `IDXGISwapChain::ResizeBuffers` 以 `DXGI_ERROR_INVALID_CALL` 失败（“existing references to the swap chain's buffers”），因为 DXGI 要求所有后台缓冲引用都已释放；
- 即使没有失败，在途命令列表也会使用已释放资源（释放后使用、设备移除或画面错乱）。

`Context::Resize` 先调用 `WaitForGpu()`。只有等所有命令列表都完成后，它才释放 RTV 堆和后台缓冲并调用 `ResizeBuffers`。demo 在 `context.Resize()` 返回**之后**才在 `RebuildDepthTarget` 中释放旧深度缓冲和 DSV，因此同样的 GPU 空闲保证也覆盖深度资源。

### 为什么只改 viewport 是错的

Viewport 是跟随新尺寸的部分之一，但它不是像素存储。如果只以新尺寸调用 `RSSetViewports`/`RSSetScissorRects`，而让 swap chain 和深度缓冲停在 1280x720：

- 后台缓冲仍是 1280x720，`Present` 会把旧图像缩放到调整后的窗口 —— 模糊或拉伸；
- RTV 尺寸（1280x720）不再匹配新 viewport/scissor（或深度缓冲），调试层会报告 viewport/scissor 或深度范围的验证错误；
- 深度缓冲仍是 1280x720 的深度分辨率，深度测试与新颜色目标不匹配。

真正重新分配后台缓冲像素存储的是 `ResizeBuffers`；viewport、RTV、深度缓冲/DSV 和投影都围绕这份新存储重建。

### `--resize-test` 状态机

`AppCommon` 识别 `--resize-test` 和 `--resize-out-dir <dir>`（也支持 `--resize-out-dir=<dir>`）。
在 `DemoRunner` 中，`demo.Init(context)` 之后由 `requires` 钩子调用
`demo.ConfigureResizeTest(options.resizeTest, options.resizeOutDir, options.screenshotPath)`。
每次 `DrawFrame` 后，`demo.IsFinished()` 可以提前结束循环；退出时 `demo.ExitOk()` 可以让进程退出码非零。

在 `ResizeSwapchainDemo.h` 中：

- `kResizeTestStageCount = 4`、`kResizeTestFramesPerStage = 10`、
  `kResizeTestSizes = {{1280, 720}, {960, 540}, {1600, 900}, {1280, 720}}`。
- `StepResizeTest` 递增 `m_frameInStage`；每个阶段的第 10 帧，它在 `RenderFrame` **之前**调用
  `context.RequestCapture()`，使 `Context::EndFrame` 在命令列表执行完、`Present` 之前读取后台缓冲。随后调用
  `context.CancelCaptureRequest()`（一次性捕获）并运行 `VerifyStage` + `AdvanceStage`。
- `VerifyStage` 调用 `context.CaptureBackBuffer(rgba, capturedW, capturedH)`，要求捕获的
  宽/高同时等于期望脚本尺寸和 `context.Width()/Height()`，并调用
  `CountNonBackgroundPixels`（与 `DemoRunner` self-test 相同的 `dr + dg + db > 24` 标准）要求 `differing > 0`。它记录
  `[resize-test] stage %d/%d %dx%d: back buffer actual %ux%u, viewport %ux%u, self-test PASS: %zu pixels differ from clear color`
  并写出 `resize_<W>x<H>.ppm`。
- `AdvanceStage` 对下一个尺寸调用同一个 `Resize(context, targetWidth, targetHeight)`；第四个阶段之后设置
  `m_resizeTestDone = true` 并记录
  `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS`（或 `FAIL`）。
- `IsFinished()` 返回 `m_resizeTestEnabled && m_resizeTestDone`；`ExitOk()` 返回
  `!m_resizeTestFailed`。
- PPM 目标目录：给了 `--resize-out-dir` 就用它；否则如果给了 `--screenshot` 就用其父目录；否则当前工作目录。文件名为
  `resize_<W>x<H>.ppm`（`P6\n<W> <H>\n255\n` 头，RGB 字节由捕获的 RGBA 转换）。

## Vulkan 对比（等待 Vulkan 实现）

> **PENDING —— Vulkan 侧落地后需要重新验证。本节尚未验证任何内容。** D3D12 侧已实现并测试；Vulkan 可执行文件目前是生成的占位符（`vulkan_resize_swapchain_rebuild`）。下文是 Vulkan 实现的约定，而不是运行中 Vulkan demo 的报告。真实 Vulkan 源码与测试存在后，必须修正这里的 API 细节和数字。

共享部分已经是后端无关的，Vulkan demo 直接接入：

- `Window::Create(..., resizable=true)` 完全按上文处理 `WM_ENTERSIZEMOVE` / `WM_SIZE` /
  `WM_EXITSIZEMOVE` / `SIZE_MINIMIZED`，并暴露 `ConsumeResizeRequest`。
- `AppOptions::resizeTest` / `resizeOutDir` 解析 `--resize-test` / `--resize-out-dir`。
- `DemoRunner` 看到 `static constexpr bool kResizableWindow = true`，调用
  `ConfigureResizeTest(options.resizeTest, options.resizeOutDir, options.screenshotPath)`，并在
  `PollEvents()` 之后把 `window.ConsumeResizeRequest(w, h)` 排入 `demo.Resize(context, w, h)`。
- `demo.IsFinished()` 结束脚本化测试；`demo.ExitOk()` 决定退出码。

Vulkan 的 `Resize(context, width, height)` 必须按同样的“只重建拥有像素的对象”规则执行：

1. 零尺寸 / 同尺寸请求：提前返回，不触碰 swap chain。
2. 等待 GPU 空闲（`vkDeviceWaitIdle`，或等待所有在途围栏），使没有命令缓冲或呈现操作仍引用旧 swap-chain 图像。
3. 销毁尺寸相关对象：每图像 `VkFramebuffer`、swap-chain `VkImageView`、深度 `VkImage`/`VkImageView`（及其内存），以及任何固化了尺寸的对象。
4. 用新 extent（`VkExtent2D{width, height}`）和 surface 能力通过 `vkCreateSwapchainKHR` 创建新 swap chain；排空/退役旧 `VkSwapchainKHR`。
5. 用 `vkGetSwapchainImagesKHR` 获取新图像，创建新 `VkImageView`，重建深度图像/视图和 framebuffer（以及 render pass，如果其附件尺寸语义依赖 extent；使用 dynamic rendering 时没有 render-pass 对象需要重建）。
6. 以新 extent 重新设置 viewport/scissor，并从新宽/高计算投影宽高比。
7. 保留尺寸无关对象：图形管线（`VkPipeline`）、管线布局、描述符集布局/集、`depth_test` 着色器模块（`depth_test.vs.spv` / `depth_test.ps.spv`，`REUSE_SHADER_SET depth_test`）、顶点/索引 `VkBuffer` 和立方体数据。

### 为什么 Vulkan render pass 可能依赖尺寸，而 D3D12 PSO 不依赖

在 D3D12 上，图形 PSO（`m_pipelineState`）只保存着色器字节码、输入布局、光栅化器、深度/混合状态、采样数和 RTV/DSV **格式**。渲染目标和深度纹理、它们的 RTV/DSV 以及 viewport/scissor 是独立对象或命令列表动态状态，因此同一个 PSO 原样跨 `ResizeBuffers` 存活 —— 这就是 D3D12 侧保留 PSO、只重建尺寸绑定资源的原因。

在 Vulkan 上，`VkPipeline` 和 `VkPipelineLayout` 同样与尺寸无关，但经典 `VkRenderPass` + `VkFramebuffer` 对不纯粹是格式/状态对象：`VkFramebuffer` 把 render pass 与特定 extent 的具体 `VkImageView` 组合在一起，而 `VkRenderPass` 编码附件格式、采样数、load/store 操作和布局以及 subpass 依赖；如果实现使用的 render pass 的附件尺寸语义、依赖渲染区域的反馈布局或附件重建逻辑依赖旧 extent，那么该 render pass 和所有 framebuffer 都必须按新 extent 重建。使用 `VK_KHR_dynamic_rendering` 可以把 `VkRenderPass`/`VkFramebuffer` 对象从 resize 等式中移除（管线保留，附件视图和渲染区域在绘制时提供），这更接近 D3D12 模型。**本段属于待定约定，Vulkan 真实实现落地时必须核对。**

### D3D12 ↔ Vulkan 映射（约定 —— 待验证）

| 步骤 | D3D12（已验证） | Vulkan（约定，待验证） |
| --- | --- | --- |
| Resize 触发 | Win32 子类 `WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` → `ConsumeResizeRequest` → `demo.Resize` | 相同的共享 `Window`/`DemoRunner` 钩子；`GLFW_RESIZABLE` 窗口 surface 必须用 `VK_KHR_surface` + `VK_KHR_win32_surface` 创建；framebuffer 尺寸变化经同一共享 `ConsumeResizeRequest` 到达 |
| 等待 GPU | `WaitForGpu()`（围栏等待所有在途命令列表） | `vkDeviceWaitIdle(device)` 或等待所有在途 `VkFence` / 提交到空闲队列 |
| Swap-chain 像素存储 | `IDXGISwapChain::ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)` | 以 `VkSwapchainCreateInfoKHR.imageExtent = {width, height}` 调用 `vkCreateSwapchainKHR`（在 `vkDeviceWaitIdle` 之后）；新 swap chain 创建完成且不再从旧 swap chain 获取图像后退役/销毁旧 swap chain |
| 后台缓冲视图 | 在重建的 RTV 堆上 `GetBuffer(i, ...)` + `CreateRenderTargetView` | `vkGetSwapchainImagesKHR` + 为每张图像 `vkCreateImageView`（2D、`VK_IMAGE_ASPECT_COLOR_BIT`、swap-chain 格式） |
| 深度缓冲 | 按新宽/高重建 `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL` 的 `D32_FLOAT` 纹理；重建 DSV 堆/描述符 | 重建 `VkImage`（深度格式、`VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、新 `VkExtent2D`）+ 分配/绑定内存 + `vkCreateImageView`；按 render pass 要求转换到深度附件布局 |
| 每帧绑定的渲染目标 | 无 framebuffer 对象；每帧 `OMSetRenderTargets(1, &rtv, FALSE, &dsv)` | 每个 swap-chain 图像一个 `VkFramebuffer`，引用新颜色 `VkImageView` 和深度 `VkImageView`；新视图创建后重建所有 framebuffer |
| Render pass / 管线状态 | PSO（`CreateGraphicsPipelineState`）与尺寸无关并保留 | `VkPipeline` 和 `VkPipelineLayout` 与尺寸无关并保留；`VkRenderPass` 可能内嵌附件尺寸语义 —— 仅在现有 render pass 依赖旧 extent 时重建（或使用 `VK_KHR_dynamic_rendering` 使 render pass 无需重建） |
| Viewport / scissor / 投影 | 从 `context.Width()/Height()` 调用 `RSSetViewports` / `RSSetScissorRects`；`Perspective(0.9f, width / height, ...)` | 每帧从新 `VkExtent2D` 调用 `vkCmdSetViewport` / `vkCmdSetScissor`；相同的投影宽高比公式 |
| 尺寸无关几何与着色器 | 保留立方体 VB/IB 和 root signature；`depth_test.vs.cso` / `depth_test.ps.cso` 只加载一次 | 保留立方体 `VkBuffer`（顶点/索引）和描述符集；由共享 HLSL 创建一次 `depth_test.vs.spv` / `depth_test.ps.spv` |
| Out-of-date 处理 | `ResizeBuffers` 失败返回 `HRESULT`（例如仍有后台缓冲引用时 `DXGI_ERROR_INVALID_CALL`）；`Present` 可返回设备移除/重置错误；本 demo 用 `HR(hr)` 检查 `ResizeBuffers` 失败并抛出 | 检查 `vkAcquireNextImageKHR` 和 `vkQueuePresentKHR` 的 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` 并重建 swap chain；若 extent 变化则在 suboptimal 时重建 |
| 用于 self-test 的后台缓冲捕获 | `Context::CaptureBackBuffer`：把后台缓冲屏障到 `COPY_SOURCE`，`CopyTextureRegion` 到回读缓冲，映射；footprint 按每次捕获设定 | 把 swap-chain 图像拷贝到 host-visible staging `VkBuffer`（`vkCmdCopyImageToBuffer`，要求 swap-chain 图像带 `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`），或先渲染到可拷贝的离屏图像；检查 `VkContext.cpp` 中的 swap-chain 图像 usage 标志 —— 若缺少 `VK_IMAGE_USAGE_TRANSFER_DST_BIT`，不要假设 resolve/拷贝到 swap-chain 图像可行；任何 `VkContext` 改动需与经理协调 |
| 脚本化 `--resize-test` | 4 阶段 x 10 帧：`{1280x720, 960x540, 1600x900, 1280x720}`；第 10 帧一次性捕获；PPM `resize_<W>x<H>.ppm` | 相同四个尺寸和每阶段 10 帧；阶段间调用同一个 `Resize()` 方法；验证后台缓冲尺寸和非背景像素；日志 `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |

功能门禁（`scripts/verify.ps1`）在窗口 resize 过程中不做逐像素跨后端比较：它对每个可用目标运行 `--resize-test`，要求退出码 0、零 `[ERROR]` 行且每个目标至少三条 resize 记录。在 Vulkan 目标实现之前，Vulkan 占位符无法满足该检查。

## 代码地图 + 运行与验证

### 代码地图

| 文件 | 作用 |
| --- | --- |
| `source/common/Window.h`、`source/common/Window.cpp` | `Window::Create(..., bool resizable=false)`；GLFW `HWND` 的 Win32 子类（`WindowRegistry`、`SubclassProc`、`HandleNativeMessage`）；`WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` / `SIZE_MINIMIZED`；`CommitPendingSize`、`ConsumeResizeRequest`；析构函数恢复原 WndProc。 |
| `source/common/AppCommon.h`、`source/common/AppCommon.cpp` | `AppOptions::resizeTest`、`AppOptions::resizeOutDir`；解析 `--resize-test`、`--resize-out-dir <dir>` / `--resize-out-dir=<dir>`。 |
| `source/common/DemoRunner.h` | 检测 `Demo::kResizableWindow`；调用 `ConfigureResizeTest`；在 `PollEvents` 之后把 `window.ConsumeResizeRequest` 排入 `demo.Resize(context, width, height)`；支持 `IsFinished()` 提前退出和 `ExitOk()` 退出码。其他 demo 通过 `if constexpr (requires ...)` 把这些钩子编译掉。 |
| `source/common/d3d12/D3D12Context.h`、`.cpp` | `Context::Resize(UINT width, UINT height)`：零/同尺寸保护、`WaitForGpu()`、丢弃捕获资源、释放 RTV 堆/后台缓冲、调用 `ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)`、重建 RTV 堆 + 后台缓冲 + RTV、更新 `m_width/m_height`。还有用于一次性注册捕获的 `CancelCaptureRequest()`。 |
| `source/resize_swapchain_rebuild/d3d12/main.cpp` | 薄入口：`common::RunDemo<d3d12::Context, demo::ResizeSwapchainDemo>(argc, argv, "D3D12 Resize Swap Chain Rebuild")`。 |
| `source/resize_swapchain_rebuild/d3d12/ResizeSwapchainResources.h` | 一次性尺寸无关初始化：root signature（b0 16 DWORD）、立方体 `VertexPC` VB/IB、由共享 `depth_test.vs.cso` / `depth_test.ps.cso` 创建的 PSO、命令列表；`RebuildDepthTarget(device, width, height)` 处理尺寸相关的 `D32_FLOAT` 深度缓冲 + DSV。 |
| `source/resize_swapchain_rebuild/d3d12/ResizeSwapchainDemo.h` | `kResizableWindow = true`；`kResizeTestStageCount` / `kResizeTestFramesPerStage` / `kResizeTestSizes`；`ConfigureResizeTest`；唯一的 `Resize(context, width, height)` 入口；`RenderFrame`；`StepResizeTest` / `VerifyStage` / `CountNonBackgroundPixels` / `WriteStagePpm` / `AdvanceStage`；`IsFinished` / `ExitOk`。 |
| `CMakeLists.txt` | `add_graphics_demo(resize_swapchain_rebuild ...)` 配合 `REUSE_SHADER_SET depth_test`；D3D12 源加上 `VULKAN_SOURCES ${RESIZE_SWAPCHAIN_VULKAN_SOURCES}`。如果 `source/resize_swapchain_rebuild/vulkan/main.cpp` 尚未存在，CMake 只在构建树生成 `resize_swapchain_rebuild_vulkan_placeholder.cpp`（永不提交）；该文件存在后重新配置会 glob Vulkan 源。 |
| `shaders/depth_test.hlsl` | 原样复用；不存在 `shaders/resize_swapchain_rebuild.hlsl`。 |
| `README.md`、`docs/learning-path.md` | 本 demo 的索引行与状态板条目。 |

### 构建与运行

```powershell
.\build.bat clean zhmgr
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe --frames 120
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe --resize-test --resize-out-dir capture
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe --frames 30 --freeze-time 0.723 --screenshot capture\resize_frozen.ppm --self-test
```

手动测试：拖拽窗口边框（观察日志在松开鼠标时提交一次）、最大化/还原（非拖拽 `WM_SIZE` 立即提交）、最小化再还原（最小化的 `SIZE_MINIMIZED` 被跳过；还原时重建一次）。

### 验证（D3D12 —— 实测）

这些数字来自 zh 分支 `zhmgr` 构建（`build.bat debug zhmgr`，增量构建，exit 0）后运行 D3D12 可执行文件的实测。

| 检查项 | D3D12 结果 |
| --- | --- |
| 构建（`build.bat debug zhmgr`） | PASS —— exit 0；`d3d12_resize_swapchain_rebuild.exe` 由真实源码链接；`vulkan_resize_swapchain_rebuild.exe` 是生成的占位符 |
| `--frames 120` | exit 0；`[ERROR]` 0；`[WARN]` 0；以 `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` 结束 |
| `--resize-test --resize-out-dir capture` | exit 0；`[ERROR]` 0；`[WARN]` 0；`Rendered 40 frames in total`；4/4 阶段 PASS；3 条 `[resize] back buffers now ...` 重建日志（960x540、1600x900、1280x720） |
| 阶段 1/4 — 1280x720 | 后台缓冲实际 1280x720，viewport 1280x720；self-test PASS —— **167745** 个像素与清屏色不同；`resize_1280x720.ppm` 2,764,816 字节 |
| 阶段 2/4 — 960x540 | 后台缓冲实际 960x540，viewport 960x540；self-test PASS —— **93483** 个像素与清屏色不同；`resize_960x540.ppm` 1,555,215 字节 |
| 阶段 3/4 — 1600x900 | 后台缓冲实际 1600x900，viewport 1600x900；self-test PASS —— **266621** 个像素与清屏色不同；`resize_1600x900.ppm` 4,320,016 字节 |
| 阶段 4/4 — 1280x720 | 后台缓冲实际 1280x720，viewport 1280x720；self-test PASS —— **167087** 个像素与清屏色不同；`resize_1280x720.ppm` 2,764,816 字节（与阶段 1 同名；阶段 4 覆盖它） |
| 阶段汇总 | `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |
| 冻结帧（`--frames 30 --freeze-time 0.723 --screenshot ... --self-test`） | exit 0；`[ERROR]` 0；`[WARN]` 0；self-test PASS —— **170120** 个像素与清屏色不同；1280x720 PPM 2,764,816 字节；SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121`（与 `depth_test` 冻结帧一致） |
| `--resize-test` 日志不变量 | 每个阶段日志的 `back buffer actual` = 期望尺寸 = `viewport`；`[resize] back buffers now` 出现在 960x540、1600x900 和 1280x720 |
| 原生 `WM_*` 路径（手动 Win32 消息测试） | `WM_ENTERSIZEMOVE` → `WM_SIZE(960, 540)` → `WM_EXITSIZEMOVE`：一条 `[window] resize committed: 960x540 -> pending swap chain rebuild`、一条 `[resize] back buffers now 960x540, viewport 960x540 ...`、exit 0、0 `[ERROR]` / 0 `[WARN]`；`WM_SIZE(SIZE_MINIMIZED)` 记录 `[window] WM_SIZE SIZE_MINIMIZED -> keep current swap chain, defer resize` 且不重建，随后还原 `WM_SIZE(960, 540)` 重建一次、exit 0、0 `[ERROR]` / 0 `[WARN]` |
| 门禁（`pwsh scripts/verify.ps1 -BuildTag zhmgr`） | 功能检查：运行 `--resize-test`，要求 exit 0、零 `[ERROR]` 行和 ≥ 3 条 resize 记录（`-MinResizeEvents 3`）；Vulkan 占位目标在 Vulkan 实现落地前预期失败 |

Vulkan 列：**pending** —— Vulkan 源码尚不存在；`vulkan_resize_swapchain_rebuild` 是占位符，运行后立即以 0 退出且不写任何帧，因此没有 Vulkan 验证数字可报告。不要把这些 D3D12 数字复制到 Vulkan 列，直到 Vulkan 侧实现并实测。

各阶段像素数不同是因为立方体随 `time` 持续旋转：960x540 阶段的像素数约为 1280x720 阶段的四分之一（总像素 518,400 对 921,600），两个 1280x720 阶段（阶段 1 和阶段 4）在不同动画相位捕获，所以非清屏像素数不同（167745 对 167087），尽管帧尺寸相同。冻结运行（`--freeze-time 0.723`）固定了相位，因此与 `depth_test` 冻结帧一致（170120 个非清屏像素）。

## 踩坑

- **只改 viewport 而不调用 `ResizeBuffers`** —— 症状：窗口变大/变小时立方体拉伸或模糊，D3D12 调试层报告 viewport/scissor 或深度缓冲与渲染目标不匹配。原因：后台缓冲和深度缓冲仍是旧像素尺寸；viewport 只是动态状态。修复：释放 RTV/后台缓冲，调用 `ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)`，获取新后台缓冲并重建 RTV + 深度缓冲/DSV + viewport/scissor/投影。
- **在 `WaitForGpu()` 之前释放后台缓冲或 RTV** —— 症状：`ResizeBuffers` 返回 `DXGI_ERROR_INVALID_CALL`（一条 `[resize] ... failed` `[ERROR]` 行）或画面出现垃圾 / 设备被移除。原因：`kFramesInFlight = 2` 时 GPU 可能仍在执行引用旧后台缓冲、RTV 和深度缓冲的命令列表；存在引用时 DXGI 拒绝 resize，而在 GPU 使用期间释放属于释放后使用。修复：先调用 `WaitForGpu()` 再释放引用；深度缓冲/DSV 只在 `context.Resize()` 返回后释放。绝不忽略失败的 `ResizeBuffers` `HRESULT` —— 记录日志并抛出。
- **最小化时向 `ResizeBuffers` 传 0x0** —— 症状：用户点击最小化时调试层报错或崩溃；宽或高为 0 的 `ResizeBuffers` 非法。原因：Windows 发送 `wParam = SIZE_MINIMIZED`、客户区 0x0 的 `WM_SIZE`。修复：在窗口过程识别 `SIZE_MINIMIZED` 并跳过重建，保留最后一个有效 swap chain/深度缓冲，并在 `demo.Resize` 与 `Context::Resize` 两处独立保护 `width <= 0 || height <= 0`。
- **拖拽时每次 `WM_SIZE` 都重建 swap chain** —— 症状：拖拽时窗口边框卡顿或闪烁；调整大小感觉“卡住”。原因：模态移动/调整循环持续发出 `WM_SIZE`，每个像素都执行完整的 `WaitForGpu` + `ResizeBuffers` + 深度重建代价过高。修复：`WM_ENTERSIZEMOVE` 设置 `m_inSizeMove`；拖拽期间只记住待处理尺寸；在 `WM_EXITSIZEMOVE` 提交一次（非拖拽的 `WM_SIZE` 如最大化/还原立即提交）。
- **resize 时重建 PSO、root signature、顶点/索引缓冲或着色器** —— 症状：每次 resize 帧时间尖峰；日志显示重复的 `CreateGraphicsPipelineState` / 着色器加载。原因：把 resize 当作“重建渲染器”。这些对象都不依赖像素尺寸：PSO 捕获格式/状态/着色器/采样数，viewport 和 scissor 是动态状态，`mvp` 是每帧常量，立方体网格位于模型空间。修复：只创建一次（日志打印 `PSO created once from depth_test shaders ...; it has no size dependency and is reused across ResizeBuffers`），resize 时只重建 swap-chain 后台缓冲/RTV、深度缓冲/DSV、viewport、scissor 和投影宽高比。
- **留下硬编码的 1280x720 viewport 或固定 16:9 投影宽高比** —— 症状：resize 后立方体被画到角落或被裁剪（调试层：viewport/scissor 超出渲染目标），或在非 16:9 窗口尺寸下立方体拉伸。原因：viewport/scissor/投影在启动时只计算一次。修复：每帧从 `context.Width()/Height()` 计算 `viewport`、`scissor` 和 `aspect = width / height`（本 demo 在 `RenderFrame` 中做，而不仅在 `Resize` 中）。
- **陈旧的深度/DSV 和捕获资源** —— 症状：resize 后把旧 DSV 绑定到新尺寸 RTV 导致验证错误，或捕获回读 footprint 错误 / PPM 损坏。原因：深度缓冲/DSV 和捕获回读 footprint 都是按旧 extent 创建的。修复：`RebuildDepthTarget` 重置 `m_dsvHeap` 和 `m_depthBuffer` 并按新尺寸重建两者；`Context::Resize` 丢弃 `m_captureReadback`/footprint/捕获数据，重置捕获命令列表/分配器，使下一次捕获按新尺寸分配。
- **以为 resize 会重置深度缓冲状态** —— 症状：如果你像仍在拷贝状态那样把全新深度缓冲从 `DEPTH_WRITE` 转换，或期待旧深度缓冲的转换，会出现调试层状态提升/屏障混乱。原因：新深度纹理直接以 `D3D12_RESOURCE_STATE_DEPTH_WRITE` 和 `D3D12_CLEAR_VALUE` 为 `1.0f` 创建；它从不离开 `DEPTH_WRITE`。修复：每帧绑定并 `ClearDepthStencilView`；本 demo 不需要显式深度转换。
- **以为 `--resize-test` 的两个 1280x720 阶段会产生两个不同文件** —— 症状：测试后只有一个 `resize_1280x720.ppm`；其非清屏像素数匹配阶段 4 而非阶段 1。原因：两个阶段都写 `resize_1280x720.ppm`；后面的阶段覆盖前面的。修复：如果需要两者，可依赖阶段 1 的日志尺寸/self-test 计数，或修改测试在阶段间复制文件以保留两张图像。
- **以为 Vulkan 在这里与 D3D12 行为相同** —— 症状：Vulkan 上不存在 `ResizeBuffers`，且如果 swap-chain 图像的 `usage` 标志缺少 `VK_IMAGE_USAGE_TRANSFER_DST_BIT`，它可能不能作为拷贝/resolve 目标；重建 swap chain 后旧 `VkFramebuffer` 和图像视图失效，render pass 还可能固化附件尺寸语义。原因：Vulkan swap chain、图像视图、framebuffer 和深度附件是独立对象；呈现可能返回 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`。修复：释放前 `vkDeviceWaitIdle`，重建 swap chain + 视图 + framebuffer + 深度图像，保留管线/管线布局/顶点缓冲，并在 Vulkan 侧落地前把上述 Vulkan 章节视为未验证。