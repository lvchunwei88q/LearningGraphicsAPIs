# `compute_buffer_readback` — compute into a StructuredBuffer, copy it to a READBACK heap, verify 1024 elements on the CPU

Targets: `d3d12_compute_buffer_readback` (implemented and verified) and
`vulkan_compute_buffer_readback` (implemented and verified) —
Shaders: `shaders/compute_readback.hlsl` (compute, `CSMain`) and
`shaders/compute_readback_present.hlsl` (fullscreen triangle present) — Sources:
`source/compute_buffer_readback/d3d12/`, `source/compute_buffer_readback/vulkan/` —
Shared input/reference: `common::GenerateComputeReadbackInput()` /
`common::ComputeReadbackExpected()` in `source/common/DemoAssets.h`.

## What it shows

The demo answers one question: **did the GPU compute the numbers we expected?** It does not compare
pixels or trust the window; it reads the compute output bytes back to the CPU and checks every
float.

1. The CPU fills a deterministic 1024-element `float4` lattice (16,384 bytes) into an UPLOAD-heap
   buffer using `common::GenerateComputeReadbackInput()` (no `std::rand()`).
2. `shaders/compute_readback.hlsl` (`CSMain`, `[numthreads(64,1,1)]`) reads a
   `StructuredBuffer<float4>` at `t0`, computes `out = in * 2.0 + float4(1, 2, 3, 4)`, and writes
   an `RWStructuredBuffer<float4>` at `u0`. Each thread processes 8 elements, so
   `Dispatch(2, 1, 1)` = 2 groups x 64 threads x 8 = 1024 elements.
3. The UAV output buffer (DEFAULT heap) is copied with `CopyBufferRegion` into a READBACK-heap
   buffer after a UAV barrier and a transition to `COPY_SOURCE`.
4. The CPU signals a fence, waits for it, `Map()`s the READBACK buffer, copies the 16,384 bytes out,
   `Unmap()`s, and compares all 1024 x 4 floats against `common::ComputeReadbackExpected()` with
   tolerance 0. A pass logs `[verify] 1024/1024 elements match (tolerance 0)`.
5. Every frame a tiny fullscreen triangle (`shaders/compute_readback_present.hlsl`) reads the same
   output buffer through an SRV descriptor (`t0`) as a 32x32 grid of colour blocks. This is only so
   `--screenshot` / `--self-test` have real pixels; the numeric validation never reads the swap
   chain or goes through the present pass.

The Vulkan twin (`source/compute_buffer_readback/vulkan/`) performs the same one-shot compute,
copy and numeric check with Vulkan's objects: a host-visible input storage buffer, a device-local
output storage buffer, a host-visible coherent readback staging buffer, storage-buffer descriptor
sets, 16-byte compute push constants, a `VkBufferMemoryBarrier` chain and a dedicated `VkFence`
waited before `vkMapMemory`. Its details and measured results are in **Key Vulkan steps**, the
mapping table and **Verification** below.

`--expect-failure` is the negative control: the shader deliberately drops the final `+1` on the
**last element's X channel** (`out.x = in.x * 2.0 + 0.0`, i.e. one less than the correct value).
The CPU check must find exactly that mismatch (element 1023, channel 0, delta -1.0), log it, and
exit non-zero after one frame — proving the self-test is reading real GPU results instead of always
printing PASS.

Why the arithmetic is exact: the generator uses multiples of 1/4, 1/2, 1 and 1/8 in small integer
ranges, so `* 2.0` (exponent bump) and `+ 1/+2/+3/+4` are exact IEEE-754 float32 operations. There
is no rounding, no FMA ambiguity, and no dependence on floating-point luck, so an exact comparison
with tolerance 0 is meaningful. Four different periods (17, 13, 7, 5) across the four lanes make
wrong indexing/striding show up immediately instead of matching by coincidence.

## How to run

```powershell
.\build.bat clean vega
.\out\vega\debug\bin\d3d12_compute_buffer_readback.exe --frames 120
.\out\vega\debug\bin\d3d12_compute_buffer_readback.exe --frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test
.\out\vega\debug\bin\d3d12_compute_buffer_readback.exe --expect-failure
```

The Vulkan executable takes the exact same flags (measured with `-BuildTag vega2` / `out\vega2\debug\bin`):

```powershell
.\build.bat clean vega2
.\out\vega2\debug\bin\vulkan_compute_buffer_readback.exe --frames 120
.\out\vega2\debug\bin\vulkan_compute_buffer_readback.exe --frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test
.\out\vega2\debug\bin\vulkan_compute_buffer_readback.exe --expect-failure
```

Both backends' frozen 1280x720 screenshots are byte-for-byte identical (same SHA-256
`DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066`), because the present pass
draws the same validated 32x32 blocks from the same deterministic data.

- Normal run: opens the 1280x720 window, runs the one-shot compute + readback validation on the
  first frame, then presents the 32x32 colour blocks until `--frames` or window close. The image is
  static (no time input), so `--freeze-time 0.723` only pins the frame clock; two runs produce the
  same PPM byte-for-byte.
- `--expect-failure` needs no `--frames`: `IsFinished()` returns true after the first frame and
  `ExitOk()` returns false, so the process exits with code 1 promptly. The log contains
  `[verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`.
- `--freeze-time` / `--screenshot` / `--self-test` are the shared `DemoRunner` flags; the generic
  self-test checks that the presented frame contains pixels different from the clear color (the
  readback check is separate and stricter).

## Key D3D12 steps

