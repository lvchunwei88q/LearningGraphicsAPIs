# `compute_buffer_readback` — 计算写入 StructuredBuffer，拷到 READBACK 堆，在 CPU 上验证 1024 个元素

目标：`d3d12_compute_buffer_readback`（已实现并验证）和 `vulkan_compute_buffer_readback`（占位目标 —— Vulkan 侧待实现；见 Vulkan 关键步骤）——
着色器：`shaders/compute_readback.hlsl`（计算，`CSMain`）和 `shaders/compute_readback_present.hlsl`（全屏三角形呈现）—— 源码：
`source/compute_buffer_readback/d3d12/`、`source/compute_buffer_readback/vulkan/`（待实现）——
共享输入/参考：`common::GenerateComputeReadbackInput()` / `common::ComputeReadbackExpected()`，位于 `source/common/DemoAssets.h`。

## 展示什么

本 demo 回答一个问题：**GPU 算出的数字是我们期望的吗？** 它不比较像素，也不信任窗口；它把计算输出字节读回 CPU 并检查每个 float。

1. CPU 用 `common::GenerateComputeReadbackInput()` 把确定性的 1024 元素 `float4` 格点（16,384 字节）填入 UPLOAD 堆缓冲（不用 `std::rand()`）。
2. `shaders/compute_readback.hlsl`（`CSMain`，`[numthreads(64,1,1)]`）在 `t0` 读取 `StructuredBuffer<float4>`，计算 `out = in * 2.0 + float4(1, 2, 3, 4)`，并写入 `u0` 的 `RWStructuredBuffer<float4>`。每个线程处理 8 个元素，所以 `Dispatch(2, 1, 1)` = 2 组 x 64 线程 x 8 = 1024 个元素。
3. UAV 输出缓冲（DEFAULT 堆）在 UAV barrier 和转换到 `COPY_SOURCE` 之后，用 `CopyBufferRegion` 拷贝进 READBACK 堆缓冲。
4. CPU 对 fence 发信号并等待，`Map()` READBACK 缓冲，拷出 16,384 字节，`Unmap()`，然后把 1024 x 4 个 float 与 `common::ComputeReadbackExpected()` 按容差 0 比较。通过时记录 `[verify] 1024/1024 elements match (tolerance 0)`。
5. 每帧一个很小的全屏三角形（`shaders/compute_readback_present.hlsl`）通过 SRV 描述符（`t0`）读取同一个输出缓冲，显示为 32x32 色块网格。这只是为了让 `--screenshot` / `--self-test` 有真实像素；数值验证从不读取 swap chain，也不经过 present pass。

`--expect-failure` 是负向对照：着色器故意在**最后一个元素的 X 通道**去掉最后的 `+1`（`out.x = in.x * 2.0 + 0.0`，即比正确值小 1）。CPU 检查必须找到恰好该不匹配（元素 1023，通道 0，delta -1.0），记录它，并在第一帧后以非零退出 —— 证明自测读取的是真实 GPU 结果，而不是总是打印 PASS。

为什么算术是精确的：生成器使用小整数范围内 1/4、1/2、1 和 1/8 的倍数，因此 `* 2.0`（指数加一）和 `+ 1/+2/+3/+4` 都是精确的 IEEE-754 float32 运算。没有舍入、没有 FMA 歧义，也不依赖浮点运气，所以容差 0 的精确比较是有意义的。四条通道使用四个不同周期（17、13、7、5），使错误索引/步进会立刻暴露而不是巧合匹配。

## 怎么跑

```powershell
.\build.bat clean zhmgr
.\out\zhmgr\debug\bin\d3d12_compute_buffer_readback.exe --frames 120
.\out\zhmgr\debug\bin\d3d12_compute_buffer_readback.exe --frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test
.\out\zhmgr\debug\bin\d3d12_compute_buffer_readback.exe --expect-failure
```

- 正常运行：打开 1280x720 窗口，在第一帧运行一次性计算 + 回读验证，然后呈现 32x32 色块直到 `--frames` 或窗口关闭。画面是静态的（没有时间输入），所以 `--freeze-time 0.723` 只固定帧时钟；两次运行产生逐字节相同的 PPM。
- `--expect-failure` 不需要 `--frames`：`IsFinished()` 在第一帧后返回 true，`ExitOk()` 返回 false，因此进程迅速以退出码 1 结束。日志包含 `[verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`。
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

**Pending —— 尚未实现也未验证。** `vulkan_compute_buffer_readback` 目前是生成的占位目标（构建树中 `int main() { return 0; }`；见 CMakeLists.txt）。`source/compute_buffer_readback/vulkan/` 尚不存在。HLSL 源码已经编译为 SPIR-V（CMake 与 DXIL `.cso` 一起构建 `compute_readback.cs.spv`、`compute_readback_present.vs.spv` 和 `.ps.spv`），约定的 Vulkan 契约是：

