# `compute_buffer_readback` — 计算写入 StructuredBuffer，拷到回读缓冲，在 CPU 上验证 1024 个元素

目标：`d3d12_compute_buffer_readback` 和 `vulkan_compute_buffer_readback`（两者都已实现并验证）——
着色器：`shaders/compute_readback.hlsl`（计算，`CSMain`）和 `shaders/compute_readback_present.hlsl`（全屏三角形呈现）—— 源码：
`source/compute_buffer_readback/d3d12/`、`source/compute_buffer_readback/vulkan/` ——
共享输入/参考：`common::GenerateComputeReadbackInput()` / `common::ComputeReadbackExpected()`，位于 `source/common/DemoAssets.h`。

## 展示什么

本 demo 回答一个问题：**GPU 算出的数字是我们期望的吗？** 它不比较像素，也不信任窗口；它把计算输出字节读回 CPU 并检查每个 float。

1. CPU 用 `common::GenerateComputeReadbackInput()` 生成确定性的 1024 元素 `float4` 格点（16,384 字节，不用 `std::rand()`），放进输入缓冲（D3D12：UPLOAD 堆；Vulkan：`HOST_VISIBLE | HOST_COHERENT` 存储缓冲）。
2. `shaders/compute_readback.hlsl`（`CSMain`，`[numthreads(64,1,1)]`）读取 `t0`/存储缓冲的 `StructuredBuffer<float4>`，计算 `out = in * 2.0 + float4(1, 2, 3, 4)`，写入 `u0`/存储缓冲的 `RWStructuredBuffer<float4>`。每个线程处理 8 个元素，所以 `Dispatch(2, 1, 1)` = 2 组 x 64 线程 x 8 = 1024 个元素。
3. 输出缓冲（D3D12：DEFAULT 堆 UAV 缓冲；Vulkan：`DEVICE_LOCAL` 存储缓冲）在屏障/转换之后被拷进回读缓冲（D3D12：`CopyBufferRegion` 到 READBACK 堆；Vulkan：`vkCmdCopyBuffer` 到 host-visible coherent staging 缓冲）。
4. CPU 等待 fence（D3D12：队列 `Signal` + `SetEventOnCompletion` + `WaitForSingleObject`；Vulkan：专用 `VkFence` + `vkWaitForFences`），然后映射回读缓冲、拷出 16,384 字节、解除映射，并把 1024 x 4 个 float 与 `common::ComputeReadbackExpected()` 按容差 0 比较。通过时两个后端都记录 `[verify] 1024/1024 elements match (tolerance 0)`。
5. 每帧一个很小的全屏三角形（`shaders/compute_readback_present.hlsl`）读取同一个输出缓冲（D3D12：SRV 描述符 `t0`；Vulkan：present set 0 binding 0 的只读存储缓冲），显示为 32x32 色块网格。这只是为了让 `--screenshot` / `--self-test` 有真实像素；数值验证从不读取 swap chain，也不经过 present pass。

`--expect-failure` 是负向对照：着色器故意在**最后一个元素的 X 通道**去掉最后的 `+1`（`out.x = in.x * 2.0 + 0.0`，即比正确值小 1）。CPU 检查必须找到恰好该不匹配（元素 1023，通道 0，delta -1.0），记录它，并在第一帧后以非零退出 —— 证明自测读取的是真实 GPU 结果，而不是总是打印 PASS。

为什么算术是精确的：生成器使用小整数范围内 1/4、1/2、1 和 1/8 的倍数，因此 `* 2.0`（指数加一）和 `+ 1/+2/+3/+4` 都是精确的 IEEE-754 float32 运算。没有舍入、没有 FMA 歧义，也不依赖浮点运气，所以容差 0 的精确比较是有意义的。四条通道使用四个不同周期（17、13、7、5），使错误索引/步进会立刻暴露而不是巧合匹配。

## 怎么跑

```powershell
.\build.bat clean zhmgr
.\out\zhmgr\debug\bin\d3d12_compute_buffer_readback.exe --frames 120
.\out\zhmgr\debug\bin\vulkan_compute_buffer_readback.exe --frames 120
.\out\zhmgr\debug\bin\d3d12_compute_buffer_readback.exe --frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test
.\out\zhmgr\debug\bin\vulkan_compute_buffer_readback.exe --frames 30 --freeze-time 0.723 --screenshot capture\readback_vk.ppm --self-test
.\out\zhmgr\debug\bin\d3d12_compute_buffer_readback.exe --expect-failure
.\out\zhmgr\debug\bin\vulkan_compute_buffer_readback.exe --expect-failure
```

- 正常运行：打开 1280x720 窗口，在第一帧运行一次性计算 + 回读验证，然后呈现 32x32 色块直到 `--frames` 或窗口关闭。画面是静态的（没有时间输入），所以 `--freeze-time 0.723` 只固定帧时钟；两次运行产生逐字节相同的 PPM，且两个后端截图逐字节相同。
- `--expect-failure` 不需要 `--frames`：`IsFinished()` 在第一帧后返回 true，`ExitOk()` 返回 false，因此进程迅速以退出码 1 结束。日志包含 `[verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)` 和 `negative control OK` 行。
- `--freeze-time` / `--screenshot` / `--self-test` 是共享的 `DemoRunner` 标志；通用 self-test 检查呈现帧中存在与清屏色不同的像素（回读检查是独立且更严格的）。

## D3D12 关键步骤

