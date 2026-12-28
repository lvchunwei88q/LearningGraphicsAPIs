# `compute_buffer_readback` — compute into a StructuredBuffer, copy it to a READBACK heap, verify 1024 elements on the CPU

Targets: `d3d12_compute_buffer_readback` (implemented and verified) and
`vulkan_compute_buffer_readback` (placeholder target — Vulkan side pending; see Key Vulkan steps) —
Shaders: `shaders/compute_readback.hlsl` (compute, `CSMain`) and
`shaders/compute_readback_present.hlsl` (fullscreen triangle present) — Sources:
`source/compute_buffer_readback/d3d12/`, `source/compute_buffer_readback/vulkan/` (pending) —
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

**Pending — not implemented and not verified.** `vulkan_compute_buffer_readback` is currently a
generated placeholder target (`int main() { return 0; }` in the build tree; see CMakeLists.txt).
`source/compute_buffer_readback/vulkan/` does not exist yet. The HLSL sources already compile to
SPIR-V (CMake builds `compute_readback.cs.spv`, `compute_readback_present.vs.spv` and `.ps.spv`
alongside the DXIL `.cso` files), and the agreed Vulkan contract is:

1. Input storage buffer (set 0 binding 0, read-only) filled from the same
   `common::GenerateComputeReadbackInput()` bytes; output storage buffer (set 0 binding 1,
   read-write) in device-local memory; a host-visible staging/readback buffer for the copy.
2. Push 16-byte `ReadbackParams` as compute push constants (`vkCmdPushConstants`,
   `VK_SHADER_STAGE_COMPUTE_BIT`), bind the two storage buffers, `vkCmdDispatch(2, 1, 1)` with
   `[numthreads(64,1,1)]` and 8 elements per thread.
3. After the dispatch: a compute shader-write memory barrier / graphics queue synchronization before
   the transfer reads the output buffer, then `vkCmdCopyBuffer` of 16,384 bytes into the host-visible
   staging buffer.
4. Submit and wait on a `VkFence` (`vkWaitForFences`, or `vkQueueWaitIdle`), then map the staging
   buffer and compare all 1024 x 4 floats against `common::ComputeReadbackExpected()` with tolerance
   0; same log wording (`[verify] 1024/1024 elements match (tolerance 0)`) and same exit-code
   policy on mismatch.
5. Present pass: fullscreen triangle (`vkCmdDraw(3, 1, 0, 0)`) reading the output buffer through a
   read-only storage buffer in the fragment shader (the present HLSL uses `StructuredBuffer` t0),
   with the same 32x32 cell mapping. No per-frame compute/readback.
6. `--expect-failure` uses the same `ConfigureExpectFailure(bool)` hook / `breakLastElement` push
   constant and must exit non-zero after catching element 1023 channel 0.
7. CMake already detects `source/compute_buffer_readback/vulkan/main.cpp` with
   `file(GLOB ... CONFIGURE_DEPENDS)` and swaps out the placeholder on the next configure.

Re-verify and update this section, the mapping table's Vulkan column and the Verification table
once the Vulkan sources land; do not treat the contract above as measured behaviour.

## D3D12 ↔ Vulkan mapping table

