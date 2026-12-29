# `gpu_timing` — 用时间戳查询测量 GPU 绘制一帧的耗时

你会看到：与 `depth_test` 相同的旋转立方体（没有新增着色器，也没有新增几何体），外加每渲染一帧就往 stdout 打印一行 `[TIMING] frame=<N> ms=<value>`，最后再打印汇总行。画面刻意做得很普通，因为这页讲的是计时机制本身。
目标：`d3d12_gpu_timing`、`vulkan_gpu_timing` —— HLSL：复用 `shaders/depth_test.hlsl`（`REUSE_SHADER_SET depth_test`，没有 `shaders/gpu_timing.hlsl`）—— 源码：`source/gpu_timing/d3d12/`、`source/gpu_timing/vulkan/`。

## 展示什么

- **硬件时间戳查询** —— GPU 有自己的 tick 计数器；时间戳查询会在命令流执行到指定位置时记录该计数器。在 pass 之前记录 `TOP_OF_PIPE`/`BeginQuery`、之后记录 `BOTTOM_OF_PIPE`/`EndQuery`，得到的就是 GPU 真正花在这一帧上的时间，不受 CPU 帧调度或 `Present` 节流影响。
- **每帧两次测量，放在 2 槽的小环里** —— 槽 0 = 帧开始，槽 1 = 帧结束。两个槽位每帧都会被重新写入，因此帧与帧之间必须重置/解析（两个 API 在这里不同：D3D12 在 `ResolveQueryData` 时隐式重置，Vulkan 需要显式 `vkCmdResetQueryPool`）。
- **一个 GPU→CPU 同步点** —— 时间戳位于 GPU 查询内存中；CPU 能读取之前必须等队列完成解析（D3D12 用 `Context::WaitForGpu()`，Vulkan 通过 `Context::WaitIdle()` 调用 `vkDeviceWaitIdle`）。本 demo 每帧都等待（简单、确定性），没有对回读做双缓冲。
- **单位换算** —— 时间戳计数器不是毫秒。D3D12 报告的是每秒 tick 数（`GetTimestampFrequency()`）；Vulkan 报告的是每 tick 纳秒数（`limits.timestampPeriod`）以及每个时间戳的有效位数（`timestampValidBits`）。两个 demo 都在最后才换算成毫秒，所以打印出的 `ms=` 值可以跨 API 对比量级。
- **固定、可解析的输出契约** —— 每个渲染帧一行裸 `[TIMING] frame=%u ms=%.4f`（帧号从 0 开始，取 `info.frameIndex`，不带 `[INFO]` 前缀），每行后 `fflush(stdout)`，然后是一行 `[INFO] [gpu_timing] summary: ...`，最后是 runner 惯有的 `Rendered N frames in total`。如果某帧的 `ms` 是非有限值或 `<= 0`，会打印 `[ERROR]` 并让进程以 `1` 退出（`ExitOk()` 返回 false）。