1. **确定性输入与参考。** `common::GenerateComputeReadbackInput()` 生成 1024 个 `common::ReadbackElement` 结构（四个 float，16 字节，`DemoAssets.h` 中有 `static_assert`）；`common::ComputeReadbackExpected()` 是 CPU 参考 `in * 2.0 + float4(1,2,3,4)`。计算着色器的算术必须逐字节一致。
2. **三个缓冲，三种堆：**
   - **输入** — UPLOAD 堆，`16384` 字节，初始状态 `D3D12_RESOURCE_STATE_GENERIC_READ`。CPU 映射一次（`Map` 传空读取范围），`memcpy` 格点，并以写入范围 `{0, 16384}` 调用 `Unmap`，使写入刷到 GPU。计算着色器中作为 SRV（`t0`）读取。
   - **输出** — DEFAULT 堆（VRAM），`D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS`，以 `D3D12_RESOURCE_STATE_COMMON` 创建。它作为 UAV（`u0`）写入，拷到回读，随后被 present 像素着色器作为 SRV（`t0`）读取。DEFAULT 堆资源不能被 CPU `Map()`：`Map` 只在 UPLOAD 和 READBACK 堆上受支持。
   - **回读** — READBACK 堆（CPU 可读系统内存），初始状态 `D3D12_RESOURCE_STATE_COPY_DEST`。GPU 拷贝写入它，CPU 只读取它。
3. **结构化缓冲视图。** 一个 shader 可见的 `CBV_SRV_UAV` 描述符堆，3 个条目：`[0]` 输入 SRV（`D3D12_SRV_DIMENSION_BUFFER`，`Format = DXGI_FORMAT_UNKNOWN`，`StructureByteStride = 16`，`NumElements = 1024`），`[1]` 输出 UAV（`D3D12_UAV_DIMENSION_BUFFER`，`Format = DXGI_FORMAT_UNKNOWN`，`StructureByteStride = 16`，`NumElements = 1024`，`CounterOffsetInBytes = 0`），`[2]` 输出 SRV（输出缓冲上的同一 SRV 描述，供 present pass 使用）。
4. **Root signature：**
   - 计算：param 0 = 4 个 root constants（`D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`，`ShaderRegister = 0`，`Num32BitValues = 4`，16 字节 = `ReadbackParams`），param 1 = 含一个 SRV（`t0`）的描述符表，param 2 = 含一个 UAV（`u0`）的描述符表，flags `D3D12_ROOT_SIGNATURE_FLAG_NONE`。
   - Present：param 0 = 含一个 SRV（`t0`，`PIXEL` 可见性）的描述符表，无静态采样器（结构化缓冲读取不需要采样器），flags `ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`。
5. **PSO。** `D3D12_COMPUTE_PIPELINE_STATE_DESC` 来自 `compute_readback.cs.cso`；图形 `D3D12_GRAPHICS_PIPELINE_STATE_DESC` 来自 `compute_readback_present.vs.cso` / `.ps.cso`，空输入布局（由 `SV_VertexID` 生成全屏三角形），`CULL NONE`，深度关闭，混合关闭，`RTVFormats[0] = d3d12::Context::kBackBufferFormat`，`DSVFormat = UNKNOWN`。
6. **一次性验证命令列表（`RunValidation`，仅第一帧）：**
   - `SetDescriptorHeaps` 设置 3 条目堆；`SetComputeRootSignature`；`SetPipelineState(compute PSO)`；`SetComputeRoot32BitConstants(0, 4, &params, 0)`，其中 `params = {1024, 8, expectFailure ? 1 : 0, 0}`；`SetComputeRootDescriptorTable(1, inputSrv)` 和 `(2, outputUav)`；`Dispatch(2, 1, 1)`。
   - 在 `Dispatch` **之前**对输出缓冲显式转换 `COMMON -> UNORDERED_ACCESS`。（缓冲实际上以 COMMON 创建；把 `UNORDERED_ACCESS` 作为创建 `InitialState` 会让调试层记录一条被忽略的警告。）
   - 对输出缓冲加 `D3D12_RESOURCE_BARRIER_TYPE_UAV` barrier：在拷贝读取之前排序无序访问写入。然后转换 `UNORDERED_ACCESS -> COPY_SOURCE`。
   - `CopyBufferRegion(readback, 0, output, 0, 16384)`。
   - 输出缓冲转换 `COPY_SOURCE -> PIXEL_SHADER_RESOURCE`；因为计算 pass 只运行一次，它保持该状态供每帧 present SRV 使用。
   - `Close`、`ExecuteCommandLists(1, &cmdList)`、`Queue()->Signal(fence, ++fenceValue)`；若 `GetCompletedValue() < fenceValue`，则 `SetEventOnCompletion(fenceValue, event)` 并 `WaitForSingleObject(event, INFINITE)`。
   - 等待之后：`Map(0, &readRange, &mapped)`（`readRange = {0, 16384}`），把字节 `memcpy` 到 CPU vector，`Unmap(0, &emptyWrittenRange)`（`writtenRange = {0, 0}`，CPU 没有写入）。
   - 以 `fabs(got - want) > 0.0f` 比较 1024 x 4 个 float：最多记录 8 条不匹配详情（`element`、`channel`、`expected`、`got`、`delta`），然后汇总 `[verify] N/1024 elements match (tolerance 0)`。有任何不匹配时 `ExitOk()` 返回 false，`DemoRunner` 返回退出码 1。