| D3D12 (measured) | Vulkan (contract — pending verification) |
| --- | --- |
| `StructuredBuffer<float4> gInput : register(t0)` + SRV descriptor `D3D12_SRV_DIMENSION_BUFFER`, `StructureByteStride = 16`, `NumElements = 1024` | Storage buffer (read-only) at set 0 binding 0, `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, range 16,384 bytes |
| `RWStructuredBuffer<float4> gOutput : register(u0)` + UAV descriptor (`ALLOW_UNORDERED_ACCESS`, `Format = UNKNOWN`, stride 16, `NumElements = 1024`) | Storage buffer (read-write) at set 0 binding 1, `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`; needs `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` |
| Input buffer: UPLOAD heap, `GENERIC_READ`, CPU `Map`/`memcpy`/`Unmap` with written range | Host-visible + host-coherent buffer with `VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT` (`VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`), `vkMapMemory`/`memcpy`/`vkUnmapMemory`; or staging copy |
| `b0` root constants, 4 DWORDs = 16 bytes (`SetComputeRoot32BitConstants(0, 4, &params, 0)`) | Push constants, 16 bytes (`VkPushConstantRange`, `VK_SHADER_STAGE_COMPUTE_BIT`), `vkCmdPushConstants`; shader compiled with `-DSPIRV_PUSH_CONSTANTS=1` maps `[[vk::push_constant]]` |
| `Dispatch(2, 1, 1)` with `[numthreads(64,1,1)]`, 8 elements per thread | `vkCmdDispatch(2, 1, 1)` with the same shader; 2 x 64 x 8 = 1024 |
| UAV barrier (`D3D12_RESOURCE_BARRIER_TYPE_UAV`) + transition `UNORDERED_ACCESS -> COPY_SOURCE` | `vkCmdPipelineBarrier` shader-write memory barrier (`COMPUTE_SHADER` -> `TRANSFER`) + buffer memory barrier; ensure queue/semaphore ordering before the copy submit |
| `CopyBufferRegion(readback, 0, output, 0, 16384)` where readback is `READBACK` heap `COPY_DEST` | `vkCmdCopyBuffer(staging, 0, output, 0, 1, &region)` into a host-visible buffer with `VK_BUFFER_USAGE_TRANSFER_DST_BIT`, size 16,384 |
| Output buffer created `COMMON`; explicit `COMMON -> UNORDERED_ACCESS` transition before `Dispatch` (avoids debug-layer "Ignoring InitialState ... Buffers are effectively COMMON") | Output buffer created with `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`; no initial layout for buffers, but a `VK_ACCESS_SHADER_WRITE_BIT` memory barrier is required between compute and transfer stages |
| Queue `Signal(fence)` + `SetEventOnCompletion` + `WaitForSingleObject` before `Map()` | `vkQueueSubmit` with a `VkFence`, `vkWaitForFences(VK_TRUE, UINT64_MAX)` (or `vkQueueWaitIdle`) before `vkMapMemory`; map only after the copy is complete |
| `Map(0, &readRange, &mapped)` / `memcpy` / `Unmap(0, &emptyWrittenRange)` on READBACK heap (`Map` illegal on DEFAULT) | `vkMapMemory` of host-visible staging buffer / `memcpy` / `vkUnmapMemory`; sizes and host-coherence must be handled explicitly (flush/invalidate if not coherent) |
| Output SRV (heap entry `[2]`, `t0`) read in present PS + `SetDescriptorHeaps` per command list | Read-only storage buffer descriptor at set 0 binding 0 in the fragment stage; bind descriptor set per command buffer; `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER` (not `SAMPLED_IMAGE`) |
| Present PSO: fullscreen triangle via `SV_VertexID`, `DrawInstanced(3, 1, 0, 0)`, `CULL NONE`, depth off, RTV format = back-buffer format | Graphics pipeline with empty vertex input, `vkCmdDraw(3, 1, 0, 0)`, cull none, depth test off, matching color attachment format |
| `--expect-failure` handled via `AppOptions::expectFailure` + `ConfigureExpectFailure(bool)`; shader uses `breakLastElement` root constant (16 B params, 4th DWORD padding) | Same shared `AppOptions`/hook; same 16-byte push constant block; same expected exit code 1 and mismatch at element 1023 channel 0 |
| Verification logs `[verify] 1024/1024 elements match (tolerance 0)` and `[verify] PASS: ...` | Must produce the same element-level messages and comparison semantics; not yet measured |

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
- **Assuming the Vulkan side is already measured.** `vulkan_compute_buffer_readback` is a
  placeholder stub and has no validation logs, no screenshot and no `--expect-failure` behaviour yet.
  The Vulkan column above is a contract; re-check every API detail after the Vulkan implementation
  lands.

## Verification

Measured on the D3D12 executable built from `master` + this change with
`build.bat clean vega` (95 steps, exit 0; 20 executables / 10 pairs, `d3d12_compute_buffer_readback.exe`
+ placeholder `vulkan_compute_buffer_readback.exe`). Shaders built: `compute_readback.cs.cso` 3992 B
(`.spv` 2036 B), `compute_readback_present.vs.cso` 3040 B (`.spv` 728 B),
`compute_readback_present.ps.cso` 3960 B (`.spv` 1300 B). Buffer log confirms input UPLOAD 16384 B,
output DEFAULT 16384 B, readback READBACK 16384 B, heap entries input SRV t0 / output UAV u0 /
output SRV t0.

| Check | D3D12 result | Vulkan result |
| --- | --- | --- |
| `build.bat clean vega` | PASS — exit 0, 95 steps, 20 executables; `d3d12_compute_buffer_readback.exe` (321,024 B) built from the new sources; `vulkan_compute_buffer_readback.exe` (51,712 B) is the generated placeholder | placeholder builds; no Vulkan implementation yet |
| `--frames 120` | exit 0; `[ERROR]` 0; `[WARN]` 0; `[INFO] [verify] 1024/1024 elements match (tolerance 0)`; `[INFO] [verify] PASS: 1024/1024 elements (4096/4096 channels) match the CPU reference exactly; readback path validated`; `Rendered 120 frames in total`; `D3D12 resources released` | pending (placeholder exits 0 with no validation) |
| Numeric readback check | 1024/1024 elements (4096/4096 float channels) exact; tolerance 0; generator values are exact binary fractions, so no rounding tolerance is needed | pending |
| `--frames 30 --freeze-time 0.723 --screenshot capture\readback.ppm --self-test` | exit 0; `[ERROR]` 0; `[WARN]` 0; `[verify] 1024/1024 elements match (tolerance 0)`; `[self-test] PASS: 917960 pixels differ from the clear color`; screenshot saved 1280x720, PPM 2,764,816 bytes; SHA-256 `DF36792903E6118CF353BF1371F97DE84469A9FE2D9F125FD9F930D89946E066` (two runs identical); PNG visual: full 32x32 grid of coloured blocks covering the frame, bottom-right last cell present | pending |
| Negative control `--expect-failure` (no `--frames` needed) | exit **1**; one frame rendered (`Rendered 1 frames in total`), `breakLastElement=1`; `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000 (delta -1.000000)`; `[ERROR] [verify] 1023/1024 elements match (tolerance 0); 1 value mismatch(es) in 1 element(s)`; `[verify] --expect-failure negative control OK: caught the deliberate last-element fault at element 1023 channel 0 (expected one less X); exiting non-zero as required` | pending |
| `--expect-failure` fault location | exactly one mismatch: element index 1023, channel 0, delta -1.0 (shader drops the final +1 on the last element's X); deliberate `[ERROR]` lines are expected for this run | pending |
| Dispatch / shader layout | `[numthreads(64,1,1)]`, 8 elements per thread, `Dispatch(2,1,1)` = 1024 elements; b0 16 B root constants (4 DWORDs) | same SPIR-V shader; not yet run |
| Dirty-worktree / tooling | only demo-owned files committed; `.gitignore`, `scripts/verify.ps1`, `docs/verification.md`, placeholder screenshots and other people's files left out | — |

The normal and frozen runs are expected to have zero `[ERROR]` and zero `[WARN]` lines; the
`--expect-failure` negative control is the only run that intentionally contains `[ERROR] [verify]`
lines and returns exit code 1. The generic `--self-test` passes because the 32x32 block image differs
from the black clear color in 917,960 of 921,600 pixels (some dark cells fall below the generic
`dr + dg + db > 24` threshold, which is fine; the pixel self-test only proves the frame is not
blank, while the readback comparison is the actual check).