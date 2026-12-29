# `resize_swapchain_rebuild` — 调整窗口尺寸，只重建真正依赖新尺寸的资源

你将看到：`depth_test` 的旋转彩色立方体，现在位于一个**可调整大小**的窗口中。调整窗口大小（或运行脚本化的 `--resize-test`）时，立方体在每种尺寸下都保持居中且不变形：swap-chain 后台缓冲、RTV、深度缓冲/DSV、viewport、scissor 和投影宽高比都跟随新的客户区尺寸，而 PSO、root signature、顶点/索引缓冲和着色器只创建一次，永不重建。
目标：`d3d12_resize_swapchain_rebuild`、`vulkan_resize_swapchain_rebuild` —— HLSL：`shaders/depth_test.hlsl`（原样复用，不复制）—— 源码：`source/resize_swapchain_rebuild/d3d12/`、`source/resize_swapchain_rebuild/vulkan/`，共享 resize 钩子位于 `source/common/`。

> **状态：** D3D12 和 Vulkan 都已实现并验证。[Vulkan 章节](#vulkan-实现与对比) 记录 Vulkan 重建路径（`VkContext::Resize` / `RebuildSwapChain`）、测试中发现的 Win32 surface 约束和实测 Vulkan 数字。

## 概览

之前每个 demo 都只为固定的 1280x720 窗口创建一次 swap chain、渲染目标和深度缓冲。一旦用户拖拽窗口边框、最大化、最小化再还原，或把窗口移到不同 DPI 的显示器，这一点就不再成立。窗口客户区变了；swap chain 后台缓冲仍是旧的像素尺寸；RTV 仍指向那些旧后台缓冲；深度缓冲和 DSV 仍是旧的 extent；viewport、scissor 和投影仍描述旧的宽高比。

本 demo 要回答的问题是：**窗口尺寸变化时，哪些部分必须重建，哪些不能重建？**

答案不是“重建所有东西”，而是一份简短、明确的清单：

- **与尺寸相关的 GPU 资源必须重建：** swap-chain 后台缓冲（通过 `ResizeBuffers`）、它们的 RTV、深度缓冲及其 DSV，以及每帧动态状态中的 viewport、scissor 和投影宽高比。
- **与尺寸无关的对象必须保留：** PSO（`m_pipelineState`）、root signature（`m_rootSignature`）、立方体顶点/索引缓冲（`m_vertexBuffer` / `m_indexBuffer`）、着色器（`depth_test.vs.cso` / `depth_test.ps.cso`）以及每个 slot 的命令分配器。它们都不编码像素尺寸。

后半部分正是初学者容易做错的地方：每次 resize 都重建与尺寸无关的对象（尤其是图形 PSO）是常见的性能事故。PSO 在启动时编译一次，`ResizeBuffers` 之后继续工作；只重建真正拥有像素的对象。Vulkan 侧遵循同样的规则，只是对象名不同（保留 `VkRenderPass` / `VkPipeline` / 管线布局 / 顶点和索引缓冲；重建 swap chain、图像视图、framebuffer、深度图像和每图像信号量）—— 见下方 Vulkan 表格。

场景特意使用 `depth_test` 立方体 —— 本课讲的是重建生命周期，而不是新渲染特性。`shaders/depth_test.hlsl` 通过 `CMakeLists.txt` 中的 `REUSE_SHADER_SET depth_test` 原样复用。

## 你将看到什么

启动 D3D12 可执行文件：

```powershell
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe
```

一个可调整大小的 1280x720 窗口打开，背景、相机和旋转彩色立方体都与 `depth_test` 相同。拖拽窗口边框时，按住鼠标期间最后一帧已呈现画面被拉伸（拖拽过程中不重建 swap chain）；松开边框后，下一帧按新尺寸渲染，立方体居中且不拉伸。最大化、还原以及最小化/还原也都会以正确尺寸的帧结束。

Vulkan 可执行文件（`.\out\zhmgr\debug\bin\vulkan_resize_swapchain_rebuild.exe`）从用户角度看行为相同：可调整大小的 1280x720 窗口、相同立方体、相同 `--resize-test` 脚本。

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

在 Vulkan 上，同一脚本记录共享的 `[window] resize committed: 960x540 -> pending swap chain rebuild`，随后是 `Swap chain: 960x540, 3 images`、`[resize] swap chain rebuilt: 960x540 (3 images, oldSwapchain handover), image views + framebuffers recreated; render pass, pipelines, pipeline layout and command buffers kept (size-independent)`，以及相同的 `[resize-test] stage ...` 行（实测数字见下方 Vulkan 验证表）。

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

最小化窗口绝不能以 0 宽或 0 高到达 `ResizeBuffers`（D3D12）或 `vkCreateSwapchainKHR`（Vulkan）。保护是分层的：

1. `Window::HandleNativeMessage` 把 `SIZE_MINIMIZED` 视为“记录 0、打日志、不提交”。
2. `ResizeSwapchainDemo::Resize(context, width, height)`（两个后端）检查 `width <= 0 || height <= 0`，保存
   `m_pendingWidth`/`m_pendingHeight`，记录
   `[resize] request %dx%d (minimized/zero size): deferred, keeping swap chain %ux%u and depth %ux%u`
   并在不触碰任何东西的情况下返回。
3. `d3d12::Context::Resize(width, height)` 和 `vk::Context::Resize(width, height)` 独立检查 `width == 0 || height == 0`，记录 `[resize] zero-size request ...` 消息后返回 `false` —— Vulkan 上这发生在 `vkDeviceWaitIdle` **之前**，因此最小化窗口绝不会在 GPU 上卡住。

之后有效尺寸到达（还原）时，正常路径提交它并重建一次。

### 为什么 `WaitForGpu()` 必须在释放任何东西之前

有两帧在途（`common::kFramesInFlight = 2`）。CPU 处理第 N 帧的 `WM_SIZE` 时，GPU 可能仍在执行第 N-1 帧的命令列表。该命令列表仍引用旧后台缓冲、旧 RTV 和旧深度缓冲/DSV。如果 CPU 在那一刻重置 RTV 堆或释放后台缓冲的最后一个引用：

- `IDXGISwapChain::ResizeBuffers` 以 `DXGI_ERROR_INVALID_CALL` 失败（“existing references to the swap chain's buffers”），因为 DXGI 要求所有后台缓冲引用都已释放；
- 即使没有失败，在途命令列表也会使用已释放资源（释放后使用、设备移除或画面错乱）。

`Context::Resize` 先调用 `WaitForGpu()`。只有等所有命令列表都完成后，它才释放 RTV 堆和后台缓冲并调用 `ResizeBuffers`。demo 在 `context.Resize()` 返回**之后**才在 `RebuildDepthTarget` 中释放旧深度缓冲和 DSV，因此同样的 GPU 空闲保证也覆盖深度资源。

Vulkan 有相同规则，只是 API 名不同。`vk::Context::RebuildSwapChain` 在 `DestroyCaptureResources()` 之前、释放任何东西之前调用 `WaitIdle()`（`vkDeviceWaitIdle`）；`demo.Resize` 调用 `context.WaitIdle()` 并在 `context.Resize()` **之前**释放自己的 framebuffer、深度图像/视图和颜色视图，因为 demo 对象包裹旧 swap chain 图像，而 `VkImageView` 不能比创建它的 `VkSwapchainKHR` 活得更久。`RebuildSwapChain` 内部顺序：等待空闲 -> 以 `oldSwapchain` 交接创建新 swap chain -> 销毁旧 framebuffer/图像视图/每图像信号量 -> `vkDestroySwapchainKHR(oldSwapchain)` -> 采用新链并重建视图/framebuffer。旧 swap chain（以及包裹它的一切）绝不在 `vkCreateSwapchainKHR` 成功之前释放。

### 为什么只改 viewport 是错的

Viewport 是跟随新尺寸的部分之一，但它不是像素存储。如果只以新尺寸调用 `RSSetViewports`/`RSSetScissorRects`，而让 swap chain 和深度缓冲停在 1280x720：

- 后台缓冲仍是 1280x720，`Present` 会把旧图像缩放到调整后的窗口 —— 模糊或拉伸；
- RTV 尺寸（1280x720）不再匹配新 viewport/scissor（或深度缓冲），调试层会报告 viewport/scissor 或深度范围的验证错误；
- 深度缓冲仍是 1280x720 的深度分辨率，深度测试与新颜色目标不匹配。

真正重新分配后台缓冲像素存储的是 `ResizeBuffers`；viewport、RTV、深度缓冲/DSV 和投影都围绕这份新存储重建。Vulkan 同理，只是像素存储步骤是 `vkCreateSwapchainKHR`：过时的 1280x720 viewport/scissor 超出新渲染区域会触发验证错误，按 1280x720 创建的 `VkImage` 深度附件不能挂到 960x540 framebuffer，`vkCmdBeginRenderPass` 的 `renderArea.extent` 与 framebuffer 的 `width/height` 都必须等于 `context.Extent()`。

### `--resize-test` 状态机

`AppCommon` 识别 `--resize-test` 和 `--resize-out-dir <dir>`（也支持 `--resize-out-dir=<dir>`）。
在 `DemoRunner` 中，`demo.Init(context)` 之后由 `requires` 钩子调用
`demo.ConfigureResizeTest(options.resizeTest, options.resizeOutDir, options.screenshotPath)`。
每次 `DrawFrame` 后，`demo.IsFinished()` 可以提前结束循环；退出时 `demo.ExitOk()` 可以让进程退出码非零。

在两个 `ResizeSwapchainDemo.h` 文件（D3D12 和 Vulkan）中：

- `kResizeTestStageCount = 4`、`kResizeTestFramesPerStage = 10`、
  `kResizeTestSizes = {{1280, 720}, {960, 540}, {1600, 900}, {1280, 720}}`。
- `StepResizeTest` 递增 `m_frameInStage`；每个阶段的第 10 帧，它在 `RenderFrame` **之前**调用
  `context.RequestCapture()`，使 `EndFrame` 在命令列表执行完、present 之前读取后台缓冲。随后调用
  `context.CancelCaptureRequest()`（两个后端都是一次性捕获）并运行 `VerifyStage` + `AdvanceStage`。
- `VerifyStage` 调用 `context.CaptureBackBuffer(rgba, capturedW, capturedH)`，要求捕获的
  宽/高同时等于期望脚本尺寸和 context 当前后台缓冲尺寸（D3D12 为 `context.Width()/Height()`，Vulkan 为 `context.Extent()`），并调用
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
- Vulkan 在 `Resize` 中多一步：当请求尺寸与窗口客户区尺寸不同时，demo 先调用 `glfwSetWindowSize(window->Native(), width, height)`（见 Vulkan 章节的 Win32 surface 约束）。手动拖拽时窗口尺寸已经匹配，所以这里无操作。

## Vulkan 实现与对比

Vulkan 侧实现位于 `source/resize_swapchain_rebuild/vulkan/ResizeSwapchainDemo.h` 和共享的 `source/common/vulkan/VkContext.{h,cpp}`。本节每个 API 细节和数字都在下方“验证（Vulkan —— 实测）”所述的构建上实测过。后端无关的部分原样共享：

- `Window::Create(..., resizable=true)` 完全按上文处理 `WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` / `SIZE_MINIMIZED`，并暴露 `ConsumeResizeRequest`。
- `AppOptions::resizeTest` / `resizeOutDir` 解析 `--resize-test` / `--resize-out-dir`。
- `DemoRunner` 看到 `static constexpr bool kResizableWindow = true`，调用
  `ConfigureResizeTest(options.resizeTest, options.resizeOutDir, options.screenshotPath)`，并在
  `PollEvents()` 之后把 `window.ConsumeResizeRequest(w, h)` 排入 `demo.Resize(context, w, h)`。
- `demo.IsFinished()` 结束脚本化测试；`demo.ExitOk()` 决定退出码。

### Vulkan demo 保留什么、重建什么

| 部分 | 与尺寸相关？ | resize 时 | 本 demo 的 Vulkan 调用 | 原因 |
| --- | --- | --- | --- | --- |
| Swap chain（`VkSwapchainKHR`） | **必须重建** | 重建 | `VkContext::RebuildSwapChain`：`vkDeviceWaitIdle` -> 以 `imageExtent = {width, height}` 和 `oldSwapchain = old chain` 调用 `vkCreateSwapchainKHR`（相同 surface/格式/FIFO 呈现模式，`usage = COLOR_ATTACHMENT \| TRANSFER_SRC`）-> 销毁旧包装对象 -> `vkDestroySwapchainKHR(old)` -> `vkGetSwapchainImagesKHR` | 与 `ResizeBuffers` 角色相同。`oldSwapchain` 交接让驱动复用呈现资源。`vkDeviceWaitIdle` 对应 `WaitForGpu()`；跳过它相当于 Vulkan 版的 `DXGI_ERROR_INVALID_CALL` / 释放后使用。 |
| Context 图像视图 + framebuffer | **必须重建** | 重建 | `FetchSwapChainImages()` 之后 `Context::CreateImageViews()` / `CreateFramebuffers()` | 视图包裹新图像；`VkFramebuffer` 还存储宽/高。视图必须在所包裹的 `VkSwapchainKHR` 之前销毁。 |
| 每图像 `m_renderFinished` 信号量 + `m_imagesInFlight` | **必须重建** | 重建 | 新链存在后在 `RebuildSwapChain` 中销毁，按新 `m_swapchainImages.size()` 重建 | “渲染完成”信号量是每 swap chain 图像一个（呈现是异步的），新链可能报告不同图像数量（这里每个实测阶段都是 3 张）。 |
| 捕获 staging 资源 | **失效** | 延迟丢弃 | `Context::DestroyCaptureResources()`：释放 `m_captureCmd`、staging 缓冲/内存、`m_captureStart`、`m_captureDone`（每图像）、`m_captureFence`，重置 `m_captureWidth/Height`、`m_hasCapture`、`m_capturedRgba`、`m_captureRequested`；`EnsureCaptureResources()` 在下一个被捕获帧按新 extent 重新分配 | staging 缓冲按旧 extent 定尺寸，`m_captureDone` 每个旧图像一个信号量。`CancelCaptureRequest()` 在捕获帧后解除一次性捕获（与 D3D12 相同辅助函数）。 |
| Demo swap chain 颜色视图 | **必须重建**（demo） | 重建 | `CreateColorImageViews()`：`vkGetSwapchainImagesKHR(context.SwapChain())` + `vkCreateImageView` | demo 带深度的 render pass 需要自己的 framebuffer；`VkContext` 的视图/framebuffer 只有颜色。在 `Context::Resize` 销毁旧 swap chain **之前**释放。 |
| 深度缓冲（`D32_SFLOAT`） | **必须重建**（demo） | 重建 | `CreateDepthResources()`：`vkCreateImage`（`VK_FORMAT_D32_SFLOAT`、新 extent、`VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`）+ device-local 内存 + `vkCreateImageView`（`VK_IMAGE_ASPECT_DEPTH_BIT`） | `VkImage` 的 extent 创建时固定；1280x720 深度图像不能挂到 960x540 framebuffer。D3D12 对应：`RebuildDepthTarget` + DSV。 |
| Demo framebuffer | **必须重建**（demo） | 重建 | `CreateFramebuffers()`：每个新图像一个 `VkFramebuffer`，附件 `{color view, depth view}`，`width/height = context.Extent()` | `VkFramebuffer` 内嵌具体附件视图和 extent。 |
| Viewport / scissor | **必须重建** | 每帧 | 从 `context.Extent()` 调用 `vkCmdSetViewport`（负高度 Y 翻转）/ `vkCmdSetScissor`；管线声明 `VK_DYNAMIC_STATE_VIEWPORT` + `VK_DYNAMIC_STATE_SCISSOR` | 按当前渲染目标尺寸设置的动态状态；缩小后残留 1280x720 矩形会触发验证（超出渲染区域）。 |
| 投影宽高比 | **必须重建** | 每帧 | `aspect = extent.width / extent.height` -> `Perspective(0.9f, aspect, 0.1f, 100.0f)` | 在任何窗口宽高比下保持方形像素比例。 |
| **`VkRenderPass`** | **保留** | **不重建** | 在 `CreateRenderPass()` 创建一次（颜色 = swap chain 格式，深度 = `D32_SFLOAT`） | 只编码附件格式、采样数、load/store 操作、布局和 subpass 依赖 —— 没有像素 extent。在验证开启下跨全部四个脚本尺寸验证通过。 |
| **`VkPipeline` / `VkPipelineLayout`** | **保留** | **不重建** | 在 `CreatePipeline()` 创建一次；日志 `VkPipeline created once from depth_test shaders ...; it has no size dependency and is reused across resize rebuilds` | 着色器、顶点布局、光栅/深度/混合状态和格式；viewport/scissor 是动态状态，`mvp` 是 64 字节 push constant。 |
| **立方体顶点/索引缓冲** | **保留** | **不重建** | `CreateGeometryBuffers()` 一次；每帧绑定 | 模型空间几何；resize 改变投影，不改变网格。 |
| **命令池/缓冲、`imageAvailable` 信号量、在途围栏** | **保留** | **不重建** | `m_commandBuffers[2]`、`m_imageAvailable[2]`、`m_inFlightFences[2]` 跨每次重建存活（`vkDeviceWaitIdle` 后全部空闲；在途围栏对下一帧保持 signaled） | 按帧 slot 而非按 swap chain 图像。 |
| **着色器**（`depth_test.vs.spv` / `.ps.spv`） | **保留** | **不重建** | `REUSE_SHADER_SET depth_test`；在 `CreatePipeline()` 中加载一次 | 与 depth_test 相同 HLSL 源，无副本。 |

### `vk::Context::Resize` / `RebuildSwapChain` 内的重建顺序

1. `vk::Context::Resize(width, height)`（public；由 `demo.Resize` 调用）：
   - `width == 0 || height == 0` -> 记录 `[resize] zero-size request %ux%u (minimized) -> skip swap chain rebuild; keeping %ux%u`，返回 `false`。这发生在 `vkDeviceWaitIdle` **之前**：最小化不能在 GPU 上等待或释放任何东西。
   - width/height 等于当前 extent -> 记录 `[resize] request %ux%u equals current size -> nothing to rebuild`，返回 `false`。
   - 否则 -> `RebuildSwapChain(width, height)`。
2. `vk::Context::RebuildSwapChain(width, height)` —— 单一重建核心，也被 OUT_OF_DATE/SUBOPTIMAL 恢复路径使用：
   1. `WaitIdle()`（`vkDeviceWaitIdle`）—— 触碰任何旧资源前 GPU 空闲。
   2. `DestroyCaptureResources()` —— 丢弃按旧 extent 定尺寸的 staging 资源。
   3. `CreateSwapChain(oldSwapchain, &requestedExtent)` —— 重新查询 `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` 和 surface 格式，把请求 extent 钳制到 `[minImageExtent, maxImageExtent]`，保持相同首选格式（`B8G8R8A8_UNORM`），用 `info.oldSwapchain = old chain` 创建新链。**新链在任何旧对象销毁之前存在。**
   4. 释放包裹旧链的旧对象：context framebuffer、context 图像视图、每图像 `m_renderFinished` 信号量、`m_imagesInFlight.clear()` —— 在新 swap chain 存在之后、旧链销毁之前。
   5. `vkDestroySwapchainKHR(oldSwapchain)`。
   6. 采用新句柄：`FetchSwapChainImages()`（`vkGetSwapchainImagesKHR`，日志 `Swap chain: %ux%u, %u images`），然后 `CreateImageViews()` 和 `CreateFramebuffers()`。
   7. 为每个新图像重建一个 `m_renderFinished` 信号量并 `m_imagesInFlight.assign(count, VK_NULL_HANDLE)`。
   8. 记录 `[resize] swap chain rebuilt: %ux%u (%u images, oldSwapchain handover), image views + framebuffers recreated; render pass, pipelines, pipeline layout and command buffers kept (size-independent)` 并返回 `true`。
3. 回到 `demo::ResizeSwapchainDemo::Resize(context, width, height)`：
   - 跟随窗口：当 `window->Width()/Height()` 与请求尺寸不同时调用 `glfwSetWindowSize(window->Native(), width, height)`（见下方 Win32 surface 约束）。
   - `context.WaitIdle()`，然后在 `context.Resize()` 销毁旧 `VkSwapchainKHR` **之前** `DestroySwapChainTargets()`（demo framebuffer、深度图像/视图/内存、demo 颜色视图）。
   - `context.Resize(width, height)`；如果重建了，`CreateSwapChainTargets(context)`（从新 swap chain 图像创建新颜色视图、新 extent 的深度图像、新 framebuffer）。如果被拒绝，目标为未变化的链重建并返回。
   - 检查 `context.Extent()` 等于请求尺寸（不匹配记录 `[resize] size mismatch after rebuild: requested %dx%d, swap chain reports %ux%u` 并把测试标记为失败），然后记录 `[resize] viewport/scissor updated to %ux%u, swap chain image views + depth target %ux%u + framebuffers recreated; VkRenderPass, VkPipeline, pipeline layout and vertex/index buffers kept (size-independent)`。

### 测试中发现的 Win32 surface 约束

第一次 `--resize-test` 运行失败于 `requested 960x540, swap chain reports 1280x720`：在 Vulkan Win32 surface 上，`vkGetPhysicalDeviceSurfaceCapabilitiesKHR` 报告 swap chain extent 为窗口客户区（`maxImageExtent == currentExtent`，GLFW 窗口为 1280x720），因此与窗口不同的请求 extent 会被钳制/拒绝。D3D12 的 `ResizeBuffers(0, 960, 540, ...)` 没有这种联系 —— 它的后台缓冲可以与 HWND 不同。修复诚实地跟随 surface：当请求尺寸与窗口客户区尺寸不同时，demo 先调用 `glfwSetWindowSize`。Windows 上 `SetWindowPos` 同步派发 `WM_SIZE`，因此 `vkCreateSwapchainKHR` 运行时 `caps.currentExtent` 已是 960x540；共享 `Window` 子类也会提交该 `WM_SIZE`（`[window] resize committed: 960x540 -> pending swap chain rebuild`），下一帧的 `ConsumeResizeRequest` 再次调用 `demo.Resize(960, 540)`，由于 `context.Extent()` 已等于请求而立即返回（同尺寸无操作）。结果：在 `--resize-test` 中，Vulkan 上的脚本阶段真的会调整 OS 窗口尺寸。

### VK_ERROR_OUT_OF_DATE_KHR / VK_SUBOPTIMAL_KHR 处理（已实现）

`VkContext` 维护 `m_swapchainOutOfDate` 和一个重建核心（`RebuildSwapChain`），因此 public `Resize()` 与恢复路径是同一份代码：

- `vkAcquireNextImageKHR` 返回 `VK_ERROR_OUT_OF_DATE_KHR`：没有获取到图像。`BeginFrame` 调用 `RecoverSwapChainFromOutOfDate(...)`，通过 `RebuildSwapChain` 重建并重试获取，最多 `kOutOfDateRetryLimit = 3` 次；若仍失败则跳过该帧（`Frame::cmd == VK_NULL_HANDLE`）。最小化窗口拒绝重建并跳过该帧。
- `vkAcquireNextImageKHR` 返回 `VK_SUBOPTIMAL_KHR`：获取的图像用于本帧；设置标志，下一次 `BeginFrame` 在获取前重建。
- `vkQueuePresentKHR` 返回 `VK_ERROR_OUT_OF_DATE_KHR` 或 `VK_SUBOPTIMAL_KHR`：都不致命（帧已呈现）；设置标志，下一次 `BeginFrame` 重建。
- 恢复目标 extent：如果窗口客户区尺寸自 swap chain 创建以来变化（`m_swapchainWindowWidth/Height`）用窗口客户区，否则用当前 extent —— 该路径允许同尺寸重建，因为 DPI/显示器/驱动事件可以在尺寸不变时使 swap chain 失效。
- D3D12 对应：DXGI 没有“out-of-date acquire”结果；最接近的类比是失败的 `Present`（`DXGI_ERROR_DEVICE_REMOVED/RESET`）和以 `DXGI_ERROR_INVALID_CALL` 失败的 `ResizeBuffers`。两个后端的正常 resize 都保持显式：`Window` -> `DemoRunner` -> `demo.Resize`。
- 实测：`--resize-test`（真实窗口被调整）期间这些分支都没有触发 —— 每次 `vkQueuePresentKHR` 返回 `VK_SUCCESS`，4 个阶段正好需要 3 次显式重建。

### 为什么 Vulkan render pass 不重建（以及什么重建）

这里的 `VkRenderPass` 只编码附件格式、采样数、load/store 操作、布局和 subpass 依赖 —— 都不依赖像素 extent。它在 `CreateRenderPass()` 创建一次并跨四个尺寸复用（验证层保持沉默）。Vulkan 上真正依赖尺寸的是 `VkFramebuffer`（绑定具体 `VkImageView` 并存储 `width`/`height`）和附件 `VkImage`（深度 extent 创建时固定）。使用 `VK_KHR_dynamic_rendering` 可以把 `VkRenderPass`/`VkFramebuffer` 从 resize 等式中移除，但跨 resize 保留 render pass 并不需要它。`VkPipeline` 同样与尺寸无关，因为 viewport/scissor 是 `VK_DYNAMIC_STATE_*` 且投影是 push constant —— 与 D3D12 PSO 完全一样。

### D3D12 ↔ Vulkan 映射（两者均已实现并实测）

| 步骤 | D3D12（已验证） | Vulkan（已实现、实测） |
| --- | --- | --- |
| Resize 触发 | Win32 子类 `WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` -> `ConsumeResizeRequest` -> `demo.Resize` | 相同共享 `Window`/`DemoRunner` 钩子；`VK_KHR_surface` + `VK_KHR_win32_surface`；调整 OS 窗口发出相同 `WM_SIZE` 提交（脚本阶段先调用 `glfwSetWindowSize`） |
| 等待 GPU | `WaitForGpu()`（围栏等待所有在途命令列表） | `RebuildSwapChain` 中经 `Context::WaitIdle()` 调用 `vkDeviceWaitIdle`，并在 `demo.Resize` 中释放 demo 视图/framebuffer/深度之前调用 |
| Swap-chain 像素存储 | `IDXGISwapChain::ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)` | `vkCreateSwapchainKHR`（`imageExtent = {width, height}`，`oldSwapchain = old chain`），随后 `vkDestroySwapchainKHR(oldSwapchain)`；extent 钳制到 `[minImageExtent, maxImageExtent]`；Win32 上 caps 把它绑定到窗口，因此 demo 先调整窗口 |
| 后台缓冲视图 | `GetBuffer(i, ...)` + 在重建的 RTV 堆上 `CreateRenderTargetView` | context 用 `vkGetSwapchainImagesKHR` + `vkCreateImageView`（2D、`VK_IMAGE_ASPECT_COLOR_BIT`、swap-chain 格式），demo 为带深度的 pass 再建一组 |
| 深度缓冲 | 按新宽/高重建 `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL` 的 `D32_FLOAT` 纹理；重建 DSV 堆/描述符 | `CreateDepthResources()`：新 `VkImage`（`VK_FORMAT_D32_SFLOAT`、`VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`、新 `VkExtent2D`）+ device-local 内存 + `vkCreateImageView`（`VK_IMAGE_ASPECT_DEPTH_BIT`）；render pass 的 `UNDEFINED -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL` 转换处理布局 |
| 每帧绑定的渲染目标 | 无 framebuffer 对象；每帧 `OMSetRenderTargets(1, &rtv, FALSE, &dsv)` | 每图像 demo `VkFramebuffer` 引用新颜色 `VkImageView` 和深度 `VkImageView`；通过 `vkCmdBeginRenderPass` 绑定 |
| Render pass / 管线状态 | PSO（`CreateGraphicsPipelineState`）与尺寸无关并保留 | `VkRenderPass`、`VkPipeline`、`VkPipelineLayout` 均与尺寸无关并保留（只有格式/状态；动态 viewport/scissor） |
| Viewport / scissor / 投影 | 从 `context.Width()/Height()` 调用 `RSSetViewports` / `RSSetScissorRects`；`Perspective(0.9f, width / height, ...)` | 每帧从 `context.Extent()` 调用 `vkCmdSetViewport`（负高度 Y 翻转）/ `vkCmdSetScissor`；相同投影宽高比公式 |
| 尺寸无关几何与着色器 | 保留立方体 VB/IB 和 root signature；`depth_test.vs.cso` / `depth_test.ps.cso` 加载一次 | 保留立方体顶点/索引 `VkBuffer`；由共享 HLSL 加载一次 `depth_test.vs.spv` / `depth_test.ps.spv`（`REUSE_SHADER_SET depth_test`） |
| Out-of-date 处理 | `ResizeBuffers` 失败返回 `HRESULT`（例如仍有后台缓冲引用时 `DXGI_ERROR_INVALID_CALL`）；`Present` 可返回设备移除/重置；本 demo 用 `HR(hr)` 检查并抛出 | acquire/present 的 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`：`m_swapchainOutOfDate` + 通过同一 `RebuildSwapChain` 核心重建（acquire OUT_OF_DATE 立即有界重试，SUBOPTIMAL/present 下一帧重建）；从不致命 |
| 用于 self-test 的后台缓冲捕获 | `Context::CaptureBackBuffer`：屏障到 `COPY_SOURCE`，`CopyTextureRegion` 到回读缓冲，映射 | `VkContext` staging `VkBuffer` + present 之前在独立命令缓冲中 `vkCmdCopyImageToBuffer`；swap-chain `imageUsage` 已包含 `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`；`CancelCaptureRequest()` 在捕获帧后解除；`DestroyCaptureResources()` 在 resize 时丢弃 staging 状态 |
| 脚本化 `--resize-test` | 4 阶段 x 10 帧：`{1280x720, 960x540, 1600x900, 1280x720}`；第 10 帧一次性捕获；PPM `resize_<W>x<H>.ppm` | 相同四个尺寸、每阶段 10 帧、阶段间调用同一个 `Resize()` 方法、相同 `VerifyStage`/`WriteStagePpm`；`VerifyStage` 把捕获尺寸与期望尺寸和 `context.Extent()` 比较；日志 `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |

功能门禁（`scripts/verify.ps1`）在窗口 resize 过程中不做逐字节后端比较：它对每个可用目标运行 `--resize-test`，要求退出码 0、零 `[ERROR]` 行、至少 4 条 `[resize-test] stage N/M` 记录（`-MinResizeStages 4`）且每个目标至少三条 resize 记录（`-MinResizeEvents 3`）。本次构建中 `d3d12_resize_swapchain_rebuild` 和 `vulkan_resize_swapchain_rebuild` 都通过该检查（见下方实测表）。

## 代码地图 + 运行与验证

### 代码地图

| 文件 | 作用 |
| --- | --- |
| `source/common/Window.h`、`source/common/Window.cpp` | `Window::Create(..., bool resizable=false)`；GLFW `HWND` 的 Win32 子类（`WindowRegistry`、`SubclassProc`、`HandleNativeMessage`）；`WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` / `SIZE_MINIMIZED`；`CommitPendingSize`、`ConsumeResizeRequest`；析构函数恢复原 WndProc。 |
| `source/common/AppCommon.h`、`source/common/AppCommon.cpp` | `AppOptions::resizeTest`、`AppOptions::resizeOutDir`；解析 `--resize-test`、`--resize-out-dir <dir>` / `--resize-out-dir=<dir>`。 |
| `source/common/DemoRunner.h` | 检测 `Demo::kResizableWindow`；调用 `ConfigureResizeTest`；在 `PollEvents` 之后把 `window.ConsumeResizeRequest` 排入 `demo.Resize(context, width, height)`；支持 `IsFinished()` 提前退出和 `ExitOk()` 退出码。其他 demo 通过 `if constexpr (requires ...)` 把这些钩子编译掉。 |
| `source/common/d3d12/D3D12Context.h`、`.cpp` | `Context::Resize(UINT width, UINT height)`：零/同尺寸保护、`WaitForGpu()`、丢弃捕获资源、释放 RTV 堆/后台缓冲、调用 `ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)`、重建 RTV 堆 + 后台缓冲 + RTV、更新 `m_width/m_height`。还有用于一次性注册捕获的 `CancelCaptureRequest()`。 |
| `source/common/vulkan/VkContext.h`、`source/common/vulkan/VkContext.cpp` | `Context::Resize(width, height)`（零/同尺寸保护在 `vkDeviceWaitIdle` **之前**返回 `false`）、`RebuildSwapChain`（与 out-of-date 路径共享的单一重建核心）、`RecoverSwapChainFromOutOfDate`、`CreateSwapChain(oldSwapchain, requestedExtent)` + `FetchSwapChainImages`、`CreateImageViews` / `CreateFramebuffers` / 每图像 `renderFinished` 信号量、`DestroyCaptureResources`、`CancelCaptureRequest()`、`Window()` 访问器、`m_swapchainOutOfDate` 延迟恢复。跨重建保留 render pass、命令缓冲、`imageAvailable` 信号量、在途围栏和管线对象。 |
| `source/resize_swapchain_rebuild/d3d12/main.cpp` | 薄入口：`common::RunDemo<d3d12::Context, demo::ResizeSwapchainDemo>(argc, argv, "D3D12 Resize Swap Chain Rebuild")`。 |
| `source/resize_swapchain_rebuild/d3d12/ResizeSwapchainResources.h` | 一次性尺寸无关初始化：root signature（b0 16 DWORD）、立方体 `VertexPC` VB/IB、由共享 `depth_test.vs.cso` / `depth_test.ps.cso` 创建的 PSO、命令列表；`RebuildDepthTarget(device, width, height)` 处理尺寸相关的 `D32_FLOAT` 深度缓冲 + DSV。 |
| `source/resize_swapchain_rebuild/d3d12/ResizeSwapchainDemo.h` | `kResizableWindow = true`；`kResizeTestStageCount` / `kResizeTestFramesPerStage` / `kResizeTestSizes`；`ConfigureResizeTest`；唯一的 `Resize(context, width, height)` 入口；`RenderFrame`；`StepResizeTest` / `VerifyStage` / `CountNonBackgroundPixels` / `WriteStagePpm` / `AdvanceStage`；`IsFinished` / `ExitOk`。 |
| `source/resize_swapchain_rebuild/vulkan/main.cpp` | 薄入口：`common::RunDemo<vk::Context, demo::ResizeSwapchainDemo>(argc, argv, "Vulkan Resize Swap Chain Rebuild")`。 |
| `source/resize_swapchain_rebuild/vulkan/ResizeSwapchainDemo.h` | `kResizableWindow = true`；`kResizeTestStageCount` / `kResizeTestFramesPerStage` / `kResizeTestSizes`；`ConfigureResizeTest`；`CreateRenderPass`（swap chain 格式 + `D32_SFLOAT`，创建一次）；`CreateSwapChainTargets` / `DestroySwapChainTargets`（自有颜色视图、深度图像/视图/内存、framebuffer）；`CreateGeometryBuffers` + `CreatePipeline`（一次，`VK_DYNAMIC_STATE_VIEWPORT/SCISSOR`）；`Resize(context, width, height)`（需要时用 `glfwSetWindowSize` 跟随窗口，`WaitIdle`，在 `context.Resize` **之前**释放 demo 目标，之后重建）；`RenderFrame` 从 `context.Extent()` 设置动态 viewport/scissor 和投影宽高比；`StepResizeTest` / `VerifyStage` / `CountNonBackgroundPixels` / `WriteStagePpm` / `AdvanceStage`；`IsFinished` / `ExitOk`。 |
| `CMakeLists.txt` | `add_graphics_demo(resize_swapchain_rebuild ...)` 配合 `REUSE_SHADER_SET depth_test`；D3D12 源加上 `VULKAN_SOURCES ${RESIZE_SWAPCHAIN_VULKAN_SOURCES}`。`source/resize_swapchain_rebuild/vulkan/main.cpp` 存在后，`CONFIGURE_DEPENDS` glob 会拾取真实 Vulkan 源；生成的 `resize_swapchain_rebuild_vulkan_placeholder.cpp`（只在构建树，永不提交）保持为缺失目录的回退。 |
| `shaders/depth_test.hlsl` | 原样复用；不存在 `shaders/resize_swapchain_rebuild.hlsl`。 |
| `README.md`、`docs/learning-path.md` | 本 demo 的索引行与状态板条目。 |

### 构建与运行

```powershell
.\build.bat clean zhmgr
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe --frames 120
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe --resize-test --resize-out-dir capture
.\out\zhmgr\debug\bin\d3d12_resize_swapchain_rebuild.exe --frames 30 --freeze-time 0.723 --screenshot capture\resize_frozen.ppm --self-test
.\out\zhmgr\debug\bin\vulkan_resize_swapchain_rebuild.exe --frames 120
.\out\zhmgr\debug\bin\vulkan_resize_swapchain_rebuild.exe --resize-test --resize-out-dir capture
.\out\zhmgr\debug\bin\vulkan_resize_swapchain_rebuild.exe --frames 30 --freeze-time 0.723 --screenshot capture\resize_frozen_vk.ppm --self-test
```

手动测试：拖拽窗口边框（观察日志在松开鼠标时提交一次）、最大化/还原（非拖拽 `WM_SIZE` 立即提交）、最小化再还原（最小化的 `SIZE_MINIMIZED` 被跳过；还原时重建一次）。

### 验证（D3D12 —— 实测）

这些数字来自 zh 分支 `zhmgr` 构建（`build.bat clean zhmgr` / `build.bat debug zhmgr`，exit 0）后运行 D3D12 可执行文件的实测。

| 检查项 | D3D12 结果 |
| --- | --- |
| 构建（`build.bat clean zhmgr`） | PASS —— exit 0，20 个可执行文件；`d3d12_resize_swapchain_rebuild.exe` 由真实源码链接 |
| `--frames 120` | exit 0；`[ERROR]` 0；`[WARN]` 0；以 `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` 结束 |
| `--resize-test --resize-out-dir capture` | exit 0；`[ERROR]` 0；`[WARN]` 0；`Rendered 40 frames in total`；4/4 阶段 PASS；3 条 `[resize] back buffers now ...` 重建日志（960x540、1600x900、1280x720） |
| 阶段 1/4 — 1280x720 | 后台缓冲实际 1280x720，viewport 1280x720；self-test PASS —— **167745** 个像素与清屏色不同；`resize_1280x720.ppm` 2,764,816 字节 |
| 阶段 2/4 — 960x540 | 后台缓冲实际 960x540，viewport 960x540；self-test PASS —— **93483** 个像素与清屏色不同；`resize_960x540.ppm` 1,555,215 字节 |
| 阶段 3/4 — 1600x900 | 后台缓冲实际 1600x900，viewport 1600x900；self-test PASS —— **266621** 个像素与清屏色不同；`resize_1600x900.ppm` 4,320,016 字节 |
| 阶段 4/4 — 1280x720 | 后台缓冲实际 1280x720，viewport 1280x720；self-test PASS —— **167087** 个像素与清屏色不同；`resize_1280x720.ppm` 2,764,816 字节（与阶段 1 同名；阶段 4 覆盖它） |
| 阶段汇总 | `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |
| 冻结帧（`--frames 30 --freeze-time 0.723 --screenshot ... --self-test`） | exit 0；`[ERROR]` 0；`[WARN]` 0；self-test PASS —— **170120** 个像素与清屏色不同；1280x720 PPM 2,764,816 字节；SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121` |
| `--resize-test` 日志不变量 | 每个阶段日志的 `back buffer actual` = 期望尺寸 = `viewport`；`[resize] back buffers now` 出现在 960x540、1600x900 和 1280x720 |
| 门禁（`pwsh scripts/verify.ps1 -BuildTag zhmgr`） | 功能检查 PASS：exit 0、零 `[ERROR]`、4 stage(s) / 26 resize record(s) |

### 验证（Vulkan —— 实测）

这些数字来自同一 zh `zhmgr` 构建的 Vulkan 可执行文件（`vulkan_resize_swapchain_rebuild.exe` 由 `source/resize_swapchain_rebuild/vulkan/main.cpp` 等真实源链接，无占位符），在门禁 `verify.ps1` 及其 `--resize-test` 日志中实测。

| 检查项 | Vulkan 结果 |
| --- | --- |
| 构建（`build.bat clean zhmgr`） | PASS —— exit 0，20 个可执行文件；`vulkan_resize_swapchain_rebuild.exe` 由真实源链接，无占位符 |
| `--frames 120` | exit 0；`[ERROR]` 0；`[WARN]` 1（白名单 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报）；`[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `--resize-test --resize-out-dir <dir>` | exit 0；`[ERROR]` 0；`[WARN]` 4（初始创建 + 3 次重建，均为同一白名单误报）；`Rendered 40 frames in total`；4/4 阶段 PASS；3 条 `[resize] swap chain rebuilt: ...` 日志（960x540、1600x900、1280x720），每条都是 `3 images, oldSwapchain handover`；没有 `VK_SUBOPTIMAL_KHR` / `VK_ERROR_OUT_OF_DATE_KHR` 恢复触发 |
| 阶段 1/4 — 1280x720 | 后台缓冲实际 1280x720，viewport 1280x720；self-test PASS —— **165738** 个像素与清屏色不同；`resize_1280x720.ppm` 2,764,816 字节 |
| 阶段 2/4 — 960x540 | 后台缓冲实际 960x540，viewport 960x540；self-test PASS —— **91549** 个像素与清屏色不同；`resize_960x540.ppm` 1,555,215 字节 |
| 阶段 3/4 — 1600x900 | 后台缓冲实际 1600x900，viewport 1600x900；self-test PASS —— **255677** 个像素与清屏色不同；`resize_1600x900.ppm` 4,320,016 字节 |
| 阶段 4/4 — 1280x720 | 后台缓冲实际 1280x720，viewport 1280x720；self-test PASS —— **159560** 个像素与清屏色不同；`resize_1280x720.ppm` 2,764,816 字节（与阶段 1 同名；阶段 4 覆盖它） |
| 阶段汇总 | `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |
| 冻结帧（`--frames 30 --freeze-time 0.723 --screenshot ... --self-test`） | exit 0；`[ERROR]` 0；`[WARN]` 1（白名单）；self-test PASS —— **170120** 个像素与清屏色不同；1280x720 PPM 2,764,816 字节；SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121`；**与 D3D12 冻结 PPM 逐字节一致**（SHA-256 相同） |
| `--resize-test` 日志不变量 | 每个阶段日志的 `back buffer actual` = 期望尺寸 = `viewport` = 报告的 swap chain extent；`[resize] swap chain rebuilt:` 出现在 960x540、1600x900 和 1280x720 |
| 门禁（`pwsh scripts/verify.ps1 -BuildTag zhmgr`） | 目标行 PASS；功能检查 PASS：exit 0、零 `[ERROR]`、4 stage(s) / 25 resize record(s) |

阶段像素数在运行间不是确定的，因为 `time` 是真实墙钟；门禁内相同脚本运行给出不同计数（相同尺寸、相同 PASS）。只有冻结时间运行（`--freeze-time 0.723`）可逐位复现，并且与 D3D12 完全一致。

当前 master 门禁（截至 master@9d23930，2026-12-29 实测；`build.bat clean snap` + `pwsh scripts/verify.ps1 -BuildTag snap -SkipBuild`）：`VERIFY OK, 20 target(s) 20 PASS, 9 pair(s) 9 PASS, 2 functional check(s) 2 PASS`。计数口径：20 个目标 = 10 对 demo × 2 后端；9 个像素对 = 除本 demo（仅功能检查）外的所有 demo；2 个功能检查 = 本 demo 的 resize 四阶段（按 demo 计 1 个）+ `compute_buffer_readback` 负向对照（计 1 个），不按后端行计 4 个。详见 [verification.md](verification.md)。

各阶段像素数不同是因为立方体随 `time` 持续旋转：960x540 阶段的像素数约为 1280x720 阶段的四分之一（总像素 518,400 对 921,600），两个 1280x720 阶段在不同动画相位捕获，所以非清屏像素数不同。冻结运行（`--freeze-time 0.723`）固定了相位，因此与 `depth_test` 冻结帧一致（170120 个非清屏像素）。

## 踩坑

- **只改 viewport 而不调用 `ResizeBuffers`** —— 症状：窗口变大/变小时立方体拉伸或模糊，D3D12 调试层报告 viewport/scissor 或深度缓冲与渲染目标不匹配。原因：后台缓冲和深度缓冲仍是旧像素尺寸；viewport 只是动态状态。修复：释放 RTV/后台缓冲，调用 `ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)`，获取新后台缓冲并重建 RTV + 深度缓冲/DSV + viewport/scissor/投影。
- **在 `WaitForGpu()` 之前释放后台缓冲或 RTV** —— 症状：`ResizeBuffers` 返回 `DXGI_ERROR_INVALID_CALL`（一条 `[resize] ... failed` `[ERROR]` 行）或画面出现垃圾 / 设备被移除。原因：`kFramesInFlight = 2` 时 GPU 可能仍在执行引用旧后台缓冲、RTV 和深度缓冲的命令列表；存在引用时 DXGI 拒绝 resize，而在 GPU 使用期间释放属于释放后使用。修复：先调用 `WaitForGpu()` 再释放引用；深度缓冲/DSV 只在 `context.Resize()` 返回后释放。绝不忽略失败的 `ResizeBuffers` `HRESULT` —— 记录日志并抛出。
- **最小化时向 `ResizeBuffers` 传 0x0** —— 症状：用户点击最小化时调试层报错或崩溃；宽或高为 0 的 `ResizeBuffers` 非法。原因：Windows 发送 `wParam = SIZE_MINIMIZED`、客户区 0x0 的 `WM_SIZE`。修复：在窗口过程识别 `SIZE_MINIMIZED` 并跳过重建，保留最后一个有效 swap chain/深度缓冲，并在 `demo.Resize` 与 `Context::Resize` 两处独立保护 `width <= 0 || height <= 0`。
- **拖拽时每次 `WM_SIZE` 都重建 swap chain** —— 症状：拖拽时窗口边框卡顿或闪烁；调整大小感觉“卡住”。原因：模态移动/调整循环持续发出 `WM_SIZE`，每个像素都执行完整的 `WaitForGpu` + `ResizeBuffers` + 深度重建代价过高。修复：`WM_ENTERSIZEMOVE` 设置 `m_inSizeMove`；拖拽期间只记住待处理尺寸；在 `WM_EXITSIZEMOVE` 提交一次（非拖拽的 `WM_SIZE` 如最大化/还原立即提交）。
- **resize 时重建 PSO、root signature、顶点/索引缓冲或着色器** —— 症状：每次 resize 帧时间尖峰；日志显示重复的 `CreateGraphicsPipelineState` / 着色器加载。原因：把 resize 当作“重建渲染器”。这些对象都不依赖像素尺寸：PSO 捕获格式/状态/着色器/采样数，viewport 和 scissor 是动态状态，`mvp` 是每帧常量，立方体网格位于模型空间。修复：只创建一次（日志打印 `PSO created once from depth_test shaders ...; it has no size dependency and is reused across ResizeBuffers`），resize 时只重建 swap-chain 后台缓冲/RTV、深度缓冲/DSV、viewport、scissor 和投影宽高比。
- **留下硬编码的 1280x720 viewport 或固定 16:9 投影宽高比** —— 症状：resize 后立方体被画到角落或被裁剪（调试层：viewport/scissor 超出渲染目标），或在非 16:9 窗口尺寸下立方体拉伸。原因：viewport/scissor/投影在启动时只计算一次。修复：每帧从 `context.Width()/Height()` 计算 `viewport`、`scissor` 和 `aspect = width / height`（本 demo 在 `RenderFrame` 中做，而不仅在 `Resize` 中）。
- **陈旧的深度/DSV 和捕获资源** —— 症状：resize 后把旧 DSV 绑定到新尺寸 RTV 导致验证错误，或捕获回读 footprint 错误 / PPM 损坏。原因：深度缓冲/DSV 和捕获回读 footprint 都是按旧 extent 创建的。修复：`RebuildDepthTarget` 重置 `m_dsvHeap` 和 `m_depthBuffer` 并按新尺寸重建两者；`Context::Resize` 丢弃 `m_captureReadback`/footprint/捕获数据，重置捕获命令列表/分配器，使下一次捕获按新尺寸分配。Vulkan 同理：demo 按新 extent 重建深度 `VkImage`/视图，`DestroyCaptureResources()` 释放 staging 缓冲和每图像 `captureDone` 信号量，使 `EnsureCaptureResources()` 按新尺寸重新分配。
- **以为 resize 会重置深度缓冲状态** —— 症状：如果你像仍在拷贝状态那样把全新深度缓冲从 `DEPTH_WRITE` 转换，或期待旧深度缓冲的转换，会出现调试层状态提升/屏障混乱。原因：新深度纹理直接以 `D3D12_RESOURCE_STATE_DEPTH_WRITE` 和 `D3D12_CLEAR_VALUE` 为 `1.0f` 创建；它从不离开 `DEPTH_WRITE`。修复：每帧绑定并 `ClearDepthStencilView`；本 demo 不需要显式深度转换。
- **以为 `--resize-test` 的两个 1280x720 阶段会产生两个不同文件** —— 症状：测试后只有一个 `resize_1280x720.ppm`；其非清屏像素数匹配阶段 4 而非阶段 1。原因：两个阶段都写 `resize_1280x720.ppm`；后面的阶段覆盖前面的。修复：如果需要两者，可依赖阶段 1 的日志尺寸/self-test 计数，或修改测试在阶段间复制文件以保留两张图像。
- **以为 Vulkan 在这里与 D3D12 行为相同** —— 不存在 `ResizeBuffers`；swap chain 用 `vkCreateSwapchainKHR` + `oldSwapchain` 交接重建，旧视图/framebuffer/每图像信号量必须在新链存在之后、旧链销毁之前销毁（`VkImageView` 不能比它的 `VkSwapchainKHR` 活得更久）。`VkFramebuffer` 和深度 `VkImage` 绑定 extent 必须重建；`VkRenderPass` 只含格式因此保留（实测 —— 验证层跨四个尺寸沉默），`VkPipeline` 因为 viewport/scissor 是动态状态而保留。呈现可能返回 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`；`VkContext` 通过 `Resize()` 使用的同一 `RebuildSwapChain` 核心吞掉两者（acquire 有界重试，下一 `BeginFrame` 延迟重建）。
- **请求 Win32 窗口并不具备的 Vulkan swap chain extent** —— 症状：`[resize] size mismatch after rebuild: requested 960x540, swap chain reports 1280x720`；阶段以旧 1280x720 帧失败。原因：Windows surface 上 `caps.maxImageExtent == caps.currentExtent`（窗口客户区），请求 extent 会被钳回窗口尺寸。修复：先调整真实窗口（在 `context.Resize()` 之前调用 `glfwSetWindowSize(window->Native(), width, height)`）；`SetWindowPos` 同步派发 `WM_SIZE`，因此 `vkCreateSwapchainKHR` 运行时 surface extent 已匹配，挂起的 `ConsumeResizeRequest` 在下一帧成为同尺寸无操作。
- **忘记 Vulkan 每图像信号量跟随图像数量** —— `m_renderFinished`（以及捕获的 `m_captureDone`）每个 swap chain 图像一个。重建后新链可能报告不同图像数量；按新 `m_swapchainImages.size()` 销毁并重建 `m_renderFinished` 并重置 `m_imagesInFlight`，否则下一帧会用已不存在图像对应的信号量提交。本次实测每个阶段都报告 3 张图像。