7. **负向对照 `--expect-failure`。** `DemoRunner` 通过可选的首帧前钩子 `ConfigureExpectFailure(bool)` 把 `AppOptions::expectFailure` 传给 demo。着色器的 `breakLastElement = 1` 只在 `index + 1 == elementCount`（即元素 1023）时从 X 减去 `1.0f`。比较把不匹配记录为 `[ERROR]` 行，汇总为 `1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`。即使不匹配是预期的，`ExitOk()` 也为 false，因此命令在一帧后以退出码 1 结束；如果着色器故障注入不知何故产生了 1024/1024 匹配，日志会报告负向对照 FAILED 并仍以 1 退出。
8. **每帧呈现（`RenderPresentFrame`）。** `BeginFrame` / `BeginRecording(slot)`；绑定描述符堆；后台缓冲 `PRESENT -> RENDER_TARGET`；`OMSetRenderTargets` 使用单个 RTV 且无 DSV；`ClearRenderTargetView` 使用 `common::kClearColor`；viewport/scissor 来自 `context.Width()/Height()`；`SetGraphicsRootSignature` / `SetPipelineState`；`SetGraphicsRootDescriptorTable(0, outputSrv)`；`IASetPrimitiveTopology(TRIANGLELIST)`；`DrawInstanced(3, 1, 0, 0)`；后台缓冲 `RENDER_TARGET -> PRESENT`；`Close`；`EndFrame`。每帧没有计算、没有输出缓冲转换、也没有回读。
9. **呈现着色器。** `compute_readback_present.hlsl` 中 `gOutput` 为 `StructuredBuffer<float4> : register(t0)`。PS 把插值 `uv` 映射到 32x32 格（`cell = min((uint2)(uv * 32), 31)`，`index = cell.y * 32 + cell.x`），读取 `gOutput[index]`，并显示 `saturate(value.rgb * 0.08 + 0.45)`，alpha 为 1。验证从不修改原始值；只有这里的显示颜色映射是装饰性的。

## Vulkan 关键步骤

实现位于 `source/compute_buffer_readback/vulkan/ComputeReadbackResources.h`（创建、一次性验证、present 访问器）和 `ComputeBufferReadbackDemo.h`（第一帧验证，之后每帧 present）；`main.cpp` 是 14 行入口（`common::RunDemo<vk::Context, demo::ComputeBufferReadbackDemo>`）。本节描述的是实测代码，而不是契约。

1. **三个缓冲，三种内存类型（`CreateBuffers`）。**
   - **输入** — `16384` B，`VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`，内存 `HOST_VISIBLE | HOST_COHERENT`。CPU 用 `vkMapMemory` 映射、`memcpy` 格点、解除映射；coherent 内存自动刷到设备（无需 `vkFlushMappedMemoryRanges`）。
   - **输出** — `16384` B，`VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT`，内存 `DEVICE_LOCAL`（VRAM）。它是计算着色器的读写存储缓冲、`vkCmdCopyBuffer` 源，之后又是 present fragment 着色器的只读存储缓冲。
   - **回读 staging** — `16384` B，`VK_BUFFER_USAGE_TRANSFER_DST_BIT`，内存 `HOST_VISIBLE | HOST_COHERENT`。GPU 拷贝写入它，CPU 在 fence 之后读取它。
   日志：`[ComputeReadback] buffers: input HOST_VISIBLE|HOST_COHERENT 1024 x 16 B = 16384 B (STORAGE_BUFFER, deterministic lattice), output DEVICE_LOCAL 16384 B (STORAGE_BUFFER|TRANSFER_SRC), readback HOST_VISIBLE|HOST_COHERENT 16384 B (TRANSFER_DST); ...`。
2. **描述符集（`CreateDescriptorResources`）。** Vulkan 没有专门的缓冲 SRV/UAV 描述符类型：两者都编译为 `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`，由 SPIR-V 声明（只读 `StructuredBuffer` 对读写 `RWStructuredBuffer`）决定着色器能做什么。
   - 计算 set 0：binding 0 = 输入缓冲（`COMPUTE` 阶段），binding 1 = 输出缓冲（`COMPUTE` 阶段），各自 `VkDescriptorBufferInfo` offset 0、range `VK_WHOLE_SIZE`。一个含 2 个存储缓冲描述符的池，`maxSets = 1`。
   - Present set 0：binding 0 = 同一个输出缓冲（仅 `FRAGMENT` 阶段，因为 `gOutput` 只在 `PSMain` 中读取）。一个含 1 个描述符的池，`maxSets = 1`。
   - 管线布局：compute layout = compute set layout + 一个 `VkPushConstantRange`（`VK_SHADER_STAGE_COMPUTE_BIT`，offset 0，`sizeof(ReadbackParams) = 16`）；present layout = present set layout + 无 push constants。
3. **管线（`CreatePipelines`）。**
   - 计算：由 `compute_readback.cs.spv`（入口 `"main"`）经 `vkCreateComputePipelines` 创建；`vkCmdDispatch(2, 1, 1)` 配合 `[numthreads(64,1,1)]` 和每线程 8 个元素 = 1024 元素。16 字节 `ReadbackParams`（`elementCount`、`elementsPerThread`、`breakLastElement`、`padding`）用 `vkCmdPushConstants(..., 16, &params)` 推送；HLSL 用 `-DSPIRV_PUSH_CONSTANTS=1` 把 `[[vk::push_constant]] ConstantBuffer<ReadbackParams>` 编译过去。
   - Present：图形管线来自 `compute_readback_present.vs.spv` / `.ps.spv`，空顶点输入（由 `gl_VertexIndex` 生成全屏三角形），`TRIANGLE_LIST`，静态 viewport 负高度和匹配的 1280x720 scissor，`CULL NONE`，深度测试/写入关闭，混合关闭，RGBA 写掩码，`VkContext::RenderPass()` subpass 0（swap-chain 格式，CLEAR 到 `common::kClearColor`，最终 `PRESENT_SRC_KHR`）。