1. 输入存储缓冲（set 0 binding 0，只读）由相同的 `common::GenerateComputeReadbackInput()` 字节填充；输出存储缓冲（set 0 binding 1，读写）位于 device-local 内存；一个 host-visible staging/回读缓冲用于拷贝。
2. 把 16 字节 `ReadbackParams` 作为计算 push constants 推送（`vkCmdPushConstants`，`VK_SHADER_STAGE_COMPUTE_BIT`），绑定两个存储缓冲，`vkCmdDispatch(2, 1, 1)` 配合 `[numthreads(64,1,1)]` 和每线程 8 个元素。
3. dispatch 之后：在传输读取输出缓冲之前加计算着色器写入内存屏障 / 图形队列同步，然后 `vkCmdCopyBuffer` 把 16,384 字节拷入 host-visible staging 缓冲。
4. 提交并等待 `VkFence`（`vkWaitForFences` 或 `vkQueueWaitIdle`），然后映射 staging 缓冲并把 1024 x 4 个 float 与 `common::ComputeReadbackExpected()` 按容差 0 比较；相同的日志措辞（`[verify] 1024/1024 elements match (tolerance 0)`）和相同的不匹配退出码策略。
5. Present pass：全屏三角形（`vkCmdDraw(3, 1, 0, 0)`）在 fragment 着色器中通过只读存储缓冲读取输出缓冲（present HLSL 使用 `StructuredBuffer` t0），相同的 32x32 格映射。没有每帧计算/回读。
6. `--expect-failure` 使用相同的 `ConfigureExpectFailure(bool)` 钩子 / `breakLastElement` push constant，并必须在捕获元素 1023 通道 0 后以非零退出。
7. CMake 已通过 `file(GLOB ... CONFIGURE_DEPENDS)` 检测 `source/compute_buffer_readback/vulkan/main.cpp`，并在下次 configure 时替换占位符。

Vulkan 源码落地后重新核对并更新本节、映射表的 Vulkan 列和验证表；不要把上述契约当作实测行为。

## D3D12 ↔ Vulkan 映射表

| D3D12（实测） | Vulkan（契约 —— 待验证） |
| --- | --- |
| `StructuredBuffer<float4> gInput : register(t0)` + SRV 描述符 `D3D12_SRV_DIMENSION_BUFFER`，`StructureByteStride = 16`，`NumElements = 1024` | 只读存储缓冲位于 set 0 binding 0，`VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`，范围 16,384 字节 |
| `RWStructuredBuffer<float4> gOutput : register(u0)` + UAV 描述符（`ALLOW_UNORDERED_ACCESS`，`Format = UNKNOWN`，步长 16，`NumElements = 1024`） | 读写存储缓冲位于 set 0 binding 1，`VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`；需要 `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` |
| 输入缓冲：UPLOAD 堆，`GENERIC_READ`，CPU `Map`/`memcpy`/`Unmap` 带写入范围 | host-visible + host-coherent 缓冲，带 `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT`（`VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`），`vkMapMemory`/`memcpy`/`vkUnmapMemory`；或 staging 拷贝 |
| `b0` root constants，4 个 DWORD = 16 字节（`SetComputeRoot32BitConstants(0, 4, &params, 0)`） | Push constants，16 字节（`VkPushConstantRange`，`VK_SHADER_STAGE_COMPUTE_BIT`），`vkCmdPushConstants`；以 `-DSPIRV_PUSH_CONSTANTS=1` 编译的着色器把 `[[vk::push_constant]]` 映射过去 |
| `Dispatch(2, 1, 1)` 配合 `[numthreads(64,1,1)]`，每线程 8 元素 | `vkCmdDispatch(2, 1, 1)` 使用相同着色器；2 x 64 x 8 = 1024 |
| UAV barrier（`D3D12_RESOURCE_BARRIER_TYPE_UAV`）+ 转换 `UNORDERED_ACCESS -> COPY_SOURCE` | `vkCmdPipelineBarrier` 着色器写入内存屏障（`COMPUTE_SHADER` -> `TRANSFER`）+ 缓冲内存屏障；确保拷提交前的队列/信号量顺序 |
| `CopyBufferRegion(readback, 0, output, 0, 16384)`，其中 readback 是 `READBACK` 堆 `COPY_DEST` | `vkCmdCopyBuffer(staging, 0, output, 0, 1, &region)` 拷入带 `VK_BUFFER_USAGE_TRANSFER_DST_BIT` 的 host-visible 缓冲，大小 16,384 |
| 输出缓冲以 `COMMON` 创建；`Dispatch` 前显式 `COMMON -> UNORDERED_ACCESS` 转换（避免调试层 \"Ignoring InitialState ... Buffers are effectively COMMON\"） | 输出缓冲以 `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` 创建；缓冲没有初始布局，但计算与传输阶段之间需要 `VK_ACCESS_SHADER_WRITE_BIT` 内存屏障 |
| 队列 `Signal(fence)` + `SetEventOnCompletion` + `WaitForSingleObject` 在 `Map()` 之前 | 带 `VkFence` 的 `vkQueueSubmit`，在 `vkMapMemory` 之前 `vkWaitForFences(VK_TRUE, UINT64_MAX)`（或 `vkQueueWaitIdle`）；只在拷贝完成后映射 |
| READBACK 堆上 `Map(0, &readRange, &mapped)` / `memcpy` / `Unmap(0, &emptyWrittenRange)`（`Map` 在 DEFAULT 上非法） | host-visible staging 缓冲的 `vkMapMemory` / `memcpy` / `vkUnmapMemory`；大小和 host-coherence 必须显式处理（非 coherent 时 flush/invalidate） |
| 输出 SRV（堆条目 `[2]`，`t0`）在 present PS 读取 + 每个命令列表 `SetDescriptorHeaps` | fragment 阶段 set 0 binding 0 的只读存储缓冲描述符；每命令缓冲绑定描述符集；`VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`（不是 `SAMPLED_IMAGE`） |
| Present PSO：由 `SV_VertexID` 生成全屏三角形，`DrawInstanced(3, 1, 0, 0)`，`CULL NONE`，深度关闭，RTV 格式 = 后台缓冲格式 | 空顶点输入的图形管线，`vkCmdDraw(3, 1, 0, 0)`，cull none，深度测试关闭，匹配颜色附件格式 |
| `--expect-failure` 经由 `AppOptions::expectFailure` + `ConfigureExpectFailure(bool)`；着色器使用 `breakLastElement` root constant（16 B 参数，第 4 个 DWORD 填充） | 相同的共享 `AppOptions`/钩子；相同的 16 字节 push constant 块；相同的预期退出码 1 和元素 1023 通道 0 的不匹配 |
| 验证日志 `[verify] 1024/1024 elements match (tolerance 0)` 和 `[verify] PASS: ...` | 必须产生相同的元素级消息和比较语义；尚未实测 |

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
- **以为 Vulkan 侧已经实测。** `vulkan_compute_buffer_readback` 是占位 stub，尚无验证日志、截图和 `--expect-failure` 行为。上方 Vulkan 列是契约；Vulkan 实现落地后必须重新核对每个 API 细节。

