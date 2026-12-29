# `gpu_timing` — measure how long the GPU takes to draw one frame with timestamp queries

What you will see: the same spinning cube as `depth_test` (no new shaders, no new geometry) plus one `[TIMING] frame=<N> ms=<value>` line on stdout for every rendered frame, followed by a summary. The picture is deliberately boring so the example is about the timing mechanism.
Targets: `d3d12_gpu_timing`, `vulkan_gpu_timing` — HLSL: reuses `shaders/depth_test.hlsl` (`REUSE_SHADER_SET depth_test`, no `shaders/gpu_timing.hlsl`) — Sources: `source/gpu_timing/d3d12/`, `source/gpu_timing/vulkan/`.

## What it shows

- **Hardware timestamp queries** — the GPU has its own tick counter; a timestamp query records that counter when the command stream reaches a chosen point. Recording `TOP_OF_PIPE`/`BeginQuery` before the pass and `BOTTOM_OF_PIPE`/`EndQuery` after it gives the time the GPU actually spent executing the frame, independent of CPU frame pacing or `Present` throttling.
- **Two measurements per frame, in a small ring of 2 slots** — slot 0 = frame begin, slot 1 = frame end. Both slots are written again every frame, so they must be reset/resolved between frames (the two APIs differ here: D3D12 resets implicitly on `ResolveQueryData`, Vulkan needs an explicit `vkCmdResetQueryPool`).
- **A GPU→CPU synchronization point** — the timestamps live in GPU query memory; before the CPU can read them the queue must have finished the resolve (`Context::WaitForGpu()` on D3D12, `vkDeviceWaitIdle` via `Context::WaitIdle()` on Vulkan). This demo waits every frame (simple and deterministic) instead of double-buffering the readback.
- **Unit conversion** — timestamp counters are not in milliseconds. D3D12 reports ticks per second (`GetTimestampFrequency()`); Vulkan reports nanoseconds per tick (`limits.timestampPeriod`) and valid bits per timestamp (`timestampValidBits`). Both demos convert to milliseconds at the very end so the printed `ms=` values are comparable across APIs.
- **A fixed, parseable output contract** — one bare `[TIMING] frame=%u ms=%.4f` line per rendered frame (0-based `info.frameIndex`, no `[INFO]` prefix), `fflush(stdout)` after every line, then a `[INFO] [gpu_timing] summary: ...` line, then the runner's usual `Rendered N frames in total`. A frame whose `ms` is non-finite or `<= 0` logs `[ERROR]` and makes the process exit `1` (`ExitOk()` returns false).

The point of this demo is **the query lifecycle**: create a timestamp query object, record two timestamps around the pass, make the results visible to the CPU, reset, and convert ticks to time. Everything else on screen is the unchanged `depth_test` cube.

## How to run

```powershell
.\out\debug\bin\d3d12_gpu_timing.exe --frames 120
.\out\debug\bin\vulkan_gpu_timing.exe --frames 120
```

- Expected on screen: one colored cube on a black window, rotating about Y at 0.8 rad/s and about X at 0.48 rad/s (same camera and pose as `depth_test`).
- Expected on stdout: `N` lines `[TIMING] frame=0 ms=...` … `[TIMING] frame=N-1 ms=...`, then
  `[INFO] [gpu_timing] summary: frames=N total_ms=... avg_ms=... min_ms=... max_ms=...`,
  then `[INFO] Rendered N frames in total` and `[INFO] D3D12 resources released` /
  `[INFO] Vulkan resources released`.
- Controls: `ESC` or close the window to exit; `--frames N` exits automatically after N frames (`0` = run until closed). `--freeze-time <seconds>` pins `info.time` (the cube pose) so screenshots stay comparable: `--frames 30 --freeze-time 0.723 --screenshot out.ppm` and `--self-test` work exactly as on `depth_test`.
- Exit code `0` on success; a failure or an invalid GPU time prints `[ERROR] ...` and returns `1`.
- Requirements: the GPU/driver must support timestamp queries (`D3D12_QUERY_HEAP_TYPE_TIMESTAMP` / `VK_QUERY_TYPE_TIMESTAMP` with a non-zero `timestampValidBits`); otherwise the demo throws during `Init` with a clear error. Nothing else beyond the repository README.