1. **Deterministic input and reference.** `common::GenerateComputeReadbackInput()` produces 1024
   `common::ReadbackElement` structs (four floats, 16 bytes, `static_assert` in `DemoAssets.h`);
   `common::ComputeReadbackExpected()` is the CPU reference `in * 2.0 + float4(1,2,3,4)`. The
   compute shader must remain byte-for-byte identical in arithmetic.
2. **Three buffers, three heaps:**
   - **Input** — UPLOAD heap, `16384` bytes, initial state `D3D12_RESOURCE_STATE_GENERIC_READ`. The
     CPU maps it once (`Map` with empty read range), `memcpy`s the lattice, and calls `Unmap` with
     the written range `{0, 16384}` so the writes are flushed to the GPU. It is read as an SRV
     (`t0`) in the compute shader.
   - **Output** — DEFAULT heap (VRAM), `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS`, created in
     `D3D12_RESOURCE_STATE_COMMON`. It is written as a UAV (`u0`), copied to readback, then read as
     an SRV (`t0`) by the present pixel shader. A DEFAULT-heap resource cannot be `Map()`ed by the
     CPU: `Map` is only supported on UPLOAD and READBACK heaps.
   - **Readback** — READBACK heap (CPU-readable system memory), initial state
     `D3D12_RESOURCE_STATE_COPY_DEST`. The GPU copy writes it, the CPU only reads it.
3. **Structured buffer views.** One shader-visible `CBV_SRV_UAV` descriptor heap with 3 entries:
   `[0]` input SRV (`D3D12_SRV_DIMENSION_BUFFER`, `Format = DXGI_FORMAT_UNKNOWN`,
   `StructureByteStride = 16`, `NumElements = 1024`), `[1]` output UAV
   (`D3D12_UAV_DIMENSION_BUFFER`, `Format = DXGI_FORMAT_UNKNOWN`, `StructureByteStride = 16`,
   `NumElements = 1024`, `CounterOffsetInBytes = 0`), `[2]` output SRV (same SRV description over the
   output buffer, used by the present pass).
4. **Root signatures:**
   - Compute: param 0 = 4 root constants (`D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS`,
     `ShaderRegister = 0`, `Num32BitValues = 4`, 16 bytes = `ReadbackParams`), param 1 =
     descriptor table with one SRV (`t0`), param 2 = descriptor table with one UAV (`u0`), flags
     `D3D12_ROOT_SIGNATURE_FLAG_NONE`.
   - Present: param 0 = descriptor table with one SRV (`t0`, `PIXEL` visibility), no static sampler
     (structured-buffer reads need no sampler), flags `ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT`.
5. **PSOs.** `D3D12_COMPUTE_PIPELINE_STATE_DESC` from `compute_readback.cs.cso`; graphics
   `D3D12_GRAPHICS_PIPELINE_STATE_DESC` from `compute_readback_present.vs.cso` /
   `.ps.cso`, empty input layout (fullscreen triangle from `SV_VertexID`), `CULL NONE`, depth off,
   blend off, `RTVFormats[0] = d3d12::Context::kBackBufferFormat`, `DSVFormat = UNKNOWN`.
6. **One-shot validation command list (`RunValidation`, first frame only):**
   - `SetDescriptorHeaps` with the 3-entry heap; `SetComputeRootSignature`;
     `SetPipelineState(compute PSO)`; `SetComputeRoot32BitConstants(0, 4, &params, 0)` where
     `params = {1024, 8, expectFailure ? 1 : 0, 0}`; `SetComputeRootDescriptorTable(1, inputSrv)`
     and `(2, outputUav)`; `Dispatch(2, 1, 1)`.
   - Explicit transition on the output buffer: `COMMON -> UNORDERED_ACCESS` **before** the
     `Dispatch`. (Buffers are effectively created in COMMON; passing `UNORDERED_ACCESS` as the
     creation `InitialState` makes the debug layer log a warning that it is ignored.)
   - `D3D12_RESOURCE_BARRIER_TYPE_UAV` barrier on the output buffer: orders the unordered-access
     writes before the copy reads them. Then transition `UNORDERED_ACCESS -> COPY_SOURCE`.
   - `CopyBufferRegion(readback, 0, output, 0, 16384)`.
   - Transition `COPY_SOURCE -> PIXEL_SHADER_RESOURCE` on the output buffer; because the compute
     pass runs only once, it stays in this state for the per-frame present SRV.
   - `Close`, `ExecuteCommandLists(1, &cmdList)`, `Queue()->Signal(fence, ++fenceValue)`; if
     `GetCompletedValue() < fenceValue`, `SetEventOnCompletion(fenceValue, event)` and
     `WaitForSingleObject(event, INFINITE)`.
   - After the wait: `Map(0, &readRange, &mapped)` with `readRange = {0, 16384}`, `memcpy` the bytes
     into a CPU vector, `Unmap(0, &emptyWrittenRange)` with `writtenRange = {0, 0}` (the CPU wrote
     nothing).
   - Compare 1024 x 4 floats with `fabs(got - want) > 0.0f`: log up to 8 mismatch details
     (`element`, `channel`, `expected`, `got`, `delta`), then the summary
     `[verify] N/1024 elements match (tolerance 0)`. `ExitOk()` returns false on any mismatch, and
     `DemoRunner` returns exit code 1.