4. **一次性验证（`RunValidation`，仅第一帧）。** 在图形队列族上创建临时命令池、一个主命令缓冲和一个专用未发信号的 `VkFence`（不使用 `VkContext` 的每帧命令缓冲/围栏）：
   - `vkBeginCommandBuffer(ONE_TIME_SUBMIT)`。
   - 输入缓冲上的 `VkBufferMemoryBarrier`：`srcStage HOST / srcAccess HOST_WRITE` -> `dstStage COMPUTE_SHADER / dstAccess SHADER_READ`（声明提交前完成的 CPU 写入对计算着色器可见）。
   - `vkCmdBindPipeline(COMPUTE, computePipeline)`、`vkCmdBindDescriptorSets(COMPUTE, computeLayout, set 0)`、`vkCmdPushConstants(..., &params)`（`breakLastElement = expectFailure ? 1 : 0`），然后 `vkCmdDispatch(2, 1, 1)`。日志：`[ComputeReadback] Dispatch(2, 1, 1) with [numthreads(64, 1, 1)] x 8 elements/thread = 1024 elements; breakLastElement=0`。
   - **计算 -> 拷贝屏障（关键的一个）：** 输出缓冲上的 `VkBufferMemoryBarrier`：`srcAccess SHADER_WRITE`、`dstAccess TRANSFER_READ | SHADER_READ`，`srcStageMask COMPUTE_SHADER`、`dstStageMask TRANSFER | FRAGMENT_SHADER`，`src/dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED`（两侧是同一图形队列族）。Dispatch 和拷贝在同一命令缓冲，因此阶段对显式是 COMPUTE -> TRANSFER；`FRAGMENT_SHADER / SHADER_READ` 这一半使同样的写入对之后不再计算的 present pass 可见，后者读取输出缓冲。
   - `vkCmdCopyBuffer(output, readback, 1, &region)`，region `{srcOffset 0, dstOffset 0, size 16384}`。
   - **拷贝 -> 主机屏障：** 回读缓冲上的 `VkBufferMemoryBarrier`，`srcStage TRANSFER / srcAccess TRANSFER_WRITE` -> `dstStage HOST / dstAccess HOST_READ`。
   - `vkEndCommandBuffer`、`vkQueueSubmit(queue, 1, &submit, fence)`（无信号量：提交不触碰 swap chain），然后 **`vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX)` 在 `vkMapMemory` 之前**。日志：`[ComputeReadback] GPU copy finished (VkFence signaled); mapping HOST_VISIBLE|HOST_COHERENT READBACK buffer of 16384 B`。
   - `vkMapMemory(readbackMemory, 0, 16384, 0, &mapped)`，`memcpy` 到 CPU vector，`vkUnmapMemory`。staging 内存是 `HOST_COHERENT`，无需 `vkInvalidateMappedMemoryRanges`；若是非 coherent 内存类型，代码必须在 fence 等待之后、读取之前 invalidate `[0, 16384)`（对齐到 `nonCoherentAtomSize`）。
   - 销毁局部 fence 和临时命令池（fence 等待已证明 GPU 完成），然后运行与 D3D12 相同的 `CompareAgainstReference`：`fabs(got - want) > 0.0f`，最多 8 条 `[verify] MISMATCH ...` 行，`[verify] 1024/1024 elements match (tolerance 0)`、`[verify] PASS: ...`，任何不匹配时 `ExitOk()` 为 false。
5. **负向对照（`--expect-failure`）。** `DemoRunner` 在第一帧之前调用同一个 `ConfigureExpectFailure(bool)` 钩子；`DrawFrame` 推送 `breakLastElement = 1`，着色器去掉元素 1023 的 X 上最后的 `+1`，回读比较记录 `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`、`1023/1024 elements match ...` 和 `[verify] --expect-failure negative control OK: ...`。第一帧呈现后 `IsFinished()` 为 true、`ExitOk()` 为 false，因此进程在 `Rendered 1 frames in total` 后以 1 退出（实测）。
6. **每帧呈现（`RenderPresentFrame`）。** `VkContext::BeginFrame()`，若 `cmd == VK_NULL_HANDLE` 跳过；`vkBeginCommandBuffer`；用 `VkContext::RenderPass()` / `Framebuffer(frame.imageIndex)` 和一个来自 `common::kClearColor` 的 clear 值调用 `vkCmdBeginRenderPass`（无手动后台缓冲屏障：context 的 render pass 以 `PRESENT_SRC_KHR` 结束）；`vkCmdBindPipeline(GRAPHICS, presentPipeline)`；`vkCmdBindDescriptorSets(GRAPHICS, presentLayout, set 0)`；`vkCmdDraw(cmd, 3, 1, 0, 0)`；`vkCmdEndRenderPass`；`vkEndCommandBuffer`；`VkContext::EndFrame(frame)`。每帧没有计算、没有缓冲屏障、没有回读。
7. **CMake 接线。** `CMakeLists.txt` 在 `main.cpp` 存在时已用 `CONFIGURE_DEPENDS` glob `source/compute_buffer_readback/vulkan/*.cpp` 和 `*.h` 并替换生成的 stub；`add_graphics_demo(compute_buffer_readback ...)` 复用 `SHADER_SET compute_readback_present` 和 `COMPUTE_SHADER_SET compute_readback`，产出 `compute_readback.cs.spv`（2036 B）、`compute_readback_present.vs.spv`（728 B）和 `.ps.spv`（1300 B）。

Vulkan 特有陷阱（按实现）：

