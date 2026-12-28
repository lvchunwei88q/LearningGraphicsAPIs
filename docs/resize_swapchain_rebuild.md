# `resize_swapchain_rebuild` — resize the window and rebuild exactly the resources the new size owns

What you will see: the `depth_test` rotating color cube, now in a **resizable** window. Resize the
window (or run the scripted `--resize-test`) and the cube stays centred and undistorted at every
size: the swap-chain back buffers, RTVs, depth buffer/DSV, viewport, scissor and projection aspect
follow the new client size, while the PSO, root signature, vertex/index buffers and shaders are
created once and never rebuilt.
Targets: `d3d12_resize_swapchain_rebuild`, `vulkan_resize_swapchain_rebuild` (Vulkan target is a
placeholder until the Vulkan pass lands) — HLSL: `shaders/depth_test.hlsl` (reused unchanged, not
copied) — Sources: `source/resize_swapchain_rebuild/d3d12/`,
`source/resize_swapchain_rebuild/vulkan/` (pending), shared resize hooks in `source/common/`.

> **Status:** D3D12 is implemented and verified; the Vulkan side is still a placeholder target.
> The [Vulkan comparison](#vulkan-comparison-pending-vulkan-implementation) is written from the
> agreed contract and is explicitly **not verified yet** — it must be re-checked and corrected when
> the Vulkan side lands.

## Overview

Every previous demo created its swap chain, render targets and depth buffer once, for one fixed
1280x720 window. That stops being true the moment the user drags the window border, maximizes the
window, minimizes and restores it, or moves the window to a monitor with a different DPI. The
window's client area changes; the swap chain's back buffers still have the old pixel dimensions;
the RTVs still point at those old back buffers; the depth buffer and its DSV still have the old
extent; the viewport, scissor and projection still describe the old aspect ratio.

The question this demo answers is: **when the window size changes, which pieces must be rebuilt,
and which must not be?**

The answer is not "rebuild everything". It is a short, explicit list:

- **Size-dependent GPU resources must be rebuilt:** swap-chain back buffers (via
  `ResizeBuffers`), their RTVs, the depth buffer and its DSV, plus the per-frame dynamic state
  viewport, scissor and projection aspect.
- **Size-independent objects must be kept:** PSO (`m_pipelineState`), root signature
  (`m_rootSignature`), cube vertex/index buffers (`m_vertexBuffer` / `m_indexBuffer`), shaders
  (`depth_test.vs.cso` / `depth_test.ps.cso`) and the per-slot command allocators. None of them
  encode pixel dimensions.

The second half is the part beginners get wrong: recreating size-independent objects (especially a
graphics PSO) on every resize is a common performance accident. The PSO is compiled once at startup
and keeps working after `ResizeBuffers`; only the things that actually own pixels are recreated.

The scene is deliberately the `depth_test` cube — the lesson is the rebuild lifecycle, not a new
rendering feature. `shaders/depth_test.hlsl` is reused unchanged through `REUSE_SHADER_SET depth_test`
in `CMakeLists.txt`.

## What you see

Start the D3D12 executable:

```powershell
.\out\vega\debug\bin\d3d12_resize_swapchain_rebuild.exe
```

A resizable 1280x720 window opens with the same dark background, same camera and same rotating
multicolored cube as `depth_test`. Dragging the window border stretches the last presented frame
while the mouse is held (no swap-chain rebuild during the drag); when the border is released, the
next frame is rendered at the new size and the cube is centred without stretching. Maximizing,
restoring and minimizing/restoring also end with a correctly sized frame.

The automated script `--resize-test` steps through four sizes, 10 frames each, without touching the
mouse:

```text
initial 1280x720 -> 960x540 -> 1600x900 -> 1280x720
```

Each stage on its 10th frame captures the back buffer before `Present`, verifies that the captured
image's dimensions equal the requested size and `context.Width()/Height()`, checks that the frame is
not blank (self-test: pixels whose summed channel difference from the corner clear color is > 24),
and writes a PPM file. The log proves that the sizes really changed, for example:

```text
[resize-test] script: 1280x720 x10 frames -> resize 960x540 -> x10 -> resize 1600x900 -> x10 -> resize 1280x720 -> x10 -> exit
[resize-test] stage 1/4 1280x720: back buffer actual 1280x720, viewport 1280x720, self-test PASS: 167161 pixels differ from clear color
[resize-test] scripted resize (same Resize() path as WM_SIZE/WM_EXITSIZEMOVE): -> 960x540
[resize] back buffers now 960x540, viewport 960x540 (RTV heap recreated, 2 buffers)
[resize] depth target rebuilt: 960x540 D32_FLOAT + DSV (keep depth in DEPTH_WRITE; clear to 1.0 every frame)
[resize] viewport/scissor updated to 960x540, depth target 960x540 recreated; PSO, root signature and vertex/index buffers kept (size-independent)
[resize-test] stage 2/4 960x540: back buffer actual 960x540, viewport 960x540, self-test PASS: 94625 pixels differ from clear color
...
[resize-test] finished: 4 sizes x 10 frames verified, result=PASS
[INFO] Rendered 40 frames in total
```

The scene itself never changes: `world = Multiply(RotateY(angle), RotateX(angle * 0.6f))`, the same
`LookAt({2.6f, 2.0f, 3.4f}, ...)`, the same `Perspective(0.9f, aspect, 0.1f, 100.0f)` — except that
`aspect = width / height` is computed from the **current** back-buffer size every frame. The three
scripted sizes all happen to be 16:9, so the cube keeps the same proportions in the automated run;
for any manual drag to a non-16:9 aspect the projection follows the window and the cube still keeps
square pixel proportions instead of stretching.

## The rebuild list

This is the core table of the demo. "Must rebuild" means the object owns pixel storage or encodes
the old extent; "keep" means it is size-independent and survives `ResizeBuffers`.

| Piece | Size-dependent? | On resize | D3D12 calls in this demo | Why |
| --- | --- | --- | --- | --- |
| Swap-chain back buffers | **Must rebuild** | Recreated | `WaitForGpu()` → release old refs → `m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)` → `GetBuffer(i, ...)` for `i = 0..kFramesInFlight-1` | Back buffers are the presented pixel surfaces. `ResizeBuffers` allocates new ones with the new `width`/`height`; keeping the old ones would present a stale-size image. |
| RTV descriptor heap + RTVs | **Must rebuild** | Recreated | `m_rtvHeap.Reset()`, `CreateDescriptorHeap` (`D3D12_DESCRIPTOR_HEAP_TYPE_RTV`, `NumDescriptors = kFramesInFlight`), `GetDescriptorHandleIncrementSize`, `CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, RTV(i))` | An RTV is a descriptor that points at a specific back-buffer resource and view. Releasing the back buffers invalidates the old RTVs; the heap and descriptors are rebuilt after the new buffers are fetched. |
| Depth buffer (`D32_FLOAT`) | **Must rebuild** | Recreated | In `ResizeSwapchainResources::RebuildDepthTarget`: `m_dsvHeap.Reset()`, `m_depthBuffer.Reset()`, `CreateCommittedResource` with `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL`, `D3D12_RESOURCE_STATE_DEPTH_WRITE`, `D3D12_CLEAR_VALUE` depth `1.0f` | A texture's `Width`/`Height` are fixed at creation. A 1280x720 depth buffer cannot be bound as the depth target for a 960x540 RTV; the debug layer reports a mismatch. |
| DSV heap + DSV | **Must rebuild** | Recreated | `CreateDescriptorHeap` (`D3D12_DESCRIPTOR_HEAP_TYPE_DSV`, `NumDescriptors = 1`), `CreateDepthStencilView(m_depthBuffer.Get(), &dsvDesc, DsvHandle())` with `D3D12_DSV_DIMENSION_TEXTURE2D` | The DSV descriptor references the old depth texture; both the heap and the descriptor are replaced together with the depth buffer. |
| Viewport | **Must rebuild** | Per frame | `RSSetViewports(1, &viewport)` with `D3D12_VIEWPORT{0, 0, (float)width, (float)height, 0, 1}`, `width = context.Width()`, `height = context.Height()` | Viewport is dynamic command-list state. Leaving it at 1280x720 after shrinking the window puts it outside the render target and trips debug-layer validation; after enlarging, the scene would occupy only a corner. |
| Scissor rect | **Must rebuild** | Per frame | `RSSetScissorRects(1, &scissor)` with `D3D12_RECT{0, 0, (LONG)width, (LONG)height}` | Same as viewport: it is dynamic state sized to the current render target. |
| Projection aspect | **Must rebuild** | Per frame | `const float aspect = (float)width / (float)height; common::Perspective(0.9f, aspect, 0.1f, 100.0f)` | The viewport is measured in pixels, so the projection must use the new width/height to keep the cube's pixel proportions. The three scripted sizes are all 16:9 (so a stale 16:9 aspect happens to look right there), but any manual resize to another aspect would stretch the cube without this update. The aspect comes from `context.Width()/Height()` every frame. |
| **PSO** (`m_pipelineState`) | **Keep** | **Not rebuilt** | Created once by `CreateGraphicsPipelineState` in `ResizeSwapchainResources::CreatePipelineState`; log: `PSO created once from depth_test shaders (...); it has no size dependency and is reused across ResizeBuffers` | A graphics PSO captures shader bytecode, input layout, rasterizer/depth/blend state, sample count and RTV/DSV **formats** — not pixel dimensions. Viewport/scissor are dynamic state; `mvp` is a per-frame root constant. Recreating a PSO per drag frame is expensive and pointless. |
| **Root signature** (`m_rootSignature`) | **Keep** | **Not rebuilt** | Created once with `D3D12SerializeRootSignature` + `CreateRootSignature`: one `D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS` (`b0`, `Num32BitValues = 16`, `D3D12_SHADER_VISIBILITY_VERTEX`, `D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`) | Root signature describes binding layout, not resource size. It is bound per frame with `SetGraphicsRootSignature`. |
| **Vertex + index buffers** | **Keep** | **Not rebuilt** | Upload-heap `CreateCommittedResource` buffers created once in `CreateBuffers`; views `CubeVertexBufferView()` / `CubeIndexBufferView()`; bound every frame via `IASetVertexBuffers` and `IASetIndexBuffer` | The cube geometry is 8 `VertexPC` vertices (24 bytes each) and 36 `uint16` indices. Its coordinates are in model space; resizing changes the projection, not the mesh. |
| **Shaders** (`depth_test.vs.cso` / `.ps.cso`) | **Keep** | **Not rebuilt** | `common::LoadBinaryFile(SHADER_DIR "/depth_test.vs.cso")` / `".ps.cso"` loaded once in `CreatePipelineState`; no shader compilation at runtime | Shader bytecode has no window-size constants. The HLSL is shared with `depth_test` via `REUSE_SHADER_SET depth_test` in CMake; no copy of `depth_test.hlsl` exists under this demo. |
| **Command list / allocators** | **Keep** | **Not rebuilt** | `m_cmdList` created once with `CreateCommandList(..., m_context->AllocatorOf(0), ...)`; `BeginRecording(slot)` calls `Reset(m_context->AllocatorOf(slot), nullptr)` each frame | Command memory is sized by the API, not by pixel count; old allocators are reused after `WaitForGpu()`. |
| Capture readback resources | **Invalidated** | Dropped and re-created lazily | `Context::Resize` resets `m_captureCmdList`, `m_captureAllocator`, `m_captureReadback`, clears `m_capturedRgba`, `m_captureFootprint`, `m_captureTotalBytes`, `m_captureWidth`, `m_captureHeight`, `m_hasCapture`, `m_captureRequested` | The readback buffer/footprint was computed for the old back-buffer dimensions. Dropping it makes the next `CaptureBackBuffer` allocate for the new size instead of reading a wrong-sized image. |

**Why "what not to rebuild" matters more than "what to rebuild".** The must-rebuild list is small
and cheap: one `ResizeBuffers`, a few descriptor views, one depth texture. The graphics PSO is the
expensive object; it compiles shaders and validates the full pipeline state. A naive "resize means
recreate the whole renderer" implementation calls `CreateGraphicsPipelineState` on every
`WM_SIZE`, freezing the drag and risking state leaks. Because this demo keeps the PSO, root
signature, vertex/index buffers and shaders alive across resize, the log shows the PSO creation
message exactly once, before the first frame, and never again after a size switch.

### The D3D12 resize order inside `Context::Resize`

`d3d12::Context::Resize(UINT width, UINT height)` is the shared context-level path:

1. `width == 0 || height == 0` → log `[resize] zero-size request %ux%u (minimized) -> skip swap chain rebuild; keeping %ux%u`, return `false`. Nothing is released or resized.
2. `width == m_width && height == m_height` → log `[resize] request %ux%u equals current size -> nothing to rebuild`, return `false`.
3. `WaitForGpu()` — make the GPU idle and wait for every in-flight command list/fence.
4. Drop capture resources (listed in the table above).
5. `m_rtvHeap.Reset()`; reset every `m_backBuffers[i]` — all references to the old back buffers must be gone before `ResizeBuffers`.
6. `const HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)`.
   - `BufferCount = 0`: keep `kFramesInFlight` (2) buffers.
   - `DXGI_FORMAT_UNKNOWN`: keep the existing format (`Context::kBackBufferFormat`).
   - `Flags = 0`: keep the swap chain's creation flags (none); passing flags that do not match the swap chain creation fails.
   - If `FAILED(hr)`: log `[resize] IDXGISwapChain::ResizeBuffers(0, %u, %u, UNKNOWN, 0) failed: 0x%08X` and call `HR(hr)` so the failure is thrown to `DemoRunner` and turns into a non-zero exit — never ignored.
7. Update `m_width = width; m_height = height`.
8. Recreate the RTV heap and descriptors: `CreateDescriptorHeap` (`D3D12_DESCRIPTOR_HEAP_TYPE_RTV`, `NumDescriptors = common::kFramesInFlight`), `GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)`, `GetBuffer(i, ...)`, `CreateRenderTargetView`.
9. Log `[resize] back buffers now %ux%u, viewport %ux%u (RTV heap recreated, %u buffers)` and return `true`.

Then `ResizeSwapchainDemo::Resize` calls `m_resources.RebuildDepthTarget(context.Device(), context.Width(), context.Height())` for the depth buffer + DSV, checks that `context.Width()/Height()` equals the requested size (a mismatch logs `[resize] size mismatch after rebuild...` and marks the test failed), and logs
`[resize] viewport/scissor updated to %ux%u, depth target %ux%u recreated; PSO, root signature and vertex/index buffers kept (size-independent)`.

The new depth buffer starts in `D3D12_RESOURCE_STATE_DEPTH_WRITE` and is cleared to `1.0f` by `ClearDepthStencilView` every frame; because it stays in `DEPTH_WRITE` for its whole life, no depth state transition is needed in the per-frame command list.

## Lifecycle

### Normal resize path: Window subclass → DemoRunner → `Resize`

Only this demo opts into a resizable window: `ResizeSwapchainDemo` declares
`static constexpr bool kResizableWindow = true;`. `DemoRunner` detects it with a `requires` check
and calls `Window::Create(..., /*resizable=*/true)`. Every other demo keeps the old fixed-size
window and never sees resize messages.

`Window::Create` sets `glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API)` and
`glfwWindowHint(GLFW_RESIZABLE, resizable ? GLFW_TRUE : GLFW_FALSE)`. When `resizable` is true it:

1. Gets the native `HWND` with `glfwGetWin32Window(m_window)`.
2. Registers `WindowRegistry()[hwnd] = this` (an HWND → `Window*` map kept in `Window.cpp`).
3. Subclasses the GLFW window procedure:
   `m_prevWndProc = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, &Window::SubclassProc)`.
   `Window::SubclassProc` looks up the `Window*`, calls `HandleNativeMessage(msg, wParam, lParam)`,
   then chains to the original procedure with `CallWindowProcW(m_prevWndProc, hwnd, msg, wParam, lParam)`.
   The destructor restores `m_prevWndProc` and erases the map entry before `glfwDestroyWindow`.

`HandleNativeMessage` implements the three-message lifecycle:

| Win32 message | What `Window` does | Why |
| --- | --- | --- |
| `WM_ENTERSIZEMOVE` | `m_inSizeMove = true` | The user grabbed the border or title bar. From now until release, the modal move/resize loop sends `WM_SIZE` continuously; rebuilding on each one would stall the drag. |
| `WM_SIZE` while `m_inSizeMove` is true | Reads `LOWORD(lParam)` / `HIWORD(lParam)` into `m_pendingWidth` / `m_pendingHeight` only; does **not** commit | Remember the latest size; keep rendering the old swap chain while Windows stretches the last presented frame. |
| `WM_EXITSIZEMOVE` | `m_inSizeMove = false; CommitPendingSize();` | Mouse released. Commit the last pending size **once**. `CommitPendingSize` skips if pending is `<= 0`, otherwise sets `m_resizeRequestWidth/Height`, `m_hasResizeRequest = true`, updates `m_width/m_height`, and logs `[window] resize committed: %dx%d -> pending swap chain rebuild`. |
| `WM_SIZE` when not in a drag (maximize, restore, programmatic `SetWindowPos`) | Records pending size and calls `CommitPendingSize()` immediately | No `WM_ENTERSIZEMOVE`/`WM_EXITSIZEMOVE` pair exists for these; otherwise maximize/restore would never rebuild. |
| `WM_SIZE` with `wParam == SIZE_MINIMIZED` | Sets `m_pendingWidth = 0; m_pendingHeight = 0;`, logs `[window] WM_SIZE SIZE_MINIMIZED -> keep current swap chain, defer resize` once, and breaks without committing | A minimized window reports a 0x0 client area. `ResizeBuffers` with 0 is invalid; the last valid back buffers stay bound and untouched. When the window is restored, a normal `WM_SIZE` with the restored size arrives and commits the rebuild. |

In the main loop, `DemoRunner` calls `window.PollEvents()`, then drains committed requests exactly
once per frame:

```cpp
int resizeWidth = 0;
int resizeHeight = 0;
while (window.ConsumeResizeRequest(resizeWidth, resizeHeight)) {
    demo.Resize(context, resizeWidth, resizeHeight);
}
```

`ConsumeResizeRequest` returns `true` once per committed size and clears `m_hasResizeRequest`.
`demo.Resize(context, width, height)` is the **same** entry point used by `--resize-test`; the
script never bypasses the rebuild path.

### Zero-size requests are guarded three times

A minimized window must never reach `ResizeBuffers` with a 0 width or height. The guards are layered:

1. `Window::HandleNativeMessage` treats `SIZE_MINIMIZED` as "record 0, log, do not commit".
2. `ResizeSwapchainDemo::Resize(context, width, height)` checks `width <= 0 || height <= 0`, stores
   `m_pendingWidth`/`m_pendingHeight`, logs
   `[resize] request %dx%d (minimized/zero size): deferred, keeping swap chain %ux%u and depth %ux%u`
   and returns without touching anything.
3. `d3d12::Context::Resize(width, height)` independently checks `width == 0 || height == 0` and
   returns `false` after logging the `[resize] zero-size request ...` message.

When a valid size arrives later (restore), the normal path commits it and rebuilds once.

### Why `WaitForGpu()` must come before releasing anything

Two frames are in flight (`common::kFramesInFlight = 2`). The GPU may still be executing the
command list for frame N-1 while the CPU handles a `WM_SIZE` for frame N. That command list still
references the old back buffers, the old RTVs and the old depth buffer / DSV. If the CPU resets the
RTV heap or releases the last reference to a back buffer at that moment:

- `IDXGISwapChain::ResizeBuffers` fails with `DXGI_ERROR_INVALID_CALL` ("existing references to
  the swap chain's buffers"), because DXGI requires every back-buffer reference to be released;
- even if it did not fail, the in-flight command list would use freed resources (use-after-free,
  device removal or a garbled frame).

`Context::Resize` calls `WaitForGpu()` first. Only after all command lists have finished does it
release the RTV heap and back buffers and call `ResizeBuffers`. The demo releases the old depth
buffer and DSV in `RebuildDepthTarget` **after** `context.Resize()` returns, so the same
GPU-idle guarantee covers the depth resources too.

### Why only changing the viewport is wrong

The viewport is one of the things that follows the new size, but it is not the pixel storage.
If you only call `RSSetViewports`/`RSSetScissorRects` with the new size and leave the swap chain
and depth buffer at 1280x720:

- the back buffers are still 1280x720, so `Present` scales that old image to the resized window —
  blurry or stretched;
- the RTV dimensions (1280x720) no longer match the new viewport/scissor (or the depth buffer),
  and the debug layer reports validation errors about the viewport/scissor or depth bounds;
- the depth buffer still has 1280x720 depth resolution, so the depth test does not match the new
  colour target.

`ResizeBuffers` is what actually reallocates the back-buffer pixel storage; the viewport, RTVs,
depth buffer/DSV and projection are all rebuilt around that new storage.

### The `--resize-test` state machine

`AppCommon` recognizes `--resize-test` and `--resize-out-dir <dir>` (also `--resize-out-dir=<dir>`).
In `DemoRunner`, after `demo.Init(context)`, a `requires` hook calls
`demo.ConfigureResizeTest(options.resizeTest, options.resizeOutDir, options.screenshotPath)`.
After each `DrawFrame`, `demo.IsFinished()` can end the loop early; at exit, `demo.ExitOk()` can
turn the process exit code non-zero.

In `ResizeSwapchainDemo.h`:

- `kResizeTestStageCount = 4`, `kResizeTestFramesPerStage = 10`,
  `kResizeTestSizes = {{1280, 720}, {960, 540}, {1600, 900}, {1280, 720}}`.
- `StepResizeTest` increments `m_frameInStage`; on the 10th frame of each stage it calls
  `context.RequestCapture()` **before** `RenderFrame`, so `Context::EndFrame` reads the back buffer
  after the command list finishes and before `Present`. It then calls
  `context.CancelCaptureRequest()` (one-shot capture) and runs `VerifyStage` + `AdvanceStage`.
- `VerifyStage` calls `context.CaptureBackBuffer(rgba, capturedW, capturedH)`, requires the captured
  width/height to equal both the expected script size and `context.Width()/Height()`, and calls
  `CountNonBackgroundPixels` (same `dr + dg + db > 24` criterion as `DemoRunner`'s self-test) to
  require `differing > 0`. It logs
  `[resize-test] stage %d/%d %dx%d: back buffer actual %ux%u, viewport %ux%u, self-test PASS: %zu pixels differ from clear color`
  and writes `resize_<W>x<H>.ppm`.
- `AdvanceStage` calls the same `Resize(context, targetWidth, targetHeight)` for the next size; after
  the fourth stage it sets `m_resizeTestDone = true` and logs
  `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` (or `FAIL`).
- `IsFinished()` returns `m_resizeTestEnabled && m_resizeTestDone`; `ExitOk()` returns
  `!m_resizeTestFailed`.
- PPM destination: `--resize-out-dir` if given; otherwise the parent directory of `--screenshot` if
  one was given; otherwise the current working directory. File name is
  `resize_<W>x<H>.ppm` (`P6\n<W> <H>\n255\n` header, RGB bytes converted from the captured RGBA).

## Vulkan comparison (pending Vulkan implementation)

> **PENDING — to be re-verified after the Vulkan side lands. Nothing in this section is verified
> yet.** The D3D12 side is implemented and tested; the Vulkan executable is currently a generated
> placeholder (`vulkan_resize_swapchain_rebuild`). The text below is the agreed contract for the
> Vulkan pass, not a report of a running Vulkan demo. Correct the API details and numbers here once
> the real Vulkan sources and tests exist.

The shared parts are already backend-neutral and are what the Vulkan demo plugs into:

- `Window::Create(..., resizable=true)` handles `WM_ENTERSIZEMOVE` / `WM_SIZE` /
  `WM_EXITSIZEMOVE` / `SIZE_MINIMIZED` exactly as above and exposes `ConsumeResizeRequest`.
- `AppOptions::resizeTest` / `resizeOutDir` parse `--resize-test` / `--resize-out-dir`.
- `DemoRunner` sees `static constexpr bool kResizableWindow = true`, calls
  `ConfigureResizeTest(options.resizeTest, options.resizeOutDir, options.screenshotPath)`, and after
  `PollEvents()` drains `window.ConsumeResizeRequest(w, h)` into `demo.Resize(context, w, h)`.
- `demo.IsFinished()` ends the scripted test; `demo.ExitOk()` decides the exit code.

What the Vulkan `Resize(context, width, height)` must do, following the same "rebuild only what owns
pixels" rule:

1. Zero-size / same-size requests: return early without touching the swap chain.
2. Wait for the GPU to be idle (`vkDeviceWaitIdle`, or wait all in-flight fences) so no command
   buffer or presentation operation still references the old swap-chain images.
3. Destroy size-dependent objects: per-image `VkFramebuffer`s, swap-chain `VkImageView`s, the depth
   `VkImage`/`VkImageView` (and its memory), and any object whose size is baked in.
4. Create a new swap chain with `vkCreateSwapchainKHR` using the new extent
   (`VkExtent2D{width, height}`) and surface capabilities; drain/retire the old `VkSwapchainKHR`.
5. Fetch the new images with `vkGetSwapchainImagesKHR`, create new `VkImageView`s, recreate the
   depth image/view and the framebuffers (and a render pass if its attachment size semantics depend
   on the extent; with dynamic rendering there is no render-pass object to rebuild).
6. Re-apply viewport/scissor to the new extent and compute the projection aspect from the new
   width/height.
7. Keep the size-independent objects: graphics pipeline (`VkPipeline`), pipeline layout, descriptor
   set layouts/sets, `depth_test` shader modules (`depth_test.vs.spv` / `depth_test.ps.spv`,
   `REUSE_SHADER_SET depth_test`), vertex/index `VkBuffer`s and the cube data.

### Why a Vulkan render pass may depend on size while a D3D12 PSO does not

On D3D12 the graphics PSO (`m_pipelineState`) stores shader bytecode, input layout, rasterizer,
depth/blend state, sample count and the RTV/DSV **formats** only. The render-target and depth
textures, their RTVs/DSVs and the viewport/scissor are separate objects or dynamic command-list
state, so the same PSO survives `ResizeBuffers` unchanged — this is why the D3D12 side keeps the PSO
and only rebuilds the size-bound resources.

On Vulkan, `VkPipeline` and `VkPipelineLayout` are likewise size-independent, but the classic
`VkRenderPass` + `VkFramebuffer` pair is not purely a format/state object: a `VkFramebuffer`
combines the render pass with concrete `VkImageView`s at a specific extent, and a `VkRenderPass`
encodes attachment formats, sample counts, load/store ops and layouts plus subpass dependencies;
if the implementation uses a render pass whose attachment size semantics, render-area-dependent
feedback layout or attachment-recreation logic depends on the old extent, that render pass and all
framebuffers must be recreated with the new extent. Using `VK_KHR_dynamic_rendering` removes the
`VkRenderPass`/`VkFramebuffer` objects from the resize equation (the pipeline stays, attachment
views and the render area are supplied at draw time), which matches the D3D12 model more closely.
**This paragraph is part of the pending contract and must be checked against the real Vulkan
implementation when it lands.**

### D3D12 ↔ Vulkan mapping (contract — pending verification)

| Step | D3D12 (verified) | Vulkan (contract, pending verification) |
| --- | --- | --- |
| Resize trigger | Win32 subclass `WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` → `ConsumeResizeRequest` → `demo.Resize` | Same shared `Window`/`DemoRunner` hook; `GLFW_RESIZABLE` window surface must be created with `VK_KHR_surface` + `VK_KHR_win32_surface`; framebuffer-size changes arrive through the same shared `ConsumeResizeRequest` |
| Wait for GPU | `WaitForGpu()` (fence waits for all in-flight command lists) | `vkDeviceWaitIdle(device)` or waiting all in-flight `VkFence`s / submitting to an idle queue |
| Swap-chain pixel storage | `IDXGISwapChain::ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)` | `vkCreateSwapchainKHR` with `VkSwapchainCreateInfoKHR.imageExtent = {width, height}` (after `vkDeviceWaitIdle`); old swap chain retired/destroyed after the new one is created and no images are acquired from it |
| Back-buffer views | `GetBuffer(i, ...)` + `CreateRenderTargetView` on a recreated RTV heap | `vkGetSwapchainImagesKHR` + `vkCreateImageView` (2D, `VK_IMAGE_ASPECT_COLOR_BIT`, swap-chain format) for each image |
| Depth buffer | Recreate `D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL` `D32_FLOAT` texture at the new width/height; recreate DSV heap/descriptor | Recreate a `VkImage` (depth format, `VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`, new `VkExtent2D`) + allocate/bind memory + `vkCreateImageView`; transition to depth-attachment layout as required by the render pass |
| Render targets bound per frame | No framebuffer object; `OMSetRenderTargets(1, &rtv, FALSE, &dsv)` each frame | `VkFramebuffer` per swap-chain image referencing the new color `VkImageView` and depth `VkImageView`; recreate all framebuffers after new views |
| Render pass / pipeline state | PSO (`CreateGraphicsPipelineState`) is size-independent and kept | `VkPipeline` and `VkPipelineLayout` are size-independent and kept; `VkRenderPass` may embed attachment size semantics — recreate it only if the existing one depends on the old extent (or use `VK_KHR_dynamic_rendering` so no render pass needs recreating) |
| Viewport / scissor / projection | `RSSetViewports` / `RSSetScissorRects` from `context.Width()/Height()`; `Perspective(0.9f, width / height, ...)` | `vkCmdSetViewport` / `vkCmdSetScissor` from the new `VkExtent2D` each frame; same projection aspect formula |
| Size-independent geometry and shaders | Cube VB/IB and root signature kept; `depth_test.vs.cso` / `depth_test.ps.cso` loaded once | Cube `VkBuffer`s (vertex/index) and descriptor sets kept; `depth_test.vs.spv` / `depth_test.ps.spv` created once from the shared HLSL |
| Out-of-date handling | `ResizeBuffers` failure returns `HRESULT` (e.g. `DXGI_ERROR_INVALID_CALL` if back-buffer references remain); `Present` can return device-removed/reset errors; this demo checks `ResizeBuffers` failure with `HR(hr)` and throws | Check `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` from `vkAcquireNextImageKHR` and `vkQueuePresentKHR` and rebuild the swap chain; recreate on suboptimal if the extent changed |
| Back-buffer capture for self-test | `Context::CaptureBackBuffer`: barrier back buffer to `COPY_SOURCE`, `CopyTextureRegion` into a readback buffer, map; footprint sized per capture | Copy the swap-chain image to a host-visible staging `VkBuffer` (`vkCmdCopyImageToBuffer`, needs `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` on the swap-chain images) or render into an offscreen copyable image first; check the swap-chain image usage flags in `VkContext.cpp` — if `VK_IMAGE_USAGE_TRANSFER_DST_BIT` is missing, do not assume a resolve/copy into a swap-chain image works; coordinate any `VkContext` change with the manager |
| Scripted `--resize-test` | 4 stages x 10 frames: `{1280x720, 960x540, 1600x900, 1280x720}`; one-shot capture on the 10th frame; PPM `resize_<W>x<H>.ppm` | Same four sizes and 10 frames per stage; call the same `Resize()` method between stages; verify back-buffer dimensions and non-background pixels; log `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |

The functional gate (`scripts/verify.ps1`) does not compare these two backends pixel by pixel while
the windows are mid-resize: it runs `--resize-test` on each available target and requires exit code
0, zero `[ERROR]` lines and at least three resize records per target. Until the Vulkan target is
implemented, the Vulkan placeholder cannot satisfy that check.

## Code map + run & verify

### Code map

| File | Role |
| --- | --- |
| `source/common/Window.h`, `source/common/Window.cpp` | `Window::Create(..., bool resizable=false)`; Win32 subclass of the GLFW `HWND` (`WindowRegistry`, `SubclassProc`, `HandleNativeMessage`); `WM_ENTERSIZEMOVE` / `WM_SIZE` / `WM_EXITSIZEMOVE` / `SIZE_MINIMIZED`; `CommitPendingSize`, `ConsumeResizeRequest`; destructor restores the previous WndProc. |
| `source/common/AppCommon.h`, `source/common/AppCommon.cpp` | `AppOptions::resizeTest`, `AppOptions::resizeOutDir`; parsing `--resize-test`, `--resize-out-dir <dir>` / `--resize-out-dir=<dir>`. |
| `source/common/DemoRunner.h` | Detects `Demo::kResizableWindow`; calls `ConfigureResizeTest`; drains `window.ConsumeResizeRequest` into `demo.Resize(context, width, height)` after `PollEvents`; supports `IsFinished()` early exit and `ExitOk()` exit code. Other demos compile the hooks away via `if constexpr (requires ...)`. |
| `source/common/d3d12/D3D12Context.h`, `.cpp` | `Context::Resize(UINT width, UINT height)`: zero/same-size guards, `WaitForGpu()`, drops capture resources, releases RTV heap/back buffers, calls `ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)`, recreates RTV heap + back buffers + RTVs, updates `m_width/m_height`. Also `CancelCaptureRequest()` for the one-shot registration capture. |
| `source/resize_swapchain_rebuild/d3d12/main.cpp` | Thin entry point: `common::RunDemo<d3d12::Context, demo::ResizeSwapchainDemo>(argc, argv, "D3D12 Resize Swap Chain Rebuild")`. |
| `source/resize_swapchain_rebuild/d3d12/ResizeSwapchainResources.h` | One-time size-independent setup: root signature (b0 16 DWORDs), cube `VertexPC` VB/IB, PSO from shared `depth_test.vs.cso` / `depth_test.ps.cso`, command list; `RebuildDepthTarget(device, width, height)` for the size-dependent `D32_FLOAT` depth buffer + DSV. |
| `source/resize_swapchain_rebuild/d3d12/ResizeSwapchainDemo.h` | `kResizableWindow = true`; `kResizeTestStageCount` / `kResizeTestFramesPerStage` / `kResizeTestSizes`; `ConfigureResizeTest`; the single `Resize(context, width, height)` entry point; `RenderFrame`; `StepResizeTest` / `VerifyStage` / `CountNonBackgroundPixels` / `WriteStagePpm` / `AdvanceStage`; `IsFinished` / `ExitOk`. |
| `CMakeLists.txt` | `add_graphics_demo(resize_swapchain_rebuild ...)` with `REUSE_SHADER_SET depth_test`; D3D12 sources plus `VULKAN_SOURCES ${RESIZE_SWAPCHAIN_VULKAN_SOURCES}`. If `source/resize_swapchain_rebuild/vulkan/main.cpp` does not exist yet, CMake generates `resize_swapchain_rebuild_vulkan_placeholder.cpp` in the build tree only (never committed); once that file exists, a reconfigure globs the Vulkan sources. |
| `shaders/depth_test.hlsl` | Reused unchanged; no `shaders/resize_swapchain_rebuild.hlsl` exists. |
| `README.md`, `docs/learning-path.md` | Index row and status board entry for this demo. |

### Build and run

```powershell
.\build.bat clean vega
.\out\vega\debug\bin\d3d12_resize_swapchain_rebuild.exe --frames 120
.\out\vega\debug\bin\d3d12_resize_swapchain_rebuild.exe --resize-test --resize-out-dir capture
.\out\vega\debug\bin\d3d12_resize_swapchain_rebuild.exe --frames 30 --freeze-time 0.723 --screenshot capture\resize_frozen.ppm --self-test
```

Manual test: drag the window border (watch the log commit once on mouse release), maximize/restore
(non-drag `WM_SIZE` commits immediately), minimize and restore (minimized `SIZE_MINIMIZED` is
skipped; restore rebuilds once).

### Verification (D3D12 — measured)

These numbers come from the D3D12 executable built on `master` at commit `e855490` with
`build.bat clean vega` (85 steps, exit 0) and a later incremental `build.bat vega` (exit 0).

| Check | D3D12 result |
| --- | --- |
| Build (`build.bat clean vega`) | PASS — exit 0, 18 executables; `d3d12_resize_swapchain_rebuild.exe` linked from real sources; `vulkan_resize_swapchain_rebuild.exe` is the generated placeholder |
| `--frames 120` | exit 0; `[ERROR]` 0; `[WARN]` 0; ends with `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` |
| `--resize-test --resize-out-dir capture` | exit 0; `[ERROR]` 0; `[WARN]` 0; `Rendered 40 frames in total`; 4/4 stages PASS; 3 `[resize] back buffers now ...` rebuild logs (960x540, 1600x900, 1280x720) |
| Stage 1/4 — 1280x720 | back buffer actual 1280x720, viewport 1280x720; self-test PASS — **167161** pixels differ from clear color; `resize_1280x720.ppm` 2,764,816 bytes |
| Stage 2/4 — 960x540 | back buffer actual 960x540, viewport 960x540; self-test PASS — **94625** pixels differ from clear color; `resize_960x540.ppm` 1,555,215 bytes |
| Stage 3/4 — 1600x900 | back buffer actual 1600x900, viewport 1600x900; self-test PASS — **266399** pixels differ from clear color; `resize_1600x900.ppm` 4,320,016 bytes |
| Stage 4/4 — 1280x720 | back buffer actual 1280x720, viewport 1280x720; self-test PASS — **163058** pixels differ from clear color; `resize_1280x720.ppm` 2,764,816 bytes (same filename as stage 1; stage 4 overwrites it) |
| Stage summary | `[resize-test] finished: 4 sizes x 10 frames verified, result=PASS` |
| Frozen frame (`--frames 30 --freeze-time 0.723 --screenshot ... --self-test`) | exit 0; `[ERROR]` 0; `[WARN]` 0; self-test PASS — **170120** pixels differ from clear color; 1280x720 PPM 2,764,816 bytes; SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121` (two runs identical); PNG visual check: cube centred, square proportion, no stretching; the 1600x900 stage PNG has the same undistorted cube |
| `--resize-test` log invariant | each stage logs `back buffer actual` = expected size = `viewport`; `[resize] back buffers now` appears for 960x540, 1600x900 and 1280x720 |
| Native `WM_*` path (manual Win32 message test) | `WM_ENTERSIZEMOVE` → `WM_SIZE(960, 540)` → `WM_EXITSIZEMOVE`: one `[window] resize committed: 960x540 -> pending swap chain rebuild`, one `[resize] back buffers now 960x540, viewport 960x540 ...`, exit 0, 0 `[ERROR]` / 0 `[WARN]`; `WM_SIZE(SIZE_MINIMIZED)` logs `[window] WM_SIZE SIZE_MINIMIZED -> keep current swap chain, defer resize` and performs no rebuild, then restore `WM_SIZE(960, 540)` rebuilds once, exit 0, 0 `[ERROR]` / 0 `[WARN]` |
| Gate (`pwsh scripts/verify.ps1 -BuildTag vega`) | functional check: runs `--resize-test`, requires exit 0, zero `[ERROR]` lines and ≥ 3 resize records (`-MinResizeEvents 3`); the Vulkan placeholder target is expected to fail until the Vulkan implementation lands |

Vulkan column: **pending** — the Vulkan sources do not exist yet; `vulkan_resize_swapchain_rebuild`
is a placeholder that exits 0 immediately and writes no frames, so there are no Vulkan verification
numbers to report. Do not copy the D3D12 numbers into a Vulkan column until the Vulkan side is
implemented and measured.

The pixel counts differ between stages because the cube keeps rotating with `time`: the 960x540
stage covers roughly a quarter of the 1280x720 stage's pixel count (518,400 vs 921,600 total
pixels), and the two 1280x720 stages (stage 1 and stage 4) are captured at different animation
phases, so their non-clear pixel counts differ (167161 vs 163058) even though the frames have the
same dimensions. The frozen run (`--freeze-time 0.723`) fixes the phase and therefore matches the
`depth_test` frozen frame (170120 non-clear pixels).

## Pitfalls

- **Only changing the viewport instead of calling `ResizeBuffers`** — symptom: the cube stretches
  or turns blurry when the window grows/shrinks, and the D3D12 debug layer reports that the
  viewport/scissor or depth buffer does not match the render target. Cause: the back buffers and
  depth buffer still have the old pixel dimensions; the viewport is only dynamic state. Fix:
  release RTVs/back buffers, call `ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0)`, fetch
  new back buffers and recreate RTVs + depth buffer/DSV + viewport/scissor/projection.
- **Releasing back buffers or RTVs before `WaitForGpu()`** — symptom: `ResizeBuffers` returns
  `DXGI_ERROR_INVALID_CALL` (a `[resize] ... failed` `[ERROR]` line) or the frame shows garbage /
  the device is removed. Cause: with `kFramesInFlight = 2`, the GPU can still be executing a command
  list that references the old back buffers, RTVs and depth buffer; DXGI refuses to resize while
  references exist, and freeing them under the GPU is a use-after-free. Fix: call `WaitForGpu()`
  first, then drop references; release the depth buffer/DSV only after `context.Resize()` returns.
  Never ignore a failed `ResizeBuffers` `HRESULT` — log it and throw.
- **Passing 0x0 to `ResizeBuffers` when minimized** — symptom: debug-layer error or crash when the
  user clicks minimize; `ResizeBuffers` with width or height 0 is invalid. Cause: Windows sends
  `WM_SIZE` with `wParam = SIZE_MINIMIZED` and a 0x0 client area. Fix: recognize `SIZE_MINIMIZED`
  in the window procedure and skip the rebuild, keep the last valid swap chain/depth buffers, and
  independently guard `width <= 0 || height <= 0` in both `demo.Resize` and `Context::Resize`.
- **Rebuilding the swap chain on every `WM_SIZE` during a drag** — symptom: the window border lags
  or flickers while dragging; resizing feels "stuck". Cause: the modal move/resize loop emits
  `WM_SIZE` continuously, and a full `WaitForGpu` + `ResizeBuffers` + depth rebuild per pixel is far
  too expensive. Fix: `WM_ENTERSIZEMOVE` sets `m_inSizeMove`; while dragging only remember the
  pending size; commit once in `WM_EXITSIZEMOVE` (while non-drag `WM_SIZE` such as maximize/restore
  commits immediately).
- **Recreating the PSO, root signature, vertex/index buffers or shaders on resize** — symptom: frame
  time spikes on every resize; logs show repeated `CreateGraphicsPipelineState` / shader loads. Cause:
  treating resize as "rebuild the renderer". None of these objects depends on pixel dimensions: the
  PSO captures formats/states/shaders/sample count, viewport and scissor are dynamic state, `mvp` is
  a per-frame constant, and the cube mesh is in model space. Fix: create them once (the log prints
  `PSO created once from depth_test shaders ...; it has no size dependency and is reused across
  ResizeBuffers`), rebuild only swap-chain back buffers/RTVs, depth buffer/DSV, viewport, scissor
  and projection aspect.
- **Leaving a hard-coded 1280x720 viewport or a fixed 16:9 projection aspect** — symptom: after
  resizing, the cube is drawn into a corner or cropped (debug layer: viewport/scissor outside render
  target), or the cube stretches at a non-16:9 window size. Cause: viewport/scissor/projection were
  computed once at startup. Fix: compute `viewport`, `scissor` and `aspect = width / height` from
  `context.Width()/Height()` every frame (this demo does it inside `RenderFrame`, not only inside
  `Resize`).
- **Stale depth/DSV and capture resources** — symptom: validation error binding the old DSV to a
  new-size RTV, or a capture readback with the wrong footprint / corrupt PPM after a resize. Cause:
  depth buffer/DSV and the capture readback footprint were created for the old extent. Fix:
  `RebuildDepthTarget` resets `m_dsvHeap` and `m_depthBuffer` and recreates both at the new size;
  `Context::Resize` drops `m_captureReadback`/footprint/captured data and resets the capture command
  list/allocator so the next capture allocates for the new size.
- **Assuming a resize resets the depth buffer state** — symptom: debug-layer state promotion/barrier
  confusion if you transition a fresh depth buffer from `DEPTH_WRITE` as if it were still in a copy
  state, or expect a transition from the old depth buffer. Cause: the new depth texture is created
  directly in `D3D12_RESOURCE_STATE_DEPTH_WRITE` with a `D3D12_CLEAR_VALUE` of `1.0f`; it never
  leaves `DEPTH_WRITE`. Fix: bind and `ClearDepthStencilView` it every frame; no explicit depth
  transition is required in this demo.
- **Assuming `--resize-test`'s two 1280x720 stages produce two different files** — symptom: only one
  `resize_1280x720.ppm` exists after the test; its non-clear pixel count matches stage 4, not
  stage 1. Cause: both stages write `resize_1280x720.ppm`; the later stage overwrites the earlier
  one. Fix: rely on the log for stage 1's dimensions/self-test count if you need both, or copy the
  file between stages when modifying the test to keep both images.
- **Assuming Vulkan behaves like D3D12 here** — symptom: on Vulkan, `ResizeBuffers` does not exist,
  and a swap-chain image may not be usable as a copy/resolve destination if its `usage` flags lack
  `VK_IMAGE_USAGE_TRANSFER_DST_BIT`; the old `VkFramebuffer`s and image views are invalid after
  recreating the swap chain, and a render pass may bake in attachment size semantics. Cause: Vulkan
  swap chain, image views, framebuffers and depth attachments are separate objects; presentation can
  return `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`. Fix: `vkDeviceWaitIdle` before release,
  recreate swap chain + views + framebuffers + depth image, keep pipelines/pipeline layout/vertex
  buffers, and treat the Vulkan section above as unverified until the Vulkan side lands.