7. **Negative control `--expect-failure`.** `DemoRunner` passes `AppOptions::expectFailure` to the
   demo through the optional pre-first-frame hook `ConfigureExpectFailure(bool)`. The shader's
   `breakLastElement = 1` subtracts `1.0f` from X only when `index + 1 == elementCount`, i.e.
   element 1023. The comparison logs the mismatch as an `[ERROR]` line and the summary
   `1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`. Even though the
   mismatch is expected, `ExitOk()` is false, so the command exits with code 1 after one frame; if
   the shader fault somehow produced 1024/1024 matches, the log reports the negative control FAILED
   and still exits 1.
8. **Per-frame present (`RenderPresentFrame`).** `BeginFrame` / `BeginRecording(slot)`; bind the
   descriptor heap; back buffer `PRESENT -> RENDER_TARGET`; `OMSetRenderTargets` with the single RTV
   and no DSV; `ClearRenderTargetView` with `common::kClearColor`; viewport/scissor from
   `context.Width()/Height()`; `SetGraphicsRootSignature` / `SetPipelineState`;
   `SetGraphicsRootDescriptorTable(0, outputSrv)`; `IASetPrimitiveTopology(TRIANGLELIST)`;
   `DrawInstanced(3, 1, 0, 0)`; back buffer `RENDER_TARGET -> PRESENT`; `Close`; `EndFrame`. No
   compute, no output-buffer transition and no readback happen per frame.
9. **Present shader.** `compute_readback_present.hlsl` has `gOutput` as
   `StructuredBuffer<float4> : register(t0)`. The PS maps interpolated `uv` to a 32x32 cell
   (`cell = min((uint2)(uv * 32), 31)`, `index = cell.y * 32 + cell.x`), reads `gOutput[index]`,
   and displays `saturate(value.rgb * 0.08 + 0.45)` with alpha 1. The raw values are never altered
   for verification; only this display colour mapping is cosmetic.

## Key Vulkan steps

Implemented in `source/compute_buffer_readback/vulkan/ComputeReadbackResources.h` (creation,
one-shot validation, present accessors) and `ComputeBufferReadbackDemo.h` (frame 1 validation,
then per-frame present); `main.cpp` is the 14-line entry point
(`common::RunDemo<vk::Context, demo::ComputeBufferReadbackDemo>`). This section describes the
code as measured, not a contract.

1. **Three buffers, three memory kinds (`CreateBuffers`).**
   - **Input** — `16384` B, `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`, memory
     `HOST_VISIBLE | HOST_COHERENT`. The CPU maps it with `vkMapMemory`, `memcpy`s the lattice
     from `common::GenerateComputeReadbackInput()`, and unmaps; coherent memory is flushed to
     the device automatically (no `vkFlushMappedMemoryRanges`).
   - **Output** — `16384` B, `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT`,
     memory `DEVICE_LOCAL` (VRAM). It is the compute shader's read-write storage buffer, the
     `vkCmdCopyBuffer` source, and afterwards the present fragment shader's read-only storage
     buffer.
   - **Readback staging** — `16384` B, `VK_BUFFER_USAGE_TRANSFER_DST_BIT`, memory
     `HOST_VISIBLE | HOST_COHERENT`. The GPU copy writes it and the CPU reads it after the fence.
   Log: `[ComputeReadback] buffers: input HOST_VISIBLE|HOST_COHERENT 1024 x 16 B = 16384 B
   (STORAGE_BUFFER, deterministic lattice), output DEVICE_LOCAL 16384 B
   (STORAGE_BUFFER|TRANSFER_SRC), readback HOST_VISIBLE|HOST_COHERENT 16384 B (TRANSFER_DST); ...`.