## Key D3D12 steps

1. `CreateQueryHeap` — one `D3D12_QUERY_HEAP_DESC{ .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 2, .NodeMask = 0 }`; index 0 is frame begin, index 1 is frame end. Created once in `CreateTimestampQueries`.
2. `CreateCommittedResource` (readback) — a 16-byte buffer (`2 * sizeof(uint64_t)`) on `D3D12_HEAP_TYPE_READBACK`, created in `D3D12_RESOURCE_STATE_COPY_DEST` (the required destination state for `ResolveQueryData`; a readback buffer never needs to leave that state). `Queue()->GetTimestampFrequency(&m_timestampFrequency)` returns ticks per second and is rejected if zero.
3. Per frame (`RenderFrame`) — `BeginFrame` → `BeginRecording` → `RecordFrameBegin` calls `EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0)` as the **first** command (before the back-buffer barrier), then the `depth_test` pass (barrier `PRESENT → RENDER_TARGET`, `OMSetRenderTargets` + clear color/depth, `SetGraphicsRootSignature`, `SetPipelineState`, `SetGraphicsRoot32BitConstants`, `DrawIndexedInstanced(36)`, barrier `RENDER_TARGET → PRESENT`), then `RecordFrameEndAndResolve` calls `EndQuery(..., 1)` followed by `ResolveQueryData(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, m_queryReadback, 0)`. Resolving copies both `uint64_t` values into the readback buffer and resets the two queries for the next frame.
4. `cmdList->Close()` → `context.EndFrame(slot, cmdList)` (execute + present) → `context.WaitForGpu()` (queue fence) → `ReadFrameMilliseconds`: `Map(0, nullptr, &mapped)`, read `begin = timestamps[0]`, `end = timestamps[1]`, `Unmap`, return `(end - begin) * 1000.0 / m_timestampFrequency`. `WaitForGpu()` is what guarantees the resolve actually executed before `Map`.
5. Printing — `std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms); std::fflush(stdout);`; accumulate `m_frameCount / m_totalMs / m_minMs / m_maxMs`; invalid values set `m_timingOk = false`.
6. `Shutdown` — after the runner's final `WaitForGpu()`: `m_cmdList`, `m_pipelineState`, `m_rootSignature`, buffers, `m_dsvHeap`, `m_queryHeap`, `m_queryReadback`, all released before `Context::Shutdown`; the summary line is printed here.

## Key Vulkan steps

1. `vkGetPhysicalDeviceProperties` + `vkGetPhysicalDeviceQueueFamilyProperties` — `limits.timestampPeriod` (nanoseconds per tick) is device-wide; `timestampValidBits` is per queue family and is read for `context.GraphicsQueueFamily()`. If `timestampValidBits == 0` or `timestampPeriod <= 0` the demo throws instead of printing garbage.
2. `vkCreateQueryPool` — `VkQueryPoolCreateInfo{ .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 }`; destroyed with `vkDestroyQueryPool` in `Shutdown`. No readback buffer is needed because the results are fetched directly with `vkGetQueryPoolResults`.
3. Per frame (`RenderFrame`) — `frame = context.BeginFrame(); cmd = frame.cmd;` then `vkBeginCommandBuffer`:
   - `RecordFrameReset` → `vkCmdResetQueryPool(cmd, m_queryPool, 0, 2)` — outside the render pass, before the writes; Vulkan requires the reset because it has no implicit "resolve resets the slot" behaviour;
   - `RecordFrameBegin` → `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, 0)`;
   - the `depth_test` pass (`VkRenderPassBeginInfo` with 2 clear values, `vkCmdBeginRenderPass`, `vkCmdBindPipeline`, `vkCmdPushConstants`, `vkCmdBindVertexBuffers`, `vkCmdBindIndexBuffer`, `vkCmdDrawIndexed(36)`, `vkCmdEndRenderPass`);
   - `RecordFrameEnd` → `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, 1)`;
   - `vkEndCommandBuffer` → `context.EndFrame(frame)` (queue submit + present) → `context.WaitIdle()` (`vkDeviceWaitIdle`, so both timestamps are written).