本 demo 的重点是 **查询对象的生命周期**：创建时间戳查询对象、在 pass 前后记录两个时间戳、让结果对 CPU 可见、重置，再把 tick 换算成时间。屏幕上的其余内容全是未修改的 `depth_test` 立方体。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_gpu_timing.exe --frames 120
.\out\debug\bin\vulkan_gpu_timing.exe --frames 120
```

- 屏幕上预期：黑色窗口里的一个彩色立方体，绕 Y 轴以 0.8 rad/s、绕 X 轴以 0.48 rad/s 旋转（相机与姿态和 `depth_test` 相同）。
- stdout 预期：`N` 行 `[TIMING] frame=0 ms=...` … `[TIMING] frame=N-1 ms=...`，接着
  `[INFO] [gpu_timing] summary: frames=N total_ms=... avg_ms=... min_ms=... max_ms=...`，
  然后 `[INFO] Rendered N frames in total` 以及 `[INFO] D3D12 resources released` /
  `[INFO] Vulkan resources released`。
- 控制：`ESC` 或关闭窗口退出；`--frames N` 在 N 帧后自动退出（`0` = 一直运行到关闭）。`--freeze-time <seconds>` 固定 `info.time`（立方体姿态）让截图可以比较：`--frames 30 --freeze-time 0.723 --screenshot out.ppm` 与 `--self-test` 的用法和 `depth_test` 完全一致。
- 成功退出码 `0`；失败或 GPU 时间无效时会打印 `[ERROR] ...` 并返回 `1`。
- 前置要求：GPU/驱动必须支持时间戳查询（`D3D12_QUERY_HEAP_TYPE_TIMESTAMP` / `VK_QUERY_TYPE_TIMESTAMP` 且 `timestampValidBits` 非零）；否则 demo 在 `Init` 阶段抛出明确错误。除仓库 README 外没有其它要求。

## D3D12 关键步骤

1. `CreateQueryHeap` —— 一个 `D3D12_QUERY_HEAP_DESC{ .Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = 2, .NodeMask = 0 }`；索引 0 是帧开始，索引 1 是帧结束。在 `CreateTimestampQueries` 中创建一次。
2. `CreateCommittedResource`（readback）—— 一个 16 字节缓冲（`2 * sizeof(uint64_t)`），位于 `D3D12_HEAP_TYPE_READBACK`，创建时状态为 `D3D12_RESOURCE_STATE_COPY_DEST`（这是 `ResolveQueryData` 要求的目态；readback 缓冲不需要离开这个状态）。`Queue()->GetTimestampFrequency(&m_timestampFrequency)` 返回每秒 tick 数，若为 0 则拒绝。
3. 每帧（`RenderFrame`）—— `BeginFrame` → `BeginRecording` → `RecordFrameBegin` 把 `EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0)` 作为**第一条**命令（在 back-buffer barrier 之前），然后执行 `depth_test` pass（barrier `PRESENT → RENDER_TARGET`、`OMSetRenderTargets` + 清颜色/深度、`SetGraphicsRootSignature`、`SetPipelineState`、`SetGraphicsRoot32BitConstants`、`DrawIndexedInstanced(36)`、barrier `RENDER_TARGET → PRESENT`），随后 `RecordFrameEndAndResolve` 调用 `EndQuery(..., 1)` 和 `ResolveQueryData(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, m_queryReadback, 0)`。解析会把两个 `uint64_t` 拷进 readback 缓冲，同时重置这两个查询供下一帧使用。
4. `cmdList->Close()` → `context.EndFrame(slot, cmdList)`（执行 + 呈现）→ `context.WaitForGpu()`（队列 fence）→ `ReadFrameMilliseconds`：`Map(0, nullptr, &mapped)`，读 `begin = timestamps[0]`、`end = timestamps[1]`，`Unmap`，返回 `(end - begin) * 1000.0 / m_timestampFrequency`。`WaitForGpu()` 保证解析在 `Map` 之前真正执行完。
5. 打印 —— `std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms); std::fflush(stdout);`；累计 `m_frameCount / m_totalMs / m_minMs / m_maxMs`；无效值会把 `m_timingOk = false`。
6. `Shutdown` —— 在 runner 最后的 `WaitForGpu()` 之后：释放 `m_cmdList`、`m_pipelineState`、`m_rootSignature`、各级缓冲、`m_dsvHeap`、`m_queryHeap`、`m_queryReadback`，全部在 `Context::Shutdown` 之前释放；summary 行在这里打印。

## Vulkan 关键步骤

1. `vkGetPhysicalDeviceProperties` + `vkGetPhysicalDeviceQueueFamilyProperties` —— `limits.timestampPeriod`（每 tick 纳秒数）是设备级的；`timestampValidBits` 是按队列族区分的，读取 `context.GraphicsQueueFamily()` 对应的那个。若 `timestampValidBits == 0` 或 `timestampPeriod <= 0`，demo 直接抛出，而不是打印垃圾数据。
2. `vkCreateQueryPool` —— `VkQueryPoolCreateInfo{ .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 }`；在 `Shutdown` 中用 `vkDestroyQueryPool` 销毁。不需要 readback 缓冲，因为结果直接用 `vkGetQueryPoolResults` 取回。
3. 每帧（`RenderFrame`）—— `frame = context.BeginFrame(); cmd = frame.cmd;` 然后 `vkBeginCommandBuffer`：
   - `RecordFrameReset` → `vkCmdResetQueryPool(cmd, m_queryPool, 0, 2)` —— 在 render pass 之外、写入之前；Vulkan 需要显式重置，因为它没有"解析会自动重置槽位"的行为；
   - `RecordFrameBegin` → `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, 0)`；
   - `depth_test` pass（2 个 clear value 的 `VkRenderPassBeginInfo`、`vkCmdBeginRenderPass`、`vkCmdBindPipeline`、`vkCmdPushConstants`、`vkCmdBindVertexBuffers`、`vkCmdBindIndexBuffer`、`vkCmdDrawIndexed(36)`、`vkCmdEndRenderPass`）；
   - `RecordFrameEnd` → `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, 1)`；
   - `vkEndCommandBuffer` → `context.EndFrame(frame)`（队列提交 + 呈现）→ `context.WaitIdle()`（`vkDeviceWaitIdle`，保证两个时间戳都写完）。
4. `ReadFrameMilliseconds` —— `vkGetQueryPoolResults(device, m_queryPool, 0, 2, sizeof(uint64_t) * 2, timestamps, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)`；`ticks = end - begin`，当 `timestampValidBits < 64` 时用 `(1 << timestampValidBits) - 1` 掩码；`ms = double(ticks) * double(timestampPeriod) * 1e-6`（ns → ms）。
5. 打印 —— 与 D3D12 孪生实现相同的 `std::printf("[TIMING] frame=%u ms=%.4f\n", frameIndex, ms); std::fflush(stdout);` 以及相同的 summary/统计/`ExitOk()` 逻辑，因此两边的日志流逐行同形。
6. `Shutdown` —— 按创建逆序：`vkDestroyQueryPool`、`vkDestroyPipeline`、`vkDestroyPipelineLayout`、顶点/索引 `vkDestroyBuffer` + `vkFreeMemory`、`vkDestroyFramebuffer`、深度 `vkDestroyImageView` / `vkDestroyImage` / `vkFreeMemory`、交换链颜色 `vkDestroyImageView`、`vkDestroyRenderPass` —— 都在 `Context::Shutdown` 销毁交换链之前完成。

## D3D12 ↔ Vulkan 对照表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| 查询对象 | `D3D12_QUERY_HEAP_DESC{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Count = 2 }` + `CreateQueryHeap` | `VkQueryPoolCreateInfo{ VK_QUERY_TYPE_TIMESTAMP, queryCount = 2 }` + `vkCreateQueryPool` |
| 帧开始标记 | `EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0)` | `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_queryPool, 0)` |
| 帧结束标记 | `EndQuery(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 1)` + `ResolveQueryData(m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, m_queryReadback, 0)` | `vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_queryPool, 1)` |
| 取值到 CPU | `ResolveQueryData` → `HEAP_TYPE_READBACK` 缓冲（`COPY_DEST`）→ `Map` / 读 / `Unmap` | `Context::WaitIdle()` 之后 `vkGetQueryPoolResults(..., VK_QUERY_RESULT_64_BIT \| VK_QUERY_RESULT_WAIT_BIT)`（命令缓冲内的替代路径：`vkCmdCopyQueryPoolResults` 拷到 host-visible 缓冲） |
| 帧间重置 | 隐式：`ResolveQueryData` 重置被解析的槽位 | 每个命令缓冲开头 `vkCmdResetQueryPool(cmd, m_queryPool, 0, 2)` |
| GPU→CPU 同步 | `context.WaitForGpu()`（队列 fence） | `context.WaitIdle()`（`vkDeviceWaitIdle`） |
| tick 单位 | `Queue()->GetTimestampFrequency(&m_timestampFrequency)` = 每秒 tick 数 | `VkPhysicalDeviceProperties::limits.timestampPeriod` = 每 tick 纳秒数；`VkQueueFamilyProperties::timestampValidBits` = 有效位数 |
| tick → ms | `(end - begin) * 1000.0 / m_timestampFrequency` | `double(ticks) * double(timestampPeriod) * 1e-6`（ticks 按 `timestampValidBits` 掩码） |
| 打印 | `std::printf("[TIMING] frame=%u ms=%.4f\n", ...); std::fflush(stdout);` | 相同的 `printf` / `fflush(stdout)` 与相同的 summary 文本 |
| 场景 | `depth_test` 的根签名、D32 深度、立方体 VB/IB、`depth_test` PSO（`depth_test.vs.cso` / `.ps.cso`） | `depth_test` 的 render pass、D32_SFLOAT 深度、立方体 VB/IB、`depth_test` 管线（`depth_test.vs.spv` / `.ps.spv`） |
| 清理 | `m_queryHeap.Reset(); m_queryReadback.Reset();` 与其它 ComPtr 一起 | `vkDestroyQueryPool` + `depth_test` 的销毁顺序 |

## 踩坑

- **所有 `ms=` 值小得离谱（比如 `0.0008` 而不是 `0.083`）或大得离谱（×1000）** —— 时间戳计数器不是毫秒。D3D12 的单位来自 `GetTimestampFrequency()` 的每秒 tick 数（测试机上 100000000 ticks/s，即 10 ns/tick，不是 1e9）；Vulkan 的单位来自 `limits.timestampPeriod` 的每 tick 纳秒数（同一台机器上是 10.000 ns/tick），所以原始 tick 差必须乘周期，而不是除以 1e6。D3D12 除以频率（`* 1000.0 / frequency`）；Vulkan 乘 `timestampPeriod`（`* 1e-6`）。两个 demo 最后都落到毫秒，这也是日志里唯一显示的单位。
- **Vulkan validation 报 "query ... was not reset before being written" / 拿到上一帧的陈旧值** —— D3D12 的 `ResolveQueryData` 会隐式重置被解析的槽位，所以照搬同一套心智模型会漏掉 Vulkan 的重置；Vulkan 每帧都必须在命令缓冲开头、**任何 render pass 之外**、且两次 `vkCmdWriteTimestamp` 之前调用 `vkCmdResetQueryPool(cmd, pool, 0, 2)`。漏掉时要么报 validation 错误，要么得到负值/接近零的 `ms`，使 `ExitOk()` 为 false 并以 1 退出（"invalid GPU time on frame ..."）。
- **首帧或后续帧报 `ms=0.0000`，或者值跳到上一帧的时间** —— CPU 在 GPU 完成前读取了查询。D3D12 需要在 `EndFrame` 与 `Map` 之间 `WaitForGpu()`；Vulkan 需要在 `vkGetQueryPoolResults` 之前 `WaitIdle()`（或提交上挂 fence）—— `VK_QUERY_RESULT_WAIT_BIT` 只在设备内等待查询，不替代 host 同步，也不能让第 0 帧尚未写入的查询变成有效。本 demo 每帧都等待，所以只有测量最终确定后才打印该行。
- **计数器回绕后 `ms` 巨大异常，或某些队列族高位看起来是随机的** —— 时间戳只保证低 `timestampValidBits` 位有效（测试机的图形队列是 64，但其它队列族/驱动可能更少）。当 `timestampValidBits < 64` 时用 `(1ULL << timestampValidBits) - 1` 给 tick 差做掩码，并请求 64 位结果（`VK_QUERY_RESULT_64_BIT`）—— 不加这个标志时 `vkGetQueryPoolResults` 返回默认的 32 位截断值，在 10 ns/tick 下大约每 43 秒就回绕一次。
- **两个后端为同一帧打印的 `ms` 数值不同** —— 不是 bug。同一块 GPU 上 D3D12 与 Vulkan 的提交/呈现开销和调度不同（`--frames 120` 实测：Vulkan 汇总 avg 0.0905 ms、min 0.0670、max 0.1426；D3D12 avg 0.0969、min 0.0689、max 0.1336）。时间戳测的也是 GPU 时钟，不是跨厂商/驱动的可移植基准，而且数值包含开始时间戳执行时流上已经排队的任务。跨后端只做结构性比较（每帧一行、帧号 0..N-1、`ms > 0`），绝不做逐位比较。
- **门禁不能跨后端或跨运行断言计时数值** —— GPU 时间天然不确定（同一二进制多次运行的抖动与 D3D12↔Vulkan 差值相当），所以 `scripts/verify.ps1` 只检查结构：退出码 0、零 `[ERROR]` / 意外的 `[WARN]`、恰有 `N` 行匹配 `Rendered N frames in total` 的 `[TIMING]` 记录、帧号 `0..N-1`、每个 `ms` 有限且落在合理范围（本机为 0.01–5000 ms），以及 summary 行。`gpu_timing` 的截图比较仍然有效，因为它渲染的是未修改的 `depth_test` 立方体，但那证明的是*画面*一致，不是计时；像素 diff 对查询池没有意见。
- **`--freeze-time` 不改变计时** —— 它只固定 `info.time`，让立方体姿态（进而截图）确定。GPU 仍然绘制同一个 pass，`[TIMING]` 行也按同样方式测量；只有在比较截图时才给两个后端都传 `--freeze-time 0.723`。
- **`vkCreateSwapchainKHR(): pCreateInfo->flags has ... VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`** —— 仅 Vulkan 的 validation layer 警告，来自 `vk::Context` 的零初始化 flags；共享白名单（`scripts/known-warnings.txt`、`docs/verification.md`）里的已知误报，不是本 demo 的缺陷（与其它 Vulkan demo 相同）。

## 验证

| 检查项 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（带 `gpu_timing` CMake 段的 T41 worktree 中执行 `build.bat debug`） | PASS —— `d3d12_gpu_timing` 链接成功 | PASS —— `vulkan_gpu_timing` 由真实源码 `source/gpu_timing/vulkan/*` 链接 |
| `--frames 120` 退出码 | 0 | 0 |
| `--frames 120` 的 `[TIMING]` 行数 | 120（`frame=0 .. frame=119`） | 120（`frame=0 .. frame=119`） |
| stdout 中的 `[ERROR]` 行数 | 0 | 0 |
| `[WARN]` / validation 行 | 0 | 1 —— 白名单里的 `vkCreateSwapchainKHR` MUTABLE_FORMAT 误报（见 `docs/verification.md`） |
| 查询创建日志行 | `[INFO] [gpu_timing] timestamp query heap ready: 2 queries (begin=0, end=1), readback buffer 16 bytes, timestamp frequency=100000000 ticks/s` | `[INFO] [gpu_timing] timestamp query pool ready: 2 queries (begin=0, end=1), timestampPeriod=10.000 ns/tick, timestampValidBits=64` |
| 最后日志行（`--frames 120`） | `[INFO] [gpu_timing] summary: frames=120 total_ms=11.6268 avg_ms=0.0969 min_ms=0.0689 max_ms=0.1336` / `[INFO] Rendered 120 frames in total` / `[INFO] D3D12 resources released` | `[INFO] [gpu_timing] summary: frames=120 total_ms=10.8632 avg_ms=0.0905 min_ms=0.0670 max_ms=0.1426` / `[INFO] Rendered 120 frames in total` / `[INFO] Vulkan resources released` |
| `vulkan_gpu_timing.exe --frames 30 --freeze-time 0.723`（任务样例） | — | 退出码 0；30 行 `[TIMING]`：`[TIMING] frame=0 ms=0.0832`、`[TIMING] frame=1 ms=0.1402`、`[TIMING] frame=2 ms=0.0753` … `[TIMING] frame=29 ms=0.1650`；`[INFO] [gpu_timing] summary: frames=30 total_ms=2.8169 avg_ms=0.0939 min_ms=0.0722 max_ms=0.1650`；所有 `ms` 有限且 > 0 |
| `--self-test`（`--frames 3 --freeze-time 0.723 --self-test`） | — | PASS —— `[INFO] [self-test] PASS: 170120 pixels differ from the clear color`（退出码 0） |
| 截图像素比较（`ΔRGB ≤ 8`；两端都传 `--frames 30 --freeze-time 0.723 --screenshot`） | 1280x720 PPM P6，2,764,816 字节，SHA-256 `DE0748E749065E1673C37BD1F3C26F24F871EB394A7F6704A5314C33240E9121` | **逐字节一致** —— 0 个不同像素，SHA-256 与尺寸都相同（t = 0.723 的未修改 `depth_test` 立方体）—— **PASS** |
| 回归门禁 `scripts/verify.ps1` | `gpu_timing` 的门禁运行 + `docs/verification.md` 基线由后续文档任务（ORION，T43）刷新；本页报告的是上面的实测结果 | 同左 |

结果：PASS —— 两个后端都能构建并以退出码 0 跑完 120 帧，零 `[ERROR]`，仅剩白名单里的 Vulkan 交换链警告；每渲染一帧恰好一行 `[TIMING]`，数值为正有限毫秒；冻结后的立方体截图在 D3D12 与 Vulkan 之间逐字节一致。计时数值本身依赖硬件/运行，只做结构性检查，不在后端间比较。工具：`scripts/verify.ps1` 构建表中的每个 demo 并运行 `--frames 120`；基线见 [verification.md](verification.md)。

---

### 提交本页前的自查清单

- [x] 七个章节保持不变：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 / D3D12 ↔ Vulkan 对照表 / 踩坑 / 验证。
- [x] demo 名与目录 `source/gpu_timing/`、复用的着色器集 `depth_test`、目标 `d3d12_gpu_timing` / `vulkan_gpu_timing` 一致。
- [x] 页面中的 API 名都在源码中原样出现。
- [x] 验证数字来自真实实测，不是估算。
- [x] `docs/learning-path.md` 链接到本页，状态板不再把该 demo 标为 planned。