- staging 缓冲是 `HOST_VISIBLE | HOST_COHERENT`；若只选 `HOST_VISIBLE`，必须在 fence 等待之后、CPU 读取之前运行 `vkInvalidateMappedMemoryRanges`，否则 CPU 可能观察到陈旧缓存行。
- 计算 -> 拷贝依赖是针对输出缓冲的 `VkBufferMemoryBarrier`，使用 `SHADER_WRITE` 和 `TRANSFER_READ` 访问掩码；没有访问掩码或阶段对错误的裸 `VkMemoryBarrier`（例如 `TOP_OF_PIPE` -> `BOTTOM_OF_PIPE`）会把冒险隐藏于验证。
- Dispatch 和 `vkCmdCopyBuffer` 在同一命令缓冲，因此屏障阶段是 `COMPUTE_SHADER` -> `TRANSFER`；两个队列族索引都是 `VK_QUEUE_FAMILY_IGNORED`，因为缓冲是 `VK_SHARING_MODE_EXCLUSIVE` 且只被图形队列族使用。
- `vkWaitForFences` 是唯一门控 `vkMapMemory` 的东西；在别处调用 `vkDeviceWaitIdle` 或在 fence 信号前映射可能读到陈旧或部分拷贝的字节。fence 专属于该提交（不与 `VkContext` 的每帧围栏共享）。
- 缓冲内存没有 layout，因此本 demo 完全没有图像布局转换；D3D12 的状态序列（`COMMON -> UNORDERED_ACCESS -> COPY_SOURCE -> PIXEL_SHADER_RESOURCE`）坍缩为同一个 `VkBuffer` 上的访问掩码。

## D3D12 ↔ Vulkan 映射表

两列都已实现并实测（`d3d12_compute_buffer_readback.exe` 和 `vulkan_compute_buffer_readback.exe`，tag `zhmgr`）。

| D3D12（实测） | Vulkan（实测） |
| --- | --- |
| `StructuredBuffer<float4> gInput : register(t0)` + SRV 描述符 `D3D12_SRV_DIMENSION_BUFFER`，`StructureByteStride = 16`，`NumElements = 1024` | `[[vk::binding(0, 0)]] StructuredBuffer<float4> gInput` -> 计算 set 0 binding 0，`VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`，`COMPUTE` 阶段，`VkDescriptorBufferInfo{input, 0, VK_WHOLE_SIZE}` |
| `RWStructuredBuffer<float4> gOutput : register(u0)` + UAV 描述符（`ALLOW_UNORDERED_ACCESS`，`Format = UNKNOWN`，步长 16，`NumElements = 1024`） | `[[vk::binding(1, 0)]] RWStructuredBuffer<float4> gOutput` -> 计算 set 0 binding 1，`VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`，`COMPUTE` 阶段；缓冲 usage `STORAGE_BUFFER | TRANSFER_SRC`，`DEVICE_LOCAL` |
| 输入缓冲：UPLOAD 堆，`GENERIC_READ`，CPU `Map`/`memcpy`/`Unmap` 带写入范围 | `HOST_VISIBLE | HOST_COHERENT` 缓冲，带 `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`，CPU `vkMapMemory`/`memcpy`/`vkUnmapMemory`；coherent 内存无需显式 flush，dispatch 之前有 `HOST_WRITE -> SHADER_READ` 缓冲屏障 |
| `b0` root constants，4 个 DWORD = 16 字节（`SetComputeRoot32BitConstants(0, 4, &params, 0)`） | 16 字节 push constant（`VkPushConstantRange`，`VK_SHADER_STAGE_COMPUTE_BIT`，offset 0）用 `vkCmdPushConstants` 推送；`ReadbackParams` 布局相同（4 x `uint32_t`） |
| `Dispatch(2, 1, 1)` 配合 `[numthreads(64,1,1)]`，每线程 8 元素 | `vkCmdDispatch(2, 1, 1)` 使用相同 SPIR-V 着色器（`compute_readback.cs.spv`，入口 `main`）；日志确认 `2 x 64 x 8 = 1024` |
| UAV barrier（`D3D12_RESOURCE_BARRIER_TYPE_UAV`）+ 转换 `UNORDERED_ACCESS -> COPY_SOURCE` | 输出缓冲上的 `VkBufferMemoryBarrier`：`srcAccess SHADER_WRITE`，`dstAccess TRANSFER_READ | SHADER_READ`，`srcStage COMPUTE_SHADER`，`dstStage TRANSFER | FRAGMENT_SHADER`，队列族 `VK_QUEUE_FAMILY_IGNORED`（同一图形族）；`FRAGMENT_SHADER` 这一半也覆盖之后的 present 读取 |
| `CopyBufferRegion(readback, 0, output, 0, 16384)`，其中 readback 是 `READBACK` 堆 `COPY_DEST` | `vkCmdCopyBuffer(output, readback, 1, &region)`，`{0, 0, 16384}`，拷入带 `VK_BUFFER_USAGE_TRANSFER_DST_BIT` 的 `HOST_VISIBLE | HOST_COHERENT` 缓冲，随后有 `TRANSFER_WRITE -> HOST_READ`（`TRANSFER -> HOST`）缓冲屏障 |
| 输出缓冲以 `COMMON` 创建；`Dispatch` 前显式 `COMMON -> UNORDERED_ACCESS` 转换（避免调试层 "Ignoring InitialState ... Buffers are effectively COMMON"） | 输出缓冲以 `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT` 在 `DEVICE_LOCAL` 内存创建；缓冲无 layout，因此无布局转换，只有上述访问/阶段屏障 |
| 队列 `Signal(fence)` + `SetEventOnCompletion` + `WaitForSingleObject` 在 `Map()` 之前 | 专用 `VkFence` 随一次性命令缓冲传给 `vkQueueSubmit`；**`vkMapMemory` 之前** `vkWaitForFences(VK_TRUE, UINT64_MAX)`；等待后销毁 fence 和临时池 |
| READBACK 堆上 `Map(0, &readRange, &mapped)` / `memcpy` / `Unmap(0, &emptyWrittenRange)`（`Map` 在 DEFAULT 上非法） | `vkMapMemory(readbackMemory, 0, 16384, 0, &mapped)` / `memcpy` / `vkUnmapMemory`；`HOST_COHERENT` 内存直接读取，无需 `vkInvalidateMappedMemoryRanges`（非 coherent 类型需要在 fence 等待后 invalidate） |
| 输出 SRV（堆条目 `[2]`，`t0`）在 present PS 读取 + 每命令列表 `SetDescriptorHeaps` | 输出缓冲再次作为 `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER` 绑定在 present set 0 binding 0（`FRAGMENT` 阶段，`[[vk::binding(0, 0)]] StructuredBuffer<float4> gOutput`）；每帧用 `vkCmdBindDescriptorSets(GRAPHICS, presentLayout, set 0)` 绑定一次 |
| Present PSO：由 `SV_VertexID` 生成全屏三角形，`DrawInstanced(3, 1, 0, 0)`，`CULL NONE`，深度关闭，RTV 格式 = 后台缓冲格式 | 来自 `compute_readback_present.vs/ps.spv` 的 `VkPipeline`，空顶点输入，`vkCmdDraw(3, 1, 0, 0)`，cull none，深度测试/写入关闭，混合关闭，`VkContext::RenderPass()` 颜色附件 = swap-chain 格式（负高度 viewport） |
| `--expect-failure` 经由 `AppOptions::expectFailure` + `ConfigureExpectFailure(bool)`；着色器使用 `breakLastElement` root constant（16 B 参数，第 4 个 DWORD 填充） | 相同共享 `AppOptions`/钩子；相同 16 字节 push constant 块；实测退出码 1、元素 1023 通道 0 单个不匹配、`negative control OK` 行 |
| 验证日志 `[verify] 1024/1024 elements match (tolerance 0)` 和 `[verify] PASS: ...` | 实测相同日志措辞（`[verify] 1024/1024 elements match (tolerance 0)`、`[verify] PASS: 1024/1024 elements (4096/4096 channels) ...`）和相同比较语义（容差 0，最多 8 条 `MISMATCH` 行） |