2. **Descriptor sets (`CreateDescriptorResources`).** Vulkan has no SRV/UAV descriptor type for
   buffers: both compile to `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, and the SPIR-V declaration
   (`StructuredBuffer` read-only vs `RWStructuredBuffer` read-write) decides what the shader may
   do.
   - Compute set 0: binding 0 = input buffer (`COMPUTE` stage), binding 1 = output buffer
     (`COMPUTE` stage), each `VkDescriptorBufferInfo` offset 0 range `VK_WHOLE_SIZE`. One pool
     with 2 storage-buffer descriptors, `maxSets = 1`.
   - Present set 0: binding 0 = the same output buffer (`FRAGMENT` stage only, because `gOutput`
     is only read in `PSMain`). One pool with 1 descriptor, `maxSets = 1`.
   - Pipeline layouts: compute layout = compute set layout + one `VkPushConstantRange`
     (`VK_SHADER_STAGE_COMPUTE_BIT`, offset 0, `sizeof(ReadbackParams) = 16`); present layout =
     present set layout + no push constants.
3. **Pipelines (`CreatePipelines`).**
   - Compute: `vkCreateComputePipelines` from `compute_readback.cs.spv` (entry `"main"`),
     `vkCmdDispatch(2, 1, 1)` with `[numthreads(64,1,1)]` and 8 elements per thread = 1024
     elements. The 16-byte `ReadbackParams` (`elementCount`, `elementsPerThread`,
     `breakLastElement`, `padding`) is pushed with `vkCmdPushConstants(..., 16, &params)`; the
     HLSL compiles `[[vk::push_constant]] ConstantBuffer<ReadbackParams>` with
     `-DSPIRV_PUSH_CONSTANTS=1`.
   - Present: graphics pipeline from `compute_readback_present.vs.spv` / `.ps.spv`, empty vertex
     input (fullscreen triangle from `gl_VertexIndex`), `TRIANGLE_LIST`, static viewport with
     negative height and matching scissor for 1280x720, `CULL NONE`, depth test/write off, blend
     off, RGBA write mask, `VkContext::RenderPass()` subpass 0 (swap-chain format, CLEAR to
     `common::kClearColor`, final `PRESENT_SRC_KHR`).
4. **One-shot validation (`RunValidation`, first frame only).** Creates a transient command pool,
   one primary command buffer and a dedicated unsignaled `VkFence` on the graphics queue family
   (nothing from `VkContext`'s per-frame command buffers/fences is used):
   - `vkBeginCommandBuffer(ONE_TIME_SUBMIT)`.
   - `VkBufferMemoryBarrier` on the input buffer: `srcStage HOST / srcAccess HOST_WRITE` ->
     `dstStage COMPUTE_SHADER / dstAccess SHADER_READ` (documents that the CPU writes done
     before submit are visible to the compute shader).
   - `vkCmdBindPipeline(COMPUTE, computePipeline)`,
     `vkCmdBindDescriptorSets(COMPUTE, computeLayout, set 0)`,
     `vkCmdPushConstants(..., &params)` with `breakLastElement = expectFailure ? 1 : 0`, then
     `vkCmdDispatch(2, 1, 1)`. Log:
     `[ComputeReadback] Dispatch(2, 1, 1) with [numthreads(64, 1, 1)] x 8 elements/thread = 1024
     elements; breakLastElement=0`.
   - **Compute -> copy barrier (the critical one):** `VkBufferMemoryBarrier` on the output buffer
     with `srcAccess SHADER_WRITE`, `dstAccess TRANSFER_READ | SHADER_READ`, `srcStageMask
     COMPUTE_SHADER`, `dstStageMask TRANSFER | FRAGMENT_SHADER`, `src/dstQueueFamilyIndex =
     VK_QUEUE_FAMILY_IGNORED` (both sides are the same graphics queue family). Dispatch and copy
     are in the same command buffer, so the stage pair is explicitly COMPUTE -> TRANSFER; the
     `FRAGMENT_SHADER / SHADER_READ` half makes the same writes visible to the later present
     pass, which reads the output buffer without any further compute.
   - `vkCmdCopyBuffer(output, readback, 1, &region)` with `{srcOffset 0, dstOffset 0, size 16384}`.
   - **Copy -> host barrier:** `VkBufferMemoryBarrier` on the readback buffer, `srcStage TRANSFER
     / srcAccess TRANSFER_WRITE` -> `dstStage HOST / dstAccess HOST_READ`.
   - `vkEndCommandBuffer`, `vkQueueSubmit(queue, 1, &submit, fence)` (no semaphores: the
     submission does not touch the swap chain), then **`vkWaitForFences(device, 1, &fence,
     VK_TRUE, UINT64_MAX)` BEFORE `vkMapMemory`**. Log:
     `[ComputeReadback] GPU copy finished (VkFence signaled); mapping HOST_VISIBLE|HOST_COHERENT
     READBACK buffer of 16384 B`.
   - `vkMapMemory(readbackMemory, 0, 16384, 0, &mapped)`, `memcpy` into a CPU vector,
     `vkUnmapMemory`. The staging memory is `HOST_COHERENT`, so no
     `vkInvalidateMappedMemoryRanges` is needed; with a non-coherent memory type the code would
     have to invalidate `[0, 16384)` after the fence wait and before reading (aligned to
     `nonCoherentAtomSize`).
   - Destroy the local fence and transient command pool (the fence wait proved the GPU is done),
     then run the same `CompareAgainstReference` as D3D12: `fabs(got - want) > 0.0f`, up to 8
     `[verify] MISMATCH ...` lines, `[verify] 1024/1024 elements match (tolerance 0)`,
     `[verify] PASS: ...`, and `ExitOk()` false on any mismatch.
5. **Negative control (`--expect-failure`).** `DemoRunner` calls the same
   `ConfigureExpectFailure(bool)` hook before frame 1; `DrawFrame` pushes `breakLastElement = 1`,
   the shader drops the final `+1` on element 1023's X, and the readback comparison logs
   `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta
   -1.000000)`, `1023/1024 elements match ...`, and `[verify] --expect-failure negative control
   OK: ...`. `IsFinished()` is true after the first presented frame and `ExitOk()` is false, so
   the process exits 1 after `Rendered 1 frames in total` (measured).
6. **Per-frame present (`RenderPresentFrame`).** `VkContext::BeginFrame()`, skip if `cmd ==
   VK_NULL_HANDLE`; `vkBeginCommandBuffer`; `vkCmdBeginRenderPass` with
   `VkContext::RenderPass()` / `Framebuffer(frame.imageIndex)` and one clear value from
   `common::kClearColor` (no manual back-buffer barrier: the context's render pass ends in
   `PRESENT_SRC_KHR`); `vkCmdBindPipeline(GRAPHICS, presentPipeline)`;
   `vkCmdBindDescriptorSets(GRAPHICS, presentLayout, set 0)`; `vkCmdDraw(cmd, 3, 1, 0, 0)`;
   `vkCmdEndRenderPass`; `vkEndCommandBuffer`; `VkContext::EndFrame(frame)`. No per-frame compute,
   no per-frame buffer barrier, no per-frame readback.
7. **CMake wiring.** `CMakeLists.txt` already globs `source/compute_buffer_readback/vulkan/*.cpp`
   and `*.h` with `CONFIGURE_DEPENDS` when `main.cpp` exists and replaces the generated stub;
   `add_graphics_demo(compute_buffer_readback ...)` reuses `SHADER_SET compute_readback_present`
   and `COMPUTE_SHADER_SET compute_readback`, which produced `compute_readback.cs.spv` (2036 B),
   `compute_readback_present.vs.spv` (728 B) and `.ps.spv` (1300 B).

Vulkan-specific traps, as implemented:

- The staging buffer is `HOST_VISIBLE | HOST_COHERENT`; if someone picks only `HOST_VISIBLE`,
  `vkInvalidateMappedMemoryRanges` must run after the fence wait and before the CPU read, or the
  CPU can observe stale cache lines.
- The compute -> copy dependency is a `VkBufferMemoryBarrier` naming the output buffer with
  `SHADER_WRITE` and `TRANSFER_READ` access masks; a bare `VkMemoryBarrier` without access masks
  or with the wrong stage pair (for example `TOP_OF_PIPE` -> `BOTTOM_OF_PIPE`) hides the hazard
  from validation.
- Dispatch and `vkCmdCopyBuffer` live in the same command buffer, so the barrier stages are
  `COMPUTE_SHADER` -> `TRANSFER`; both queue family indices are `VK_QUEUE_FAMILY_IGNORED` because
  the buffers are `VK_SHARING_MODE_EXCLUSIVE` and used by the graphics queue family only.
- `vkWaitForFences` is the only thing that gates `vkMapMemory`; calling `vkDeviceWaitIdle` on an
  unrelated point or mapping before the fence signals can read stale or partially copied bytes.
  The fence is dedicated to this submission (not shared with the per-frame fences in
  `VkContext`).
- Buffer memory has no layout, so there is no image-layout transition in this demo at all; the
  D3D12 state dance (`COMMON -> UNORDERED_ACCESS -> COPY_SOURCE -> PIXEL_SHADER_RESOURCE`)
  collapses to access masks on the same `VkBuffer`.

## D3D12 ↔ Vulkan mapping table

Both columns are implemented and measured (`d3d12_compute_buffer_readback.exe` and
`vulkan_compute_buffer_readback.exe`, tag `vega2`).

| D3D12 (measured) | Vulkan (measured) |
| --- | --- |
| `StructuredBuffer<float4> gInput : register(t0)` + SRV descriptor `D3D12_SRV_DIMENSION_BUFFER`, `StructureByteStride = 16`, `NumElements = 1024` | `[[vk::binding(0, 0)]] StructuredBuffer<float4> gInput` -> compute set 0 binding 0, `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, `COMPUTE` stage, `VkDescriptorBufferInfo{input, 0, VK_WHOLE_SIZE}` |
| `RWStructuredBuffer<float4> gOutput : register(u0)` + UAV descriptor (`ALLOW_UNORDERED_ACCESS`, `Format = UNKNOWN`, stride 16, `NumElements = 1024`) | `[[vk::binding(1, 0)]] RWStructuredBuffer<float4> gOutput` -> compute set 0 binding 1, `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, `COMPUTE` stage; buffer usage `STORAGE_BUFFER | TRANSFER_SRC`, `DEVICE_LOCAL` |
| Input buffer: UPLOAD heap, `GENERIC_READ`, CPU `Map`/`memcpy`/`Unmap` with written range | `HOST_VISIBLE | HOST_COHERENT` buffer with `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`, CPU `vkMapMemory`/`memcpy`/`vkUnmapMemory`; coherent memory needs no explicit flush, and a `HOST_WRITE -> SHADER_READ` buffer barrier precedes the dispatch |
| `b0` root constants, 4 DWORDs = 16 bytes (`SetComputeRoot32BitConstants(0, 4, &params, 0)`) | 16-byte push constant (`VkPushConstantRange`, `VK_SHADER_STAGE_COMPUTE_BIT`, offset 0) pushed with `vkCmdPushConstants`; `ReadbackParams` layout identical (4 x `uint32_t`) |
| `Dispatch(2, 1, 1)` with `[numthreads(64,1,1)]`, 8 elements per thread | `vkCmdDispatch(2, 1, 1)` with the same SPIR-V shader (`compute_readback.cs.spv`, entry `main`); log confirms `2 x 64 x 8 = 1024` |
| UAV barrier (`D3D12_RESOURCE_BARRIER_TYPE_UAV`) + transition `UNORDERED_ACCESS -> COPY_SOURCE` | `VkBufferMemoryBarrier` on the output buffer: `srcAccess SHADER_WRITE`, `dstAccess TRANSFER_READ | SHADER_READ`, `srcStage COMPUTE_SHADER`, `dstStage TRANSFER | FRAGMENT_SHADER`, queue families `VK_QUEUE_FAMILY_IGNORED` (same graphics family); the `FRAGMENT_SHADER` half also covers the later present read |
| `CopyBufferRegion(readback, 0, output, 0, 16384)` where readback is `READBACK` heap `COPY_DEST` | `vkCmdCopyBuffer(output, readback, 1, &region)` with `{0, 0, 16384}` into a `HOST_VISIBLE | HOST_COHERENT` buffer with `VK_BUFFER_USAGE_TRANSFER_DST_BIT`, followed by a `TRANSFER_WRITE -> HOST_READ` (`TRANSFER -> HOST`) buffer barrier |
| Output buffer created `COMMON`; explicit `COMMON -> UNORDERED_ACCESS` transition before `Dispatch` (avoids debug-layer "Ignoring InitialState ... Buffers are effectively COMMON") | Output buffer created with `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT` in `DEVICE_LOCAL` memory; buffers have no layout, so there is no layout transition, only the access/stage barrier above |
| Queue `Signal(fence)` + `SetEventOnCompletion` + `WaitForSingleObject` before `Map()` | Dedicated `VkFence` passed to `vkQueueSubmit` for the one-shot command buffer; `vkWaitForFences(VK_TRUE, UINT64_MAX)` **before** `vkMapMemory`; fence and transient pool destroyed after the wait |
| `Map(0, &readRange, &mapped)` / `memcpy` / `Unmap(0, &emptyWrittenRange)` on READBACK heap (`Map` illegal on DEFAULT) | `vkMapMemory(readbackMemory, 0, 16384, 0, &mapped)` / `memcpy` / `vkUnmapMemory`; `HOST_COHERENT` memory is read directly with no `vkInvalidateMappedMemoryRanges` (a non-coherent type would need one after the fence wait) |
| Output SRV (heap entry `[2]`, `t0`) read in present PS + `SetDescriptorHeaps` per command list | Output buffer bound again as `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER` in present set 0 binding 0 (`FRAGMENT` stage, `[[vk::binding(0, 0)]] StructuredBuffer<float4> gOutput`); bound once per frame with `vkCmdBindDescriptorSets(GRAPHICS, presentLayout, set 0)` |
| Present PSO: fullscreen triangle via `SV_VertexID`, `DrawInstanced(3, 1, 0, 0)`, `CULL NONE`, depth off, RTV format = back-buffer format | `VkPipeline` from `compute_readback_present.vs/ps.spv`, empty vertex input, `vkCmdDraw(3, 1, 0, 0)`, cull none, depth test/write off, blend off, `VkContext::RenderPass()` color attachment = swap-chain format (negative-height viewport) |
| `--expect-failure` handled via `AppOptions::expectFailure` + `ConfigureExpectFailure(bool)`; shader uses `breakLastElement` root constant (16 B params, 4th DWORD padding) | Same shared `AppOptions`/hook; same 16-byte push constant block; measured exit code 1, one mismatch at element 1023 channel 0, `negative control OK` line |
| Verification logs `[verify] 1024/1024 elements match (tolerance 0)` and `[verify] PASS: ...` | Identical log wording measured (`[verify] 1024/1024 elements match (tolerance 0)`, `[verify] PASS: 1024/1024 elements (4096/4096 channels) ...`) and identical comparison semantics (tolerance 0, up to 8 `MISMATCH` lines) |

## Things that bite

- **Trying to `Map()` the DEFAULT output buffer.** `ID3D12Resource::Map` is only legal on UPLOAD and
  READBACK heaps; calling it on a DEFAULT (VRAM) resource returns `E_INVALIDARG`/fails and the debug
  layer complains. The compute UAV must be in a DEFAULT heap for GPU performance, so the result has
  to be copied by the GPU into a READBACK-heap buffer first; then the CPU maps that copy.
- **Creating the output buffer with `D3D12_RESOURCE_STATE_UNORDERED_ACCESS` as `InitialState`.**
  D3D12 buffers are effectively created in `D3D12_RESOURCE_STATE_COMMON`; the debug layer logs
  `Ignoring InitialState D3D12_RESOURCE_STATE_UNORDERED_ACCESS. Buffers are effectively created in
  state D3D12_RESOURCE_STATE_COMMON`, which breaks a zero-warning run. Create the buffer in `COMMON`
  and record an explicit `COMMON -> UNORDERED_ACCESS` transition before the `Dispatch`.
- **Reading the readback buffer before the copy has completed.** `ExecuteCommandLists` only
  *enqueues* the work; `Map()` immediately afterwards can read stale bytes (often zeros) or race
  with the GPU copy. Signal a fence after the command list, wait on `SetEventOnCompletion` /
  `WaitForSingleObject` (or poll `GetCompletedValue`) before `Map()`. Mapping after the fence wait is
  the contract; mapping earlier is the classic intermittent readback bug.
- **Skipping the UAV barrier or the `COPY_SOURCE` transition.** After `Dispatch`, the output buffer
  is in `UNORDERED_ACCESS`; `CopyBufferRegion` requires `COPY_SOURCE`, and a UAV barrier must order
  the unordered-access writes before the copy reads them. Omitting either can produce stale /
  partially written bytes or debug-layer state errors. Order used here: `Dispatch` -> UAV barrier ->
  `UNORDERED_ACCESS -> COPY_SOURCE` -> `CopyBufferRegion` -> `COPY_SOURCE -> PIXEL_SHADER_RESOURCE`.
- **Wrong structured-buffer stride/format.** A structured buffer SRV/UAV must use
  `Format = DXGI_FORMAT_UNKNOWN` with `StructureByteStride = 16` (sizeof float4) and
  `NumElements = 1024`; a typed format or a wrong stride (e.g. 12 or 8) makes the shader read
  nonsense or the debug layer reject the view. `ReadbackElement` has a `static_assert` on 16 bytes
  to keep C++ and HLSL layouts matched.
- **CPU/GPU layout or generator drift.** The CPU reference `ComputeReadbackExpected()` and the
  shader `in * 2.0 + float4(1,2,3,4)` must stay identical, and the input values must be exactly
  representable in float32. Using `rand()` or values such as `0.1f` makes exact comparison flaky and
  platform-dependent; the deterministic binary-fraction lattice makes tolerance 0 a real test.
- **Forgetting `SetDescriptorHeaps` after resetting the command list.** A reset command list clears
  its descriptor heap binding; root descriptor tables then point into an unbound heap and the debug
  layer validates the draw/dispatch against the wrong state. Call `SetDescriptorHeaps` once per
  command list (both in `RunValidation` and after `BeginRecording` every frame).
- **Reading the wrong range or lying about written memory in `Map`/`Unmap`.** For READBACK,
  `Map`'s `pReadRange` should cover the bytes the CPU reads (`{0, 16384}`) and `Unmap`'s
  `pWrittenRange` should be empty (`{0, 0}`) because the CPU only read. For the UPLOAD input buffer
  the reverse applies: map with an empty read range, then `Unmap` with `{0, 16384}` so write-combined
  writes are flushed. Getting these ranges backwards causes validation warnings, stale data or
  needless readback stalls.
- **`--expect-failure` hanging or accidentally passing.** The negative control must exit non-zero
  promptly without `--frames`; `IsFinished()` returns true after the first frame and `ExitOk()` is
  always false under `--expect-failure`. If the shader fault injection stops working and all
  1024/1024 elements match, the log still reports the negative control as FAILED and returns code 1
  instead of silently turning into a green pass.
- **Verifying the wrong buffer (the presented frame or the swap chain).** The present pass is only
  a visualisation; the numeric check reads the READBACK copy of the compute output. Reading the
  swap chain would mix in UNORM rounding and presentation, and could not tell whether the compute
  shader or the readback path is wrong. Conversely, a green readback pass does not mean the present
  pass is correct; `--screenshot --self-test` checks the image separately.
- **Vulkan: mapping the staging buffer before the fence signals.** `vkQueueSubmit` only enqueues
  the one-shot command buffer; `vkMapMemory` before `vkWaitForFences` can read stale bytes (often
  zeros) or race the GPU copy. The fence must be the one passed to that exact submission (the
  demo uses a dedicated `VkFence`, not `VkContext`'s per-frame fences), and it is waited with
  `vkWaitForFences(..., VK_TRUE, UINT64_MAX)` before the map.
- **Vulkan: choosing a non-coherent staging memory type and skipping `vkInvalidateMappedMemoryRanges`.**
  The staging buffer here is `HOST_VISIBLE | HOST_COHERENT`; if only `HOST_VISIBLE` is requested,
  the CPU can read stale cache lines unless it invalidates `[0, 16384)` (aligned to
  `nonCoherentAtomSize`) after the fence wait and before reading. The input buffer uses
  `HOST_COHERENT` too, so the CPU's writes are flushed at unmap without an explicit flush call.
- **Vulkan: using a bare `VkMemoryBarrier` or wrong stage masks between dispatch and copy.**
  Dispatch and `vkCmdCopyBuffer` are recorded in the same command buffer, so the dependency is a
  `VkBufferMemoryBarrier` naming the output buffer with `srcAccess SHADER_WRITE`, `dstAccess
  TRANSFER_READ` and stages `COMPUTE_SHADER -> TRANSFER`. A barrier that only uses `TOP_OF_PIPE`
  / `BOTTOM_OF_PIPE`, forgets the buffer or forgets the access masks can let the copy read
  partially written bytes (and validation reports a hazard). The same barrier also sets
  `dstStage FRAGMENT_SHADER / dstAccess SHADER_READ` so the later present pass sees the compute
  writes without another barrier.
- **Vulkan: expecting image-layout transitions for buffers.** Buffers have no layout; the whole
  D3D12 state sequence (`COMMON -> UNORDERED_ACCESS -> COPY_SOURCE -> PIXEL_SHADER_RESOURCE`)
  becomes access masks on the same `VkBuffer`. Adding `vkCmdPipelineBarrier` image barriers here
  would be meaningless. Conversely, using `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` in the present set
  (instead of `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`) is wrong: both HLSL declarations compile to
  storage-buffer descriptors in SPIR-V.
- **Vulkan: mismatching descriptor set layouts and the SPIR-V bindings.** The compute shader
  declares `[[vk::binding(0, 0)]]` input and `[[vk::binding(1, 0)]]` output, both in set 0 and
  both `STORAGE_BUFFER`; the present shader declares `[[vk::binding(0, 0)]]` output in set 0,
  bound only in the `FRAGMENT` stage. A layout whose binding numbers, descriptor types or stage
  flags differ from the SPIR-V is rejected at pipeline creation or validation time. The push
  constant range must be exactly 16 bytes (`ReadbackParams` with its 4th padding word) on the
  compute pipeline layout, matching `[[vk::push_constant]] ConstantBuffer<ReadbackParams>`.

## Verification

Measured on the executables built from `master` + this change with `build.bat clean vega2`
(95 steps, exit 0; 20 executables / 10 pairs; `d3d12_compute_buffer_readback.exe` 321,024 B and
the real-source `vulkan_compute_buffer_readback.exe` 506,368 B, no generated stub). Shaders built:
`compute_readback.cs.cso` 3992 B (`.spv` 2036 B), `compute_readback_present.vs.cso` 3040 B
(`.spv` 728 B), `compute_readback_present.ps.cso` 3960 B (`.spv` 1300 B).
Environment: AMD Radeon(TM) 860M Graphics, Vulkan 1.4.349, validation layers enabled.

| Check | D3D12 result | Vulkan result |
| --- | --- | --- |
| `build.bat clean vega2` | PASS — exit 0, 95 steps, 20 executables; `d3d12_compute_buffer_readback.exe` 321,024 B | PASS — exit 0, 95 steps, 20 executables; `vulkan_compute_buffer_readback.exe` 506,368 B linked from real sources (`source/compute_buffer_readback/vulkan/main.cpp`), no stub |
| `--frames 120` | exit 0; `[ERROR]` 0; `[WARN]` 0; `[INFO] [verify] 1024/1024 elements match (tolerance 0)`; `[INFO] [verify] PASS: 1024/1024 elements (4096/4096 channels) match the CPU reference exactly; readback path validated`; `Rendered 120 frames in total`; `D3D12 resources released` | exit 0; `[ERROR]` 0; `[WARN]` 1 — whitelisted validation-layer false positive on `vkCreateSwapchainKHR` (`VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`, `scripts/known-warnings.txt`); `[INFO] [verify] 1024/1024 elements match (tolerance 0)`; `[INFO] [verify] PASS: 1024/1024 elements (4096/4096 channels) match the CPU reference exactly; readback path validated`; `Rendered 120 frames in total`; `Vulkan resources released` |
| Numeric readback check | 1024/1024 elements (4096/4096 float channels) exact; tolerance 0; generator values are exact binary fractions, so no rounding tolerance is needed | 1024/1024 elements (4096/4096 float channels) exact; tolerance 0; same `CompareAgainstReference` loop, same logs; measured `[ComputeReadback] Dispatch(2, 1, 1) with [numthreads(64, 1, 1)] x 8 elements/thread = 1024 elements; breakLastElement=0` followed by `[ComputeReadback] GPU copy finished (VkFence signaled); mapping HOST_VISIBLE|HOST_COHERENT READBACK buffer of 16384 B` |
| `--frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test` | exit 0; `[ERROR]` 0; `[WARN]` 0; `[verify] 1024/1024 elements match (tolerance 0)`; `[self-test] PASS: 917960 pixels differ from the clear color`; screenshot saved 1280x720, PPM 2,764,816 bytes; SHA-256 `DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066` (two runs identical); PNG visual: full 32x32 grid of coloured blocks covering the frame, bottom-right last cell present | exit 0; `[ERROR]` 0; `[WARN]` 1 (same whitelisted `vkCreateSwapchainKHR` warning); `[verify] 1024/1024 elements match (tolerance 0)`; `[self-test] PASS: 917960 pixels differ from the clear color`; screenshot saved 1280x720, PPM 2,764,816 bytes; SHA-256 `DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066` — byte-for-byte identical to D3D12; `diff_ppm.js` against the D3D12 frame: `differingPixels 0`, `differingPercent 0`, `maxDelta 0`, `meanAbsDelta 0` (threshold 8) |
| Negative control `--expect-failure` (no `--frames` needed) | exit **1**; one frame rendered (`Rendered 1 frames in total`), `breakLastElement=1`; `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`; `[ERROR] [verify] 1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`; `[verify] --expect-failure negative control OK: caught the deliberate last-element fault at element 1023 channel 0 (expected one less X); exiting non-zero as required` | exit **1**; one frame rendered (`Rendered 1 frames in total`), `breakLastElement=1`; `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`; `[ERROR] [verify] 1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`; `[verify] --expect-failure negative control OK: caught the deliberate last-element fault at element 1023 channel 0 (expected one less X); exiting non-zero as required`; `Vulkan resources released` |
| `--expect-failure` fault location | exactly one mismatch: element index 1023, channel 0, delta -1.0 (shader drops the final +1 on the last element's X); deliberate `[ERROR]` lines are expected for this run | exactly one mismatch: element index 1023, channel 0, delta -1.0; same deliberate `[ERROR]` lines, same one-frame exit path through `IsFinished()` / `ExitOk()` |
| Dispatch / shader layout | `[numthreads(64,1,1)]`, 8 elements per thread, `Dispatch(2,1,1)` = 1024 elements; b0 16 B root constants (4 DWORDs) | same SPIR-V shader; `vkCmdDispatch(2, 1, 1)`, 16 B push constants (`VK_SHADER_STAGE_COMPUTE_BIT`), compute set 0 binding 0 input / binding 1 output `STORAGE_BUFFER`, present set 0 binding 0 output `STORAGE_BUFFER` |
| Regression gate `pwsh scripts/verify.ps1 -BuildTag snap -SkipBuild` | Historical snapshot (as of master@9d23930, measured 2026-12-29): **20 targets: 20 PASS, 0 FAIL**; cross-backend pixel table **9 pairs: 9 PASS, 0 FAIL**; **2 functional checks: 2 PASS, 0 FAIL**; `compute_buffer_readback` pair `0.000%` / `maxDelta 0`; the negative control counted as 1 of the 2 functional checks then (it is 1 of 3 today - current gate baseline: see [verification.md](verification.md)) | same gate run |
| Dirty-worktree / tooling | only demo-owned files committed; `.gitignore`, `scripts/verify.ps1`, `docs/verification.md`, stray screenshots and other people's files left out | only demo-owned files committed (`source/compute_buffer_readback/vulkan/{main.cpp,ComputeBufferReadbackDemo.h,ComputeReadbackResources.h}`, this doc, `docs/learning-path.md`, `README.md`); `.gitignore`, `scripts/verify.ps1`, `docs/verification.md`, screenshots and other people's files left out |

The normal and frozen runs have zero `[ERROR]` lines on both backends; Vulkan has one
whitelisted validation warning per `vkCreateSwapchainKHR` (the `MUTABLE_FORMAT` false positive in
`scripts/known-warnings.txt`, also seen by every Vulkan demo). The `--expect-failure` negative
control is the only run that intentionally contains `[ERROR] [verify]` lines and returns exit code
1. The generic `--self-test` passes because the 32x32 block image differs from the black clear
color in 917,960 of 921,600 pixels (some dark cells fall below the generic `dr + dg + db > 24`
threshold, which is fine; the pixel self-test only proves the frame is not blank, while the
readback comparison is the actual check).