4. `ReadFrameMilliseconds` — `vkGetQueryPoolResults(device, m_queryPool, 0, 2, sizeof(uint64_t) * 2, timestamps, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)`; `ticks = end - begin`, masked with `(1 << timestampValidBits) - 1` when `timestampValidBits < 64`; `ms = double(ticks) * double(timestampPeriod) * 1e-6` (ns → ms).
5. Printing — the same `std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms); std::fflush(stdout);` and the same summary/statistics/`ExitOk()` logic as the D3D12 twin, so the two log streams are line-for-line the same shape.
6. `Shutdown` — reverse of creation: `vkDestroyQueryPool`, `vkDestroyPipeline`, `vkDestroyPipelineLayout`, vertex/index `vkDestroyBuffer` + `vkFreeMemory`, `vkDestroyFramebuffer`, depth `vkDestroyImageView` / `vkDestroyImage` / `vkFreeMemory`, swap-chain color `vkDestroyImageView`s, `vkDestroyRenderPass` — before `Context::Shutdown` destroys the swap chain.

## D3D12 ↔ Vulkan mapping table

| Step | D3D12 | Vulkan |
| --- | --- | --- |
| Query object | `D3D12_QUERY_HEAP_DESC{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Count = 2 }` + `CreateQueryHeap` | `VkQueryPoolCreateInfo{ VK_QUERY_TYPE_TIMESTAMP, queryCount = 2 }` + `vkCreateQueryPool` |
| Frame start marker | `EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0)` | `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, 0)` |
| Frame end marker | `EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1)` + `ResolveQueryData(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, m_queryReadback, 0)` | `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, 1)` |
| Getting values to the CPU | `ResolveQueryData` → `HEAP_TYPE_READBACK` buffer (`COPY_DEST`) → `Map` / read / `Unmap` | `vkGetQueryPoolResults(..., VK_QUERY_RESULT_64_BIT \| VK_QUERY_RESULT_WAIT_BIT)` after `Context::WaitIdle()` (in-command-buffer alternative: `vkCmdCopyQueryPoolResults` into a host-visible buffer) |
| Reset between frames | implicit: `ResolveQueryData` resets the resolved slots | `vkCmdResetQueryPool(cmd, m_queryPool, 0, 2)` at the top of every command buffer |
| GPU→CPU sync | `context.WaitForGpu()` (queue fence) | `context.WaitIdle()` (`vkDeviceWaitIdle`) |
| Tick unit | `Queue()->GetTimestampFrequency(&m_timestampFrequency)` = ticks per second | `VkPhysicalDeviceProperties::limits.timestampPeriod` = nanoseconds per tick; `VkQueueFamilyProperties::timestampValidBits` = valid bits |
| Ticks → ms | `(end - begin) * 1000.0 / m_timestampFrequency` | `double(ticks) * double(timestampPeriod) * 1e-6` (ticks masked to `timestampValidBits`) |
| Printing | `std::printf("[TIMING] frame=%u ms=%.4f\n", ...); std::fflush(stdout);` | same `printf` / `fflush(stdout)` and same summary text |
| Scene | `depth_test` root signature, D32 depth, cube VB/IB, `depth_test` PSO (`depth_test.vs.cso` / `.ps.cso`) | `depth_test` render pass, D32_SFLOAT depth, cube VB/IB, `depth_test` pipeline (`depth_test.vs.spv` / `.ps.spv`) |
| Cleanup | `m_queryHeap.Reset(); m_queryReadback.Reset();` with the other ComPtrs | `vkDestroyQueryPool` + the depth_test destruction order |

## Things that bite