## 踩坑

- **试图 `Map()` DEFAULT 输出缓冲。** `ID3D12Resource::Map` 只对 UPLOAD 和 READBACK 堆合法；在 DEFAULT（VRAM）资源上调用会返回 `E_INVALIDARG`/失败，调试层也会报错。计算 UAV 必须位于 DEFAULT 堆以获得 GPU 性能，因此结果必须先由 GPU 拷入 READBACK 堆缓冲；然后 CPU 映射这份拷贝。
- **以 `D3D12_RESOURCE_STATE_UNORDERED_ACCESS` 作为 `InitialState` 创建输出缓冲。** D3D12 缓冲实际上以 `D3D12_RESOURCE_STATE_COMMON` 创建；调试层会记录 `Ignoring InitialState D3D12_RESOURCE_STATE_UNORDERED_ACCESS. Buffers are effectively created in state D3D12_RESOURCE_STATE_COMMON`，破坏零警告运行。以 `COMMON` 创建缓冲，并在 `Dispatch` 之前录制显式 `COMMON -> UNORDERED_ACCESS` 转换。
- **在拷贝完成之前读取回读缓冲。** `ExecuteCommandLists` 只是*入队*工作；紧接着 `Map()` 可能读到陈旧字节（通常是零）或与 GPU 拷贝竞争。在命令列表之后对 fence 发信号，在 `Map()` 之前通过 `SetEventOnCompletion` / `WaitForSingleObject` 等待（或轮询 `GetCompletedValue`）。fence 等待后映射是契约；更早映射是经典的间歇性回读 bug。
- **跳过 UAV barrier 或 `COPY_SOURCE` 转换。** `Dispatch` 后输出缓冲处于 `UNORDERED_ACCESS`；`CopyBufferRegion` 要求 `COPY_SOURCE`，并且 UAV barrier 必须在拷贝读取之前排序无序访问写入。省略任一个会产生陈旧/部分写入字节或调试层状态错误。这里使用的顺序：`Dispatch` -> UAV barrier -> `UNORDERED_ACCESS -> COPY_SOURCE` -> `CopyBufferRegion` -> `COPY_SOURCE -> PIXEL_SHADER_RESOURCE`。
- **结构化缓冲步长/格式错误。** 结构化缓冲 SRV/UAV 必须使用 `Format = DXGI_FORMAT_UNKNOWN`，`StructureByteStride = 16`（sizeof float4），`NumElements = 1024`；类型化格式或错误步长（例如 12 或 8）会让着色器读到垃圾或调试层拒绝该视图。`ReadbackElement` 有 16 字节的 `static_assert` 保持 C++ 与 HLSL 布局一致。
- **CPU/GPU 布局或生成器漂移。** CPU 参考 `ComputeReadbackExpected()` 与着色器 `in * 2.0 + float4(1,2,3,4)` 必须保持一致，输入值必须能在 float32 中精确表示。使用 `rand()` 或 `0.1f` 之类的值会使精确比较不稳定且依赖平台；确定性二进制分数格点使容差 0 成为真正的测试。
- **重置命令列表后忘记 `SetDescriptorHeaps`。** 重置的命令列表会清除描述符堆绑定；root 描述符表随后指向未绑定的堆，调试层会按错误状态验证 draw/dispatch。每个命令列表调用一次 `SetDescriptorHeaps`（`RunValidation` 中以及每帧 `BeginRecording` 之后）。
- **在 `Map`/`Unmap` 中读取错误范围或谎报写入内存。** 对 READBACK，`Map` 的 `pReadRange` 应覆盖 CPU 读取的字节（`{0, 16384}`），`Unmap` 的 `pWrittenRange` 应为空（`{0, 0}`），因为 CPU 只读。UPLOAD 输入缓冲相反：以空读取范围映射，然后以 `{0, 16384}` `Unmap`，使 write-combined 写入被刷新。把这些范围反过来会导致验证警告、陈旧数据或不必要的回读停顿。
- **`--expect-failure` 挂起或意外通过。** 负向对照必须无需 `--frames` 就迅速以非零退出；`IsFinished()` 在第一帧后返回 true，`ExitOk()` 在 `--expect-failure` 下始终为 false。如果着色器故障注入失效而全部 1024/1024 匹配，日志仍会把负向对照报告为 FAILED 并返回退出码 1，而不是悄悄变成绿色通过。
- **验证了错误的缓冲（呈现帧或 swap chain）。** present pass 只是可视化；数值检查读取的是计算输出的 READBACK 拷贝。读取 swap chain 会混入 UNORM 舍入和呈现，也无法判断是计算着色器还是回读路径出错。反过来，回读绿色通过并不意味着 present pass 正确；`--screenshot --self-test` 单独检查画面。
- **Vulkan：在 fence 信号之前映射 staging 缓冲。** `vkQueueSubmit` 只是入队一次性命令缓冲；在 `vkWaitForFences` 之前 `vkMapMemory` 可能读到陈旧字节（通常是零）或与 GPU 拷贝竞争。fence 必须是传给该次提交的那个（demo 使用专用 `VkFence`，不是 `VkContext` 的每帧围栏），并在映射前用 `vkWaitForFences(..., VK_TRUE, UINT64_MAX)` 等待。
- **Vulkan：选择了非 coherent staging 内存类型却跳过 `vkInvalidateMappedMemoryRanges`。** 这里 staging 缓冲是 `HOST_VISIBLE | HOST_COHERENT`；如果只请求 `HOST_VISIBLE`，除非在 fence 等待之后、读取之前 invalidate `[0, 16384)`（对齐到 `nonCoherentAtomSize`），CPU 可能读到陈旧缓存行。输入缓冲也使用 `HOST_COHERENT`，所以 CPU 写入在解除映射时自动刷新，无需显式 flush。
- **Vulkan：在 dispatch 与 copy 之间使用裸 `VkMemoryBarrier` 或错误 stage 掩码。** Dispatch 和 `vkCmdCopyBuffer` 记录在同一命令缓冲，因此依赖是针对输出缓冲的 `VkBufferMemoryBarrier`，`srcAccess SHADER_WRITE`、`dstAccess TRANSFER_READ`、阶段 `COMPUTE_SHADER -> TRANSFER`。只使用 `TOP_OF_PIPE` / `BOTTOM_OF_PIPE`、忘记缓冲或忘记访问掩码的屏障可能让拷贝读到部分写入字节（验证会报告冒险）。同一屏障还设置 `dstStage FRAGMENT_SHADER / dstAccess SHADER_READ`，使之后 present pass 无需另一屏障就能看到计算写入。
- **Vulkan：期待缓冲有图像布局转换。** 缓冲没有 layout；整个 D3D12 状态序列（`COMMON -> UNORDERED_ACCESS -> COPY_SOURCE -> PIXEL_SHADER_RESOURCE`）变成同一个 `VkBuffer` 上的访问掩码。在这里添加 `vkCmdPipelineBarrier` 图像屏障毫无意义。反过来，present set 中使用 `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`（而不是 `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`）是错误的：两个 HLSL 声明在 SPIR-V 中都编译为存储缓冲描述符。
- **Vulkan：描述符集布局与 SPIR-V 绑定不匹配。** 计算着色器声明 `[[vk::binding(0, 0)]]` 输入和 `[[vk::binding(1, 0)]]` 输出，都在 set 0 且都是 `STORAGE_BUFFER`；present 着色器声明 set 0 中的 `[[vk::binding(0, 0)]]` 输出，仅在 `FRAGMENT` 阶段绑定。绑定号、描述符类型或 stage 标志与 SPIR-V 不同的布局会在管线创建或验证时被拒绝。push constant 范围必须恰好 16 字节（`ReadbackParams` 含第 4 个填充字），位于计算管线布局上，匹配 `[[vk::push_constant]] ConstantBuffer<ReadbackParams>`。