## 验证

在 zh 分支 `zhmgr` 上实测：`build.bat debug zhmgr` exit 0，`d3d12_compute_buffer_readback.exe` 由真实源码构建，`vulkan_compute_buffer_readback.exe` 是生成的占位符。缓冲日志确认输入 UPLOAD 16384 B、输出 DEFAULT 16384 B、回读 READBACK 16384 B，堆条目 input SRV t0 / output UAV u0 / output SRV t0。

| 检查项 | D3D12 结果 | Vulkan 结果 |
| --- | --- | --- |
| `build.bat debug zhmgr` | PASS —— exit 0；`d3d12_compute_buffer_readback.exe` 由新源码构建；`vulkan_compute_buffer_readback.exe` 是生成的占位符 | 占位符可构建；尚无 Vulkan 实现 |
| `--frames 120` | exit 0；`[ERROR]` 0；`[WARN]` 0；`[INFO] [verify] 1024/1024 elements match (tolerance 0)`；`[INFO] [verify] PASS: 1024/1024 elements (4096/4096 channels) match the CPU reference exactly; readback path validated`；`Rendered 120 frames in total`；`D3D12 resources released` | pending（占位符以 0 退出，无验证） |
| 数值回读检查 | 1024/1024 元素（4096/4096 float 通道）精确匹配；容差 0；生成器值是精确二进制分数，无需舍入容差 | pending |
| `--frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test` | exit 0；`[ERROR]` 0；`[WARN]` 0；`[verify] 1024/1024 elements match (tolerance 0)`；`[self-test] PASS: 917960 pixels differ from the clear color`；截图保存 1280x720，PPM 2,764,816 字节；SHA-256 `DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066`；PNG 目视：完整 32x32 彩色色块网格覆盖画面，右下最后一格存在 | pending |
| 负向对照 `--expect-failure`（无需 `--frames`） | exit **1**；渲染一帧（`Rendered 1 frames in total`），`breakLastElement=1`；`[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`；`[ERROR] [verify] 1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`；`[verify] --expect-failure negative control OK: caught the deliberate last-element fault at element 1023 channel 0 (expected one less X); exiting non-zero as required` | pending |
| `--expect-failure` 故障位置 | 恰好一个不匹配：元素索引 1023，通道 0，delta -1.0（着色器去掉最后一个元素 X 上最后的 +1）；本次运行中故意的 `[ERROR]` 行是预期行为 | pending |
| Dispatch / 着色器布局 | `[numthreads(64,1,1)]`，每线程 8 个元素，`Dispatch(2,1,1)` = 1024 个元素；b0 16 B root constants（4 个 DWORD） | 相同 SPIR-V 着色器；尚未运行 |
| 脏工作区 / 工具 | 只提交 demo 拥有的文件；`.gitignore`、`scripts/verify.ps1`、`docs/verification.md`、占位截图和他人文件均未带入 | — |

正常运行和冻结运行预期零 `[ERROR]`、零 `[WARN]` 行；`--expect-failure` 负向对照是唯一故意包含 `[ERROR] [verify]` 行并返回退出码 1 的运行。通用 `--self-test` 通过是因为 32x32 色块画面在 921,600 像素中有 917,960 个与黑色清屏色不同（一些暗色格低于通用 `dr + dg + db > 24` 阈值，这没问题；像素 self-test 只证明画面非空，回读比较才是真正的检查）。