- **All `ms=` values are absurdly small (e.g. `0.0008` instead of `0.083`) or absurdly large (×1000)** — timestamp counters are not milliseconds. D3D12's unit is ticks per second from `GetTimestampFrequency()` (on the test machine 100000000 ticks/s, i.e. 10 ns/tick — not 1e9); Vulkan's unit is nanoseconds per tick from `limits.timestampPeriod` (10.000 ns/tick on the same machine), so a raw tick difference has to be multiplied by the period, not divided by 1e6. Divide by the frequency (`* 1000.0 / frequency`) on D3D12; multiply by `timestampPeriod` (`* 1e-6`) on Vulkan. Both demos end up in milliseconds, which is the only value the log shows.
- **Vulkan validation error "query ... was not reset before being written" / stale values from the previous frame** — D3D12's `ResolveQueryData` resets the resolved slots implicitly, so a shared mental model skips the reset on Vulkan; Vulkan requires `vkCmdResetQueryPool(cmd, pool, 0, 2)` at the start of the command buffer every frame, **outside** any render pass and **before** both `vkCmdWriteTimestamp` calls. Forgetting it shows up as a validation error, or as negative/near-zero `ms` values that make `ExitOk()` false and the process exit 1 ("invalid GPU time on frame ...").
- **First frame or later frames report `ms=0.0000`, or values jump to the previous frame's time** — the CPU read the query before the GPU finished. D3D12 needs `WaitForGpu()` between `EndFrame` and `Map`; Vulkan needs `WaitIdle()` (or a fence on the submit) before `vkGetQueryPoolResults` — `VK_QUERY_RESULT_WAIT_BIT` only waits for the query inside the device, it does not replace host synchronization and does not make an unwritten query valid on frame 0. In this demo every frame waits, so the line prints only after the measurement is final.
- **Huge bogus `ms` after the counter wraps, or the high bits look random on some queue families** — a timestamp is only guaranteed in its low `timestampValidBits` bits (64 on the test machine's graphics queue, but other queue families/drivers report fewer). Mask the tick difference with `(1ULL << timestampValidBits) - 1` when `timestampValidBits < 64`, and request 64-bit results (`VK_QUERY_RESULT_64_BIT`) — without the flag `vkGetQueryPoolResults` returns the default 32-bit truncated values, which wrap every ~43 s at 10 ns/tick.
- **The two backends print different `ms` numbers for the same frame** — not a bug. On the same GPU the submission/present overhead and scheduling differ between D3D12 and Vulkan (measured at `--frames 120`: Vulkan summary avg 0.0905 ms, min 0.0670, max 0.1426; D3D12 avg 0.0969, min 0.0689, max 0.1336). Timestamps also measure a GPU clock that is not a portable reference across vendors/drivers, and the value includes whatever work was already queued on the stream when the begin timestamp executed. Compare backends only structurally (one line per frame, frame indices 0..N-1, `ms > 0`), never digit-for-digit.
- **The gate must not assert timing values across backends or runs** — GPU time is nondeterministic by nature (run-to-run jitter of the same binary is comparable to the D3D12↔Vulkan difference), so `scripts/verify.ps1` can only check structure: exit code 0, zero `[ERROR]` / unexpected `[WARN]`, exactly `N` `[TIMING]` lines matching `Rendered N frames in total`, frame indices `0..N-1`, each `ms` finite and in a sane range (0.01–5000 ms on this machine), and the summary line. The screenshot comparison still works for `gpu_timing` because the rendered pass is the unchanged `depth_test` cube, but it proves the *picture* is identical, not the timing — a pixel diff has no opinion about query pools.
- **`--freeze-time` does not change the timing** — it only pins `info.time` so the cube pose (and therefore the screenshots) is deterministic. The GPU still draws the same pass, and the `[TIMING]` lines are measured the same way; use `--freeze-time 0.723` on both backends only when comparing screenshots.
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** — validation layer warning on Vulkan only, from `vk::Context` with zero-initialized flags; known false positive on the shared whitelist (`scripts/known-warnings.txt`, `docs/verification.md`), not a defect of this demo (same as every other Vulkan demo).

## Verification

| Check | D3D12 | Vulkan |
| --- | --- | --- |
| Build (`build.bat debug` in the T41 worktree with the `gpu_timing` CMake segment) | PASS — `d3d12_gpu_timing` linked | PASS — `vulkan_gpu_timing` linked from the real sources `source/gpu_timing/vulkan/*` |
| `--frames 120` exit code | 0 | 0 |
| `[TIMING]` lines for `--frames 120` | 120 (`frame=0 .. frame=119`) | 120 (`frame=0 .. frame=119`) |
| `[ERROR]` lines in stdout | 0 | 0 |
| `[WARN]` / validation lines | 0 | 1 — whitelisted `vkCreateSwapchainKHR` MUTABLE_FORMAT false positive (see `docs/verification.md`) |
| Query setup log line | `[INFO] [gpu_timing] timestamp query heap ready: 2 queries (begin=0, end=1), readback buffer 16 bytes, timestamp frequency=100000000 ticks/s` | `[INFO] [gpu_timing] timestamp query pool ready: 2 queries (begin=0, end=1), timestampPeriod=10.000 ns/tick, timestampValidBits=64` |
| Last log lines (`--frames 120`) | `[INFO] [gpu_timing] summary: frames=120 total_ms=11.6268 avg_ms=0.0969 min_ms=0.0689 max_ms=0.1336` / `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] [gpu_timing] summary: frames=120 total_ms=10.8632 avg_ms=0.0905 min_ms=0.0670 max_ms=0.1426` / `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `vulkan_gpu_timing.exe --frames 30 --freeze-time 0.723` (task sample) | — | exit 0; 30 `[TIMING]` lines: `[TIMING] frame=0 ms=0.0832`, `[TIMING] frame=1 ms=0.1402`, `[TIMING] frame=2 ms=0.0753`, … `[TIMING] frame=29 ms=0.1650`; `[INFO] [gpu_timing] summary: frames=30 total_ms=2.8169 avg_ms=0.0939 min_ms=0.0722 max_ms=0.1650`; all `ms` finite and > 0 |
| `--self-test` (`--frames 3 --freeze-time 0.723 --self-test`) | — | PASS — `[INFO] [self-test] PASS: 170120 pixels differ from the clear color` (exit 0) |
| Screenshot comparison (`ΔRGB ≤ 8`; both `--frames 30 --freeze-time 0.723 --screenshot`) | 1280x720 PPM P6, 2,764,816 bytes, SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121` | **byte-identical** — 0 differing pixels, same SHA-256 and size (the unchanged `depth_test` cube at t = 0.723) — **PASS** |
| Regression gate `scripts/verify.ps1` | gate run + `docs/verification.md` baseline for `gpu_timing` are refreshed in a separate docs task (ORION, T43); this page reports the measured runs above | same |

Result: PASS — both backends build and run 120 frames with exit 0, zero `[ERROR]`, only the whitelisted Vulkan swapchain warning, exactly one `[TIMING]` line per rendered frame with positive finite milliseconds, and the frozen cube screenshot is byte-identical across D3D12 and Vulkan. Timing values themselves are hardware/run dependent and are checked structurally, not compared between backends. Tooling: `scripts/verify.ps1` builds every demo in the table and runs `--frames 120`; the baseline lives in [verification.md](verification.md).

---

### Checklist before committing this page

- [x] Headings are exactly: What it shows / How to run / Key D3D12 steps / Key Vulkan steps / D3D12 ↔ Vulkan mapping table / Things that bite / Verification.
- [x] The demo name matches the directory `source/gpu_timing/`, the reused shader set `depth_test`, and the targets `d3d12_gpu_timing` / `vulkan_gpu_timing`.
- [x] Every API name in the page appears verbatim in the source.
- [x] The verification numbers are copied from a real run, not estimated.
- [ ] `docs/learning-path.md` links to this page and no longer marks the demo as planned. (Updated in this change.)