## 验证

在 zh 分支 `zhmgr` 构建上实测（`build.bat clean zhmgr`，exit 0；20 个可执行文件 / 10 对；`d3d12_compute_buffer_readback.exe` 和真实源链接的 `vulkan_compute_buffer_readback.exe`，无生成 stub）。着色器：`compute_readback.cs.cso`（`.spv` 2036 B）、`compute_readback_present.vs.cso`（`.spv` 728 B）、`compute_readback_present.ps.cso`（`.spv` 1300 B）。缓冲日志确认 D3D12：input UPLOAD 16384 B、output DEFAULT 16384 B、readback READBACK 16384 B；Vulkan：input HOST_VISIBLE|HOST_COHERENT 1024 x 16 B = 16384 B、output DEVICE_LOCAL 16384 B、readback HOST_VISIBLE|HOST_COHERENT 16384 B，set 0 binding 0/1。

| 检查项 | D3D12 结果 | Vulkan 结果 |
| --- | --- | --- |
| `build.bat clean zhmgr` | PASS —— exit 0，20 个可执行文件；`d3d12_compute_buffer_readback.exe` 由真实源码构建 | PASS —— exit 0，20 个可执行文件；`vulkan_compute_buffer_readback.exe` 由真实源链接（`source/compute_buffer_readback/vulkan/main.cpp`），无 stub |
| `--frames 120` | exit 0；`[ERROR]` 0；`[WARN]` 0；`[INFO] [verify] 1024/1024 elements match (tolerance 0)`；`[INFO] [verify] PASS: 1024/1024 elements (4096/4096 channels) match the CPU reference exactly; readback path validated`；`Rendered 120 frames in total`；`D3D12 resources released` | exit 0；`[ERROR]` 0；`[WARN]` 1 —— 白名单 `vkCreateSwapchainKHR` validation 层误报（`VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`，`scripts/known-warnings.txt`）；`[INFO] [verify] 1024/1024 elements match (tolerance 0)`；`[INFO] [verify] PASS: 1024/1024 elements (4096/4096 channels) match the CPU reference exactly; readback path validated`；`Rendered 120 frames in total`；`Vulkan resources released` |
| 数值回读检查 | 1024/1024 元素（4096/4096 float 通道）精确匹配；容差 0；生成器值是精确二进制分数，无需舍入容差 | 1024/1024 元素（4096/4096 float 通道）精确匹配；容差 0；相同 `CompareAgainstReference` 循环、相同日志；实测 `Dispatch(2, 1, 1) with [numthreads(64, 1, 1)] x 8 elements/thread = 1024 elements; breakLastElement=0`，随后 `GPU copy finished (VkFence signaled); mapping HOST_VISIBLE|HOST_COHERENT READBACK buffer of 16384 B` |
| `--frames 30 --freeze-time 0.723 --screenshot ... --self-test` | exit 0；`[ERROR]` 0；`[WARN]` 0；`[verify] 1024/1024 elements match (tolerance 0)`；`[self-test] PASS: 917960 pixels differ from the clear color`；截图 1280x720 PPM 2,764,816 字节；SHA-256 `DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066` | exit 0；`[ERROR]` 0；`[WARN]` 1（同一白名单警告）；`[verify] 1024/1024 elements match (tolerance 0)`；`[self-test] PASS: 917960 pixels differ from the clear color`；截图 1280x720 PPM 2,764,816 字节；SHA-256 `DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066` —— 与 D3D12 逐字节一致；门禁像素对 `compute_buffer_readback` 差异像素 0.000%、MaxDelta 0 PASS |
| 负向对照 `--expect-failure`（无需 `--frames`） | exit **1**；渲染一帧（`Rendered 1 frames in total`），`breakLastElement=1`；`[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`；`[ERROR] [verify] 1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`；`[verify] --expect-failure negative control OK: caught the deliberate last-element fault at element 1023 channel 0 (expected one less X); exiting non-zero as required` | exit **1**；渲染一帧（`Rendered 1 frames in total`），`breakLastElement=1`；相同 `[ERROR] [verify] MISMATCH ...`、`1023/1024 ...` 与 `negative control OK` 行；`Vulkan resources released` |
| `--expect-failure` 故障位置 | 恰好一个不匹配：元素索引 1023，通道 0，delta -1.0（着色器去掉最后一个元素 X 上最后的 +1）；本次运行中故意的 `[ERROR]` 行是预期行为 | 恰好一个不匹配：元素索引 1023，通道 0，delta -1.0；相同故意 `[ERROR]` 行，相同经 `IsFinished()` / `ExitOk()` 的一帧退出路径 |
| Dispatch / 着色器布局 | `[numthreads(64,1,1)]`，每线程 8 个元素，`Dispatch(2,1,1)` = 1024 个元素；b0 16 B root constants（4 个 DWORD） | 相同 SPIR-V 着色器；`vkCmdDispatch(2, 1, 1)`，16 B push constants（`VK_SHADER_STAGE_COMPUTE_BIT`），计算 set 0 binding 0 输入 / binding 1 输出 `STORAGE_BUFFER`，present set 0 binding 0 输出 `STORAGE_BUFFER` |
| 门禁（`pwsh scripts/verify.ps1 -BuildTag snap -SkipBuild`） | 目标行 PASS；`[verify] PASS:` 满足数值 demo 要求；功能检查负向对照 PASS（exit 1 as required）；**20 target(s): 20 PASS, 0 FAIL**；跨后端像素表 **9 pair(s): 9 PASS, 0 FAIL**；**2 functional check(s): 2 PASS, 0 FAIL** —— `VERIFY OK, 20 target(s) 20 PASS, 9 pair(s) 9 PASS, 2 functional check(s) 2 PASS`（截至 master@9d23930，2026-12-29 实测）；本 demo 的像素对 `0.000%` / `maxDelta 0` | 目标行 PASS；`[verify] PASS:` 存在；功能检查负向对照 PASS（exit 1 as required）；同一次门禁运行（负向对照按 demo 计 2 个功能检查之一） |

两个后端的正常运行和冻结运行都是零 `[ERROR]` 行；Vulkan 每次 `vkCreateSwapchainKHR` 有一条白名单 validation 警告（`scripts/known-warnings.txt` 的 `MUTABLE_FORMAT` 误报，每个 Vulkan demo 都会出现）。`--expect-failure` 负向对照是唯一故意包含 `[ERROR] [verify]` 行并返回退出码 1 的运行。通用 `--self-test` 通过是因为 32x32 色块画面在 921,600 像素中有 917,960 个与黑色清屏色不同（一些暗色格低于通用 `dr + dg + db > 24` 阈值，这没问题；像素 self-test 只证明画面非空，回读比较才是真正的检查）。