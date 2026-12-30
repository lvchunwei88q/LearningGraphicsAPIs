# 回归验证

一条命令回答“这个仓库现在还是健康的吗？”：

```powershell
pwsh scripts/verify.ps1
```

下文全部以这个入口为准。路径都相对于仓库根目录，脚本里不硬编码路径，退出码承载最终判定，因此门禁可以无人值守运行（CI 风格：无提示、无 UI 交互）。

## 门禁做了什么

1. **构建（Build）**— 运行 `build.bat clean`（默认 `debug`，`-Config release` 时用 `release`），
   保证被测二进制来自当前源码而不是陈旧的构建树。构建失败会以非零退出码终止门禁（见
   [构建脚本契约](#构建脚本契约t7)）；构建成功后门禁还会检查每个可执行文件的修改时间晚于构建开始时刻，所以
   “在昨天的二进制上 4/4 PASS”不会发生。只想重跑检查时可用 `-SkipBuild` 跳过构建。
2. **发现目标（Discover targets）**— 枚举 `out/<config>/bin` 下所有 `*.exe`。没有硬编码：新加入
   `CMakeLists.txt` 的 demo 下一次运行会被自动纳入，无需改脚本。
3. **无头运行（Run headless）**— 每个可执行文件以 `--frames 120` 运行，demo 在固定帧数后自行退出，
   不需要人手动关窗口。卡死的 demo 会在 `-TimeoutSec`（默认 120 秒）后被终止并记为 `FAIL`。
4. **收集证据（Collect evidence）**— 每个目标记录退出码，并把 stdout 解析为
   `[INFO]` / `[WARN]` / `[ERROR]` 记录。没有标签的行（Vulkan 验证层在其警告下打印的缩进续行）
   归属于其上方那条记录，所以白名单条目可以在整条消息任意位置匹配。
5. **判定（Decide）**— 只有同时满足以下条件目标才为 `PASS`：退出码为 `0`、没有
   `[ERROR]` 记录、每条 `[WARN]` 记录都匹配 `scripts/known-warnings.txt`，**并且**
   日志包含结尾的 `[INFO] Rendered <N> frames in total` 行（帧数与请求一致）。最后一条是因为空的或
   半接线的二进制（目标仍链接到占位符，或者 demo 遇到未知参数直接退出）会以退出码 `0` 结束却不打印任何内容，
   否则会被判成 `PASS`。只有全部目标通过脚本才退出 `0`；否则退出 `1` 并列出失败目标。
6. **比较后端（Compare the backends）**— 同时存在 `d3d12_<name>` 和 `vulkan_<name>` 的名字都会以
   `--frames <PixelFrames> --freeze-time <FreezeTime>` 捕获一次，两份 PPM 由 `scripts/compare-ppm.ps1`
   逐像素比较。至少 `100 - PixelMaxDiffPct` 百分比的像素落在 `PixelTolerance` 内（默认：99.5% 的像素每通道误差不超过 8）
   时该对 `PASS`。这是唯一能发现错误绕序、深度函数或矩阵约定的检查，因为这些错误会让日志完全干净。
   可用 `-SkipPixel` 跳过。`-FunctionalDemos` 中列出的 demo 会故意不进入这一步（见
   [功能检查：resize_swapchain_rebuild](#功能检查resize_swapchain_rebuild)）。
7. **功能检查（Functional checks）**— 无法逐像素比较的 demo（当前为
   `resize_swapchain_rebuild`、`compute_buffer_readback`）或需要故意故障运行的 demo，改走脚本化模式。
   `resize_swapchain_rebuild` 运行 `--resize-test`：每个后端必须退出 `0`、不打印 `[ERROR]` 记录、打印
   `-MinResizeStages`（默认 4）条 `[resize-test] stage N/M` 记录，并且至少打印
   `-MinResizeEvents`（默认 3）行包含 `resize` 的内容，即确实发生了重建的证据。`compute_buffer_readback` 运行
   `--expect-failure`：必须**非零**退出并打印 `MISMATCH` 记录加 `negative control OK`，这才证明回读自检确实会失败。

   计数口径是**按 demo，而不是按行**：表格为诊断每个后端打印一行，但 `resize_swapchain_rebuild` 算一个功能检查，
   `compute_buffer_readback` 算一个。一个 demo 只有其所有行都通过才算 PASS；一行红则该 demo 失败，一个 demo 失败则整个门禁失败。
   第 9 步会加入第三项检查（`gpu_timing`），因此今天末尾显示 `3 functional check(s)`。
8. **数值判定（Numerical verdicts）**— 名字列在 `-NumericDemos` 中的目标（当前为
   `compute_buffer_readback`）还必须在正常的 `--frames 120` 运行中打印 `[INFO] [verify] PASS:`。帧数和干净的日志只能证明画过画面，
   不能证明 GPU 到 CPU 的比较仍然执行了。
9. **计时 demo 的结构化检查**— 列在 `-TimingDemos` 中的 demo（当前为 `gpu_timing`，自 master@f30b4e7 起两个后端均已构建）测量 GPU 时间，
   并为每个渲染帧打印一条 `[TIMING] frame=<N> ms=<v>` 记录。毫秒数随 GPU 与驱动变化，因此该 demo 从不跨后端比较，也从不进入像素表；
   门禁改为检查正常 `--frames 120` 运行中报告的*形状*：恰好 `-Frames` 条记录、帧号唯一、每个值有限且位于 `(0, 60000]` ms 内，
   并且均值位于 `[MinTimingAvgMs 0.01, MaxTimingAvgMs 5000]` 内。列在 `-TimingDemos` 但任何后端都未构建的 demo 不产生行也不计数，
   所以这个槽位只在 demo 存在时才增长；构建了 `gpu_timing` 后末尾显示 `3 functional check(s)`。见
   [结构化检查：gpu_timing](#结构化检查gpu_timingtiming-demos)。

每个目标的 stdout/stderr 保存在 `out/<config>/verify-logs/` 供后续检查（该目录位于构建树内，因此被 Git 忽略）。

## 命令

```powershell
# Full gate: clean build, then run every demo
pwsh scripts/verify.ps1

# Reuse the binaries that are already built (fast, used while iterating)
pwsh scripts/verify.ps1 -SkipBuild

# Fewer frames for a quick smoke test
pwsh scripts/verify.ps1 -SkipBuild -Frames 30

# Assert that a specific demo exists (missing target => FAIL, exit 1)
pwsh scripts/verify.ps1 -SkipBuild -Expect d3d12_texture

# Release configuration
pwsh scripts/verify.ps1 -Config release

# Skip the cross-backend pixel comparison (log checks only, fastest)
pwsh scripts/verify.ps1 -SkipBuild -SkipPixel

# Compare a different animation phase, or tighten/loosen the pixel rule
pwsh scripts/verify.ps1 -SkipBuild -FreezeTime 1.15 -PixelTolerance 4 -PixelMaxDiffPct 0.1

# Demos that are checked functionally instead of pixel by pixel (comma separated)
pwsh scripts/verify.ps1 -SkipBuild -FunctionalDemos resize_swapchain_rebuild -MinResizeEvents 4 -MinResizeStages 4

# Structural check for the timing demo (shape of the [TIMING] records, see below)
pwsh scripts/verify.ps1 -SkipBuild -TimingDemos gpu_timing -MinTimingAvgMs 0.01 -MaxTimingAvgMs 5000

# Isolated build directory (see "Isolated build directories" below)
pwsh scripts/verify.ps1 -BuildTag orion
cmd /c build.bat clean orion

# Compare two captures by hand (same output and exit code as the gate uses)
pwsh scripts/compare-ppm.ps1 -Reference out/debug/verify-pixels/depth_test.d3d12.ppm `
                             -Candidate out/debug/verify-pixels/depth_test.vulkan.ppm
```

前置条件与普通构建一致：带 x64 C++ 工具的 Visual Studio、Ninja（在 `PATH` 中或随 VS 提供）、
Vulkan SDK（设置 `VULKAN_SDK`，其中提供 `dxc`）。Debug 构建启用 D3D12 调试层和 Vulkan 验证层，
白名单针对的正是这些告警；需要这些诊断信息时请用 Debug 跑门禁。

（说明：上面的命令示例注释保留英文原样，以便直接对照脚本帮助和 CLI 输出。）

## 告警白名单

`scripts/known-warnings.txt` 每行保存一个子串；一条 `[WARN]` 记录只有包含其中一个子串才通过。
列表故意保持很短——加入条目即声明“这条警告已被理解，且不是被测代码造成的”。

当前条目：

| 条目 | 允许原因 |
| --- | --- |
| `VUID-VkSwapchainCreateInfoKHR-flags-parameter` | 本机 Vulkan 验证层（AMD Radeon 860M + `VK_LAYER_KHRONOS_validation`）报告 `VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`，尽管 `VkSwapchainCreateInfoKHR` 已零初始化，且 `VkContext::CreateSwapChain()` 从未写入 `flags`。已确认为误报；同一警告也出现在中文基线分支上。记录于 `docs/graphics-pipeline-notes.md`（“已知观察”）。 |

新增条目必须在本文件写明理由。没人解释的新警告必须让门禁失败——这正是白名单的意义。

## master 上的历史基线（648d352）

第一次记录的基线，保留用于对比，因为它是最小的一份：4 个目标，当时还没有像素比较步骤。
**它不是当前期望** —— 现在仓库构建 30 个目标（15 对 demo），门禁还会逐像素比较两个后端；当前数字见下文
[跨后端像素门禁](#跨后端像素门禁)。

记录于 2026-12-28，Debug 构建，`--frames 120`，单次运行 `pwsh scripts/verify.ps1`：

测量取自提交 `648d352` 的干净快照（用 `git archive` 导出），因为当时共享工作树带着另一个任务进行中的重构，
无法编译。测量所用脚本与这里提交的版本完全一致。

| 目标 | 退出码 | `[ERROR]` | 非白名单 `[WARN]` | 结果 |
| --- | --- | --- | --- | --- |
| `d3d12_min_triangle` | 0 | 0 | 0 | PASS |
| `d3d12_resource_binding` | 0 | 0 | 0 | PASS |
| `vulkan_min_triangle` | 0 | 0 | 1（白名单） | PASS |
| `vulkan_resource_binding` | 0 | 0 | 1（白名单） | PASS |

总体：4 个目标，4 PASS，脚本退出码 `0`。干净构建约 11 秒，每个 demo 运行 2–3 秒。

## 负向检查（门禁必须会失败）

两项都在同一构建树上运行，且都退出 `1`：

| 场景 | 命令 | 观察结果 |
| --- | --- | --- |
| 承诺存在的 demo 不存在 | `pwsh scripts/verify.ps1 -SkipBuild -Expect d3d12_texture` | `d3d12_texture` 报告 `FAIL / missing target`，其余 4 个 `PASS`，总体 `VERIFY FAILED` |
| 出现未解释的警告 | 临时清空白名单后运行 `pwsh scripts/verify.ps1 -SkipBuild` | 两个 Vulkan demo 均 `FAIL / non-whitelisted WARN`，总体 `VERIFY FAILED` |
| 构建无法链接 | 占用 `out/debug/bin/d3d12_min_triangle.exe`，触碰一个源文件，运行 `cmd /c build.bat` | 退出 `1`，最后一行 `[build] FAILED (exit=-1) - scroll up to the first "error" / "FAILED:" line.`（T7 之前：退出 `0`，最后一行 `Build OK. Run:`） |
| 二进制未重建 | 构建步骤没有触碰任何可执行文件的门禁运行（用增量 `build.bat` 而非 `build.bat clean` 复现） | 全部 5 个二进制（4 个 demo + 1 个故意保留的旧副本）报告 `FAIL / binary not rebuilt (mtime ... < build start ...)`，总体 `VERIFY FAILED`，退出 `1` |

## 构建脚本契约（T7）

**`build.bat` 绝不会为失败构建报告成功，其退出码就是构建判定。** 需要把这点写下来的原因：

- 链接失败过去会被吞掉。实测案例：用读写且不共享的句柄占用 `d3d12_min_triangle.exe`，触碰
  `source/min_triangle/d3d12/main.cpp`（只改 mtime，内容不变）使 ninja 必须重新链接，然后运行 `cmd /c build.bat`。日志包含
  `FAILED: [code=4294967295] bin/d3d12_min_triangle.exe`、`LINK : fatal error LNK1104` 和
  `ninja: build stopped: subcommand failed.`，脚本却打印 `Build OK. Run:` 并返回退出码 `0`。修复后同一场景打印
  `[build] FAILED (exit=-1)` 并返回 `1`。
- 现在检查两个独立信号，因为只靠退出码被证明不可靠：捕获的 `cmake --build --preset <preset>` 退出码，
  以及扫描捕获的构建日志中的 `ninja: build stopped`、`FAILED:`、`fatal error LNK` 和 `error C`。
  配置步骤有自己的失败路径（`[config] FAILED (exit=N)`）。
- 构建输出被重定向到 `out/<config>/build-log.txt`，之后再回显而不是走管道，这样没有管道能把退出码替换成最后一级管道的退出码。
- 成功构建后打印的 `Run:` 列表从 `out/<config>/bin/*.exe` 读取，而不是手写，所以新 demo 会自动出现在其中（以及门禁中），无需改 `build.bat`。
- `verify.ps1` 补上另一半防线：成功构建后它断言即将测试的每个可执行文件 mtime 晚于构建开始时刻。
  否则门禁会乐于在上一轮的二进制上报告 `4/4 PASS`——这是最有说服力的谎言，因为每个数字都是真实的。
  门禁正是因此使用 `build.bat clean` 构建：干净构建会重新链接每个可执行文件，所以陈旧的 mtime 总意味着出了问题，而不是“没有东西需要重建”。

## 基线 -> 骨架重构对比（T1）

共享 runner（`common/DemoRunner.h`）把窗口/设备/帧循环样板从 demo 中移出。因为这种重构应让可见行为
*完全不变*，门禁在重构后的树上重新运行，并逐行比较每个 demo 的原始 stdout 与重构前的原始 stdout。

被测快照：`4082633` "Add shared DemoRunner skeleton, math/vertex headers, frame capture and migrate existing demos"。

| 目标 | 退出码（前 -> 后） | `[ERROR]` | `[WARN]`（前 -> 后） | 日志行数（前 -> 后） | 日志文本 |
| --- | --- | --- | --- | --- | --- |
| `d3d12_min_triangle` | 0 -> 0 | 0 -> 0 | 0 -> 0 | 9 -> 9 | 帧数行改写，见下 |
| `d3d12_resource_binding` | 0 -> 0 | 0 -> 0 | 0 -> 0 | 10 -> 10 | 帧数行改写，见下 |
| `vulkan_min_triangle` | 0 -> 0 | 0 -> 0 | 1 -> 1（白名单） | 17 -> 17 | 完全相同 |
| `vulkan_resource_binding` | 0 -> 0 | 0 -> 0 | 1 -> 1（白名单） | 18 -> 18 | 完全相同 |

总体：4 个目标，4 PASS，脚本退出码 `0`；干净构建 12.8 秒。

在 `4082633` 上唯一的文本差异是两条 D3D12 demo 的最后一行：
`[INFO] Rendered 120 frames in total` 变成 `[INFO] Rendered 120 frames`，即重构把 D3D12 对齐到 Vulkan demo 已经使用的措辞。
该状态是临时的，**不再是**基线（见下一节）。

### T6 统一后的最终措辞基线

`449cfcd` "Unify shutdown log lines across D3D12 and Vulkan" 从另一侧关闭了措辞差异：两个后端现在打印相同的两行收尾日志，只有拆毁行的后端名不同。

| 收尾行 | D3D12 demo | Vulkan demo |
| --- | --- | --- |
| 帧数 | `[INFO] Rendered 120 frames in total` | `[INFO] Rendered 120 frames in total` |
| 拆毁 | `[INFO] D3D12 resources released` | `[INFO] Vulkan resources released` |

在 `449cfcd` 上重跑门禁：4 个目标，4 PASS，退出码 `0`，干净构建 14.6 秒，每个目标 `[ERROR]` 0，
`[WARN]` 0 / 0 / 1 / 1（唯一的白名单 Vulkan VUID 仍出现在两个 Vulkan demo 中）。从现在起把这两行字符串当作期望值；
不同的帧数行或拆毁行就是回归。

重构新增的能力，在这次对比中实际跑过（尚未纳入门禁）：

- `--self-test`：每个 demo 验证捕获帧不只是清屏色，如果只是清屏色则返回非零退出码。
  `--frames 30 --self-test` -> 4/4 退出 `0`，`[ERROR]` 0。
- `--screenshot <out.ppm>`：四个 demo 都写出 1280x720 的 P6 图像。

后端间像素比较需要静态画面：`--frames 30` 时 `resource_binding` 的常量随墙钟时间动画变化，所以*同一个*后端
跑两次就已经有约 4% 的像素不同。`min_triangle` 是静态的，其 D3D12 与 Vulkan 捕获逐像素一致（921600 像素中 0 个不同）。

## 带 `--freeze-time` 的跨后端像素比较（T10）

`--freeze-time <seconds>` 让每一帧使用相同的 `FrameInfo::time`，因此动画 demo 可以在两个后端以完全相同的相位捕获。
开关位于 `common/AppCommon.h` / `common/DemoRunner.h`，所以每个 demo 无需自身代码就支持它。

在 `37c6844` 上用 `depth_test`（旋转立方体，开启这条规则的 demo）实测：

| 命令（两个后端） | 921600 中不同像素数 |
| --- | --- |
| `--frames 30 --freeze-time 0.35 --screenshot <abs.ppm>` | 0 (0.00%) |
| `--frames 30 --freeze-time 0.723 --screenshot <abs.ppm>` | 0 (0.00%) |
| `--frames 30 --freeze-time 1.15 --screenshot <abs.ppm>` | 0 (0.00%) |

三个独立相位，逐位相同的输出：D3D12 和 Vulkan 的 `depth_test` 路径在几何、绕序、深度测试和颜色上一致，
而不只是“在容差内”。这钉住了契约细节 `frontFace = COUNTER_CLOCKWISE` + `cullMode = BACK`（推理链见
`docs/depth_test.md` 和 `DepthTestDemo.h`）。

同一比较现在也是每次门禁运行的第 6 步（见上）。在 `37c6844` 的干净导出上运行门禁：

| 像素对 | 超出容差像素占比 | 最大通道差 | 结果 |
| --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS |
| `min_triangle` | 0.000% | 0 | PASS |
| `resource_binding` | 0.000% | 0 | PASS |

`resource_binding` 是最有意思的一行：在 `--freeze-time` 之前这对因常量跟随墙钟时间而有约 4–5% 差异，曾被当作
“动画 demo 无法比较”而豁免。冻结之后两个后端逐位一致，这个豁免不再成立，今后这里任何差异都是真实回归。

负向证据，两条路径都跑过：

| 场景 | 观察结果 |
| --- | --- |
| 同一 demo 在不同冻结相位捕获两次（手工运行 `compare-ppm.ps1`） | `20.851% beyond tolerance`、`max delta 255` -> `RESULT: FAIL`，退出 `1` |
| 树上 `vulkan_texture_sampling` 仍链接占位符时运行门禁 | 回归表：`FAIL ... missing "Rendered 120 frames in total"`；像素表：`FAIL ... vulkan no screenshot`；总体退出 `1` |

没有 `--freeze-time` 时同一比较没有意义：`depth_test` 每个后端在 `--frames 30` 下捕获一次得到 **19.9%** 不同像素和
`max channel delta 255`——那是相位差，不是缺陷，绝不能记为回归。

捕获开销（同一提交，`--frames 120 --self-test --screenshot <abs.ppm>`）：D3D12 2.4 秒，Vulkan 2.9 秒。
T10 之前 Vulkan 捕获路径每帧都拷贝后台缓冲，同样的运行要 61.8 秒（约 0.5 秒/帧）；现在只在最后一帧拷贝，截图运行不再需要回避。

## 跨后端像素门禁

门禁的第 6 步回答日志回答不了的问题：*两个后端画的是同一幅画吗？*
错误的绕序、翻转的深度函数或转置的矩阵都会让 stdout 完全干净，所以每对 `d3d12_<name>` / `vulkan_<name>`
都在同一冻结相位捕获（`--frames 30 --freeze-time 0.723`，可用 `-PixelFrames` / `-FreezeTime` 覆盖），
两份 PPM 由 `scripts/compare-ppm.ps1` 比较。

**判定标准是超出容差带的像素数量，而不是相等。**

| 规则 | 值 |
| --- | --- |
| 每通道容差 | `max(|dR|, |dG|, |dB|) <= 8`（8 位通道） |
| 通过条件 | 该带外**零**像素，即 `beyond-tolerance pixels = 0%`（脚本默认允许到 `-PixelMaxDiffPct` 0.5%，而提交运行报告 0.000%） |
| `maxDelta` 列 | 信息性：它可以为 1 LSB 而不失败，只要没有像素超过容差 |
| 不是判据 | 两个文件的 `SHA-256`。同一 HLSL 的 D3D12（DXIL）和 Vulkan（SPIR-V）编译在最后一位舍入不同，所以哈希相等是巧合，不是证明 |

最后一行总要被争论，所以直白说明：**少数像素上 `maxDelta = 1` 合法且该对仍通过；两份逐字节相同的捕获也会通过，
但仅哈希不同本身说明不了问题。** `render_to_texture` 出现 `maxDelta 1`（2 个像素差一）的原因是 `frac()` 亮带：
DXIL 与 SPIR-V 对小数坐标最后一位的舍入不同。用“有多少像素超过容差”判定让这成为非问题，
同时仍能捕捉任何真实差异——真实差异会表现为成千上万个像素，而不是两个。

**为什么这里必须用 `--freeze-time`。** 没有它，每次捕获都在依赖墙钟时间的动画相位，比较没有意义：
第一次尝试让 `depth_test` 每个后端在 `--frames 30` 下捕获一次，得到 **19.9% 不同像素，max delta 255**。
那个数字是相位差，不是缺陷——不要把它记为回归。冻结在任意固定相位时两个后端逐位一致，这正是
`resource_binding`（常量由 `sin(0.9t)` 等驱动）不再豁免比较的原因。

在引入本节提交的干净 `git archive` 导出上实测，然后在批次 3 落地后复测（`pwsh scripts/verify.ps1 -BuildTag orion`，Debug，20 个目标）—— 该批次 3 快照作为历史保留。当前表见下方「当前基线：批次 5」小节。

| 像素对 | 超出容差像素占比 | 最大通道差 | 结果 | 备注 |
| --- | --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS | |
| `min_triangle` | 0.000% | 0 | PASS | 静态 demo |
| `resource_binding` | 0.000% | 0 | PASS | 冻结后逐位一致 |
| `texture_sampling` | 0.000% | 0 | PASS | |
| `instancing` | 0.000% | 0 | PASS | |
| `render_to_texture` | 0.000% | 1 | PASS | 2 个像素差 1 LSB（`frac()` 舍入），仍在容差内 |
| `compute_shader` | 0.000% | 1 | PASS | plasma 的 `frac()` 亮带同样差 1 LSB |
| `blending_msaa` | 0.000% | 0 | PASS | 冻结后逐位一致，包含 4x MSAA resolve |
| `compute_buffer_readback` | 0.000% | 0 | PASS | 双端已实现；冻结帧逐字节一致（Vulkan 侧原占位行已移除） |

**9 对中 9 对以 0.000% 超出容差通过**（该次运行）：每对最多两个像素不同且只差 1 个单位，出现在使用 `frac()` 亮带的两个 demo 上。
`resize_swapchain_rebuild` 按设计不进入像素逻辑（它是功能检查，见下），因为窗口调整过程中的两次捕获不可比较。

### 当前基线：批次 5（`deferred_mrt` + `cubemap_skybox` + `resource_states`）之后 —— 30 targets / 13 pairs / 3 functional checks

在 `master@a1a19e8` 上重新实测（干净构建 + 全量门禁，Debug，`pwsh scripts/verify.ps1 -BuildTag t53`，2026-12-30 实测）：`VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS`。30 个目标 = 15 个 demo × 2 后端；13 个像素对见下表；结构化计时检查不是像素对，读数来自同一次运行：`gpu_timing d3d12` 120 条记录、均值 `0.085 ms` PASS，`gpu_timing vulkan` 120 条记录、均值 `0.080 ms` PASS（后端之间、运行之间平均值不同是预期行为——门禁只检查形态）。功能检查：`resize_swapchain_rebuild` 两个后端 PASS（d3d12 4 stages / 26 resize records，vulkan 4 stages / 25 resize records），`compute_buffer_readback` 负向对照两个后端 PASS（按要求 exit 1）。总体判定：OK，30 targets 30 PASS、13 pairs 13 PASS、3 functional checks 3 PASS（尾行见下文「扩展门禁」；机器可读 `out/t53/debug/verify-summary.json`，计数 targets 30/30、pairs 13/13、checks 3/3）。

| 像素对 | 超出容差像素占比 | 最大通道差 | 结果 | 备注 |
| --- | --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS | |
| `min_triangle` | 0.000% | 0 | PASS | 静态 demo |
| `resource_binding` | 0.000% | 0 | PASS | 冻结后逐位一致 |
| `texture_sampling` | 0.000% | 0 | PASS | |
| `instancing` | 0.000% | 0 | PASS | |
| `render_to_texture` | 0.000%（921,600 像素中 2 个不同） | 1 | PASS | 2 个像素差 1 LSB（`frac()` 舍入），仍在容差内 |
| `compute_shader` | 0.000%（921,600 像素中 1,568 个不同） | 1 | PASS | plasma 的 `frac()` 亮带同样差 1 LSB |
| `blending_msaa` | 0.000% | 0 | PASS | 冻结后逐位一致，包含 4x MSAA resolve |
| `compute_buffer_readback` | 0.000% | 0 | PASS | 逐字节一致的回读，不只是每个后端与 CPU 参考一致 |
| `shadow_map` | 0.001%（921,600 像素中 6 个） | 29 | PASS | 阴影轮廓上 3x3 PCF tap 翻转 1 ULP；已知边界，见下 |
| `deferred_mrt` | 0.000% | 0 | PASS | 冻结 G-buffer/光照截图跨后端逐字节一致（0 个差异像素） |
| `cubemap_skybox` | 0.000%（921,600 像素中 4 个不同） | 1 | PASS | 立方体贴图面采样舍入导致 4 个像素差 1 LSB；已知 LSB 边界，见下 |
| `resource_states` | 0.000% | 0 | PASS | 冻结后逐字节一致（离屏纹理走完五态循环，批次 5） |

**13 对中 13 对通过。** 九对逐字节一致（`maxDelta 0`）；`render_to_texture`（2 px）与 `compute_shader`（1,568 px）因 `frac()` 舍入保持 `maxDelta 1`；批次 5 的三对中 `deferred_mrt` 和 `resource_states` 在冻结相位跨后端逐字节一致，`cubemap_skybox` 有 4 个像素差 1 LSB（见下）。`shadow_map` 是唯一 `maxDelta` 既不是 0 也不是 1 的一对，其边界见下文。

**已知边界：`cubemap_skybox` —— 4 个像素差 1 LSB，`maxDelta 1`。** 在 `--frames 30 --freeze-time 0.723` 下，两张 1280x720 截图的 **921,600 个像素中有 4 个不同**（0.00043%），全部位于 8/255 容差带内，因此该对以超容差 0.000% 通过。两个后端生成相同的程序化 6 面立方体贴图并按相同顺序上传各个面；差异位于天空 / 反射像素上，DXIL 与 SPIR-V 对插值后的立方体面采样相差 1 ULP，与上面 `frac()` 行属于同类舍入。已接受为已知 LSB 边界：不是逐字节一致，但没有任何像素越过容差带，而真正的立方体贴图面顺序或接缝错误会表现为成千上万个像素，而不是 4 个。

已知边界：`cubemap_skybox` 的 4 个像素为 `(430,208)`、`(689,484)`、`(611,532)`、`(571,545)`，每个只在单个通道差 1 LSB；本文件**不**声称 `cubemap_skybox` 逐字节一致，若未来这 4 个像素扩大成片即属回归。

**已知边界：`shadow_map` —— 6 个超容差像素，`maxDelta 29`。** 在 `--frames 30 --freeze-time 0.723` 下，两张 1280x720 截图在 **921,600 个像素中有 6 个不同**（0.00065%，表格因列保留三位小数打印为 `0.001%`；`docs/shadow_map.md` 里的 `0.0007%` 是同样的 6 个像素），6 个全部超出 8/255 容差带，单通道最大差 **29**，差异包围盒 x 485..1013、y 361..467。6 个像素都在阴影轮廓边缘：3x3 PCF 比较采样点在两个 API 中落在阴影贴图 texel 的相反两侧（同一个比较在 DXIL 与 SPIR-V 中舍入差 1 ULP 并翻转一个 tap，因此一个后端在该像素上全亮，另一个显示部分 PCF 环；例如 `(678, 467)` Vulkan `(113,113,119)` vs D3D12 `(85,85,90)`）。

两个对照实验排除了 shader 侧原因，而不只是 bias：把 shader 常量 `kShadowBias` 从 `0.0008` 提高到 `0.0009`（两个后端重新构建）后 6 个像素不变；把 `shaders/shadow_map.hlsl` 中的 `refDepth` 量化到 `1/131072` 网格（再加一个 `1/1024` 粗网格做对照）后同样逐字节产生相同的 6 个像素（两次尝试均已回滚，从未提交）。逐像素差值为 `29/29/14/14/10/10`，位置是 `(678,467) (485,408) (846,439) (794,361) (1013,461) (976,407)`；剩余解释来自光栅器本身 —— D3D12 把顶点位置 snap 到 1/256 子像素网格（定点 16.8），而 Vulkan 以浮点精度光栅化，因此在轮廓处某个像素中心在一个 API 中落到 PCF 核内、另一个 API 中落到核外。已接受为已知边界，而不追求 `maxDelta <= 1`：6 px 是 0.00065%，对抗 `-PixelMaxDiffPct 0.5` 上限有两个数量级余量；真实的一致性 bug 会表现为成千上万个像素（上面的 19.9% 相位错位），而不是 6 个。本文件**不**声称：`shadow_map` 逐字节一致，或其 `maxDelta` 为 1。未来改动若把这 6 个像素扩大成环或带，即属回归，该行会变红。

### 历史快照：批次 4（`shadow_map` + `gpu_timing`）之后 —— 24 targets / 10 pairs / 3 functional checks

> 以下为批次 4 收口时的 **dated 历史快照**（2026-12-29 实测），不代表当前门禁；当前数字见上面的「当前基线：批次 5」。

在 `shadow_map` 与 `gpu_timing` 两个后端都落地后，在 master 上重新实测（`pwsh scripts/verify.ps1 -BuildTag oriong`，Debug，干净构建；master 位于 `f30b4e7` 加本次门禁/脚本更新提交，实测于 2026-12-29）。24 个目标 = 12 个 demo × 2 后端；其中 10 个组成像素对（下表）；结构化计时检查不是像素对，读数来自同一次运行：`gpu_timing d3d12` 120 条记录、均值 `0.099 ms` PASS，`gpu_timing vulkan` 120 条记录、均值 `0.089 ms` PASS（日志：D3D12 上 `frames=120 total_ms=11.8542 avg_ms=0.0988 min_ms=0.0700 max_ms=0.1354`，Vulkan 上 `frames=120 total_ms=10.6557 avg_ms=0.0888 min_ms=0.0696 max_ms=0.1390` —— 两个后端不同是预期结果，也正因如此门禁不比较它们）：

| 像素对 | 超出容差像素占比 | 最大通道差 | 结果 | 备注 |
| --- | --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS | |
| `min_triangle` | 0.000% | 0 | PASS | 静态 demo |
| `resource_binding` | 0.000% | 0 | PASS | 冻结后逐位一致 |
| `texture_sampling` | 0.000% | 0 | PASS | |
| `instancing` | 0.000% | 0 | PASS | |
| `render_to_texture` | 0.000% | 1 | PASS | 2 个像素差 1 LSB（`frac()` 舍入），仍在容差内 |
| `compute_shader` | 0.000% | 1 | PASS | plasma 的 `frac()` 亮带同样差 1 LSB |
| `blending_msaa` | 0.000% | 0 | PASS | 冻结后逐位一致，包含 4x MSAA resolve |
| `compute_buffer_readback` | 0.000% | 0 | PASS | 逐字节一致的回读，不只是每个后端与 CPU 参考一致 |
| `shadow_map` | 0.001%（921,600 像素中 6 个） | 29 | PASS | 阴影轮廓上 3x3 PCF tap 翻转 1 ULP；已知边界，见下 |

**10 对中 10 对通过。** 其中九对与批次 3 运行相同（八对 `maxDelta 0`，`render_to_texture` 与 `compute_shader` 为 `maxDelta 1`）。`shadow_map` 是唯一非逐字节一致的 pair，也是唯一 `maxDelta` 不是 0 或 1 的 pair；下一段精确说明它是什么、排除了什么。

**已知边界：`shadow_map` —— 6 个超容差像素，`maxDelta 29`。** 在 `--frames 30 --freeze-time 0.723` 下，两张 1280x720 截图在 **921,600 个像素中有 6 个不同**（0.00065%，表格因列保留三位小数打印为 `0.001%`；`docs/shadow_map.md` 里的 `0.0007%` 是同样的 6 个像素），6 个全部超出 8/255 容差带，单通道最大差 **29**，差异包围盒 x 485..1013、y 361..467。6 个像素都在阴影轮廓边缘：3x3 PCF 比较采样点在两个 API 中落在阴影贴图 texel 的相反两侧（同一个比较在 DXIL 与 SPIR-V 中舍入差 1 ULP 并翻转一个 tap，因此一个后端在该像素上全亮，另一个显示部分 PCF 环；例如 `(678, 467)` Vulkan `(113,113,119)` vs D3D12 `(85,85,90)`）。

两个对照实验排除了 shader 侧原因，而不只是 bias：把 shader 常量 `kShadowBias` 从 `0.0008` 提高到 `0.0009`（两个后端重新构建）后 6 个像素不变；把 `shaders/shadow_map.hlsl` 中的 `refDepth` 量化到 `1/131072` 网格（再加一个 `1/1024` 粗网格做对照）后同样逐字节产生相同的 6 个像素（两次尝试均已回滚，从未提交）。逐像素差值为 `29/29/14/14/10/10`，位置是 `(678,467) (485,408) (846,439) (794,361) (1013,461) (976,407)`；剩余解释来自光栅器本身 —— D3D12 把顶点位置 snap 到 1/256 子像素网格（定点 16.8），而 Vulkan 以浮点精度光栅化，因此在轮廓处某个像素中心在一个 API 中落到 PCF 核内、另一个 API 中落到核外。已接受为已知边界，而不追求 `maxDelta <= 1`：6 px 是 0.00065%，对抗 `-PixelMaxDiffPct 0.5` 上限有两个数量级余量；真实的一致性 bug 会表现为成千上万个像素（上面的 19.9% 相位错位），而不是 6 个。本文件**不**声称：`shadow_map` 逐字节一致，或其 `maxDelta` 为 1。未来改动若把这 6 个像素扩大成环或带，即属回归，该行会变红。

## 功能检查：resize_swapchain_rebuild

这个 demo 两个后端都有，但**故意**不进入像素表。它讲的是“尺寸变化后重建所有尺寸相关资源”，两个 API 的路径和顺序不同：

- D3D12：`ResizeBuffers`（先释放所有后台缓冲引用），重建 RTV 堆与视图，重建深度资源 + DSV，然后新的 viewport/scissor。
- Vulkan：`vkDeviceWaitIdle`，以 `oldSwapchain` 交接调用 `vkCreateSwapchainKHR` 创建新链，再销毁旧 `VkSwapchainKHR`，重建图像视图、framebuffer 和每图像信号量，并处理 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`。
  `VkRenderPass`、`VkPipeline`、管线布局和顶点/索引缓冲与尺寸无关，跨重建保留（已实测）。

因此 resize 进行中画面允许不同（后台缓冲数量不同、中间尺寸不同、帧时序不同），比较“正在调整大小的窗口”的两次捕获
会产生毫无意义的失败。真正需要证明的是重建*有效*：窗口最终按新尺寸绘制，自检仍能看到真实几何，且没有任何错误。

因此 demo 提供脚本化模式，门禁驱动它：

```powershell
out\orion\debug\bin\d3d12_resize_swapchain_rebuild.exe --resize-test
out\orion\debug\bin\vulkan_resize_swapchain_rebuild.exe --resize-test
```

`--resize-test` 契约（同类新 demo 需要实现的内容）：

| 要求 | 原因 |
| --- | --- |
| 无人值守运行至少三次尺寸变化的固定脚本（当前：1280x720 -> 960x540 -> 1600x900 -> 1280x720，每个尺寸 10 帧） | 重建路径才是主题；只 resize 一次只能测最简单的首例 |
| 每个阶段打印一条 `[INFO] [resize-test] stage N/M` 记录，并为重建内容打印 `[INFO] [resize] ...` 行 | 门禁统计 `stage` 记录（`>= -MinResizeStages`，默认 4）**以及**包含 `resize` 的行（`>= -MinResizeEvents`，默认 3），所以静默跳过脚本的 demo 和只打印脚本却什么都没重建的 demo 都不能通过 |
| 退出 `0`，并在 `--frames` 下保持正常的 `[INFO] Rendered <N> frames in total` 行为 | 与其他目标相同的“二进制确实运行了”保护 |
| 不打印 `[ERROR]` | resize 路径正是陈旧资源引用暴露的地方（`ResizeBuffers` 时 RTV 仍存活、交换链重建时图像视图仍绑定） |
| Vulkan 侧真正改变窗口尺寸，而不只是请求 extent | `vkCreateSwapchainKHR` 不能超过表面的 `currentExtent`：GLFW 窗口留在 1280x720 时，请求 960x540 会拿回 1280x720 交换链并返回 `VK_SUBOPTIMAL_KHR`——不报错、静默夹取，只有 demo 自己的 `requested vs actual` 比较会抓到（`[ERROR] [resize] size mismatch after rebuild`）。D3D12 的 `ResizeBuffers(960,540)` 与 HWND 没有这种耦合 |

功能检查 `FAIL` 时会带一条注明原因的信息（`only N stage record(s), need >= 4 (does the demo support --resize-test?)`、
`only N resize record(s), need >= 3 (nothing was rebuilt?)`、`exit N`、`[ERROR] present`、`killed after N s`），
所以占位目标会被报告为“demo 没有实现 `--resize-test`”，而不是神秘的像素失败。当前状态（`30` 个目标，批次 5 完成，`-BuildTag t53`，master@a1a19e8，2026-12-30 实测）：两个后端都 `PASS` —— `d3d12` 4 stages / 26 resize records，`vulkan` 4 stages / 25 resize records（三条
`[resize] swap chain rebuilt` 行，960x540、1600x900、1280x720，每次通过 `oldSwapchain` 交接旧交换链）。

## Negative control gate（负向对照门禁）

`compute_buffer_readback` 把计算着色器的输出缓冲拷回 CPU，并逐元素与 `common::ComputeReadbackExpected()` 比较。
这种检查有一个显而易见的失效模式：它可能被写成永远通过（比较错误缓冲、提前返回、容差宽到什么都匹配）。
门禁就会这样悄悄腐化成装饰——打印 `PASS`，大家点头，实际什么都没验证。所以门禁不信任自己的自检：
每次运行还会在两个后端驱动故意故障模式。

```powershell
out\orion\debug\bin\d3d12_compute_buffer_readback.exe --expect-failure
```

demo 于是让着色器去掉最后一个元素 `X` 通道上的 `+1`，进程必须以如下结果结束：

| 信号 | 期望 |
| --- | --- |
| 退出码 | **非零**（退出 `0` 时门禁判 `FAIL`："the self check cannot fail"） |
| 日志 | `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000` |
| 日志 | `[INFO] [verify] --expect-failure negative control OK: caught the deliberate last-element fault` |

正常运行也有自己的保护：目标必须打印 `[INFO] [verify] PASS: 1024/1024 elements
(4096/4096 channels) match the CPU reference exactly`，否则以 `missing "[verify] PASS:"` 判 `FAIL`。
两次运行合起来意味着“数字被比较了”和“错误数字会被发现”，这正是画面无法证明的。

为什么 `--expect-failure` 算门禁的一项功能而不是单独的 demo 测试：它测的不是 demo 的特性，而是 demo 的*测试*。
只能通过的自检信息量为零，所以门禁把“负向对照抓到了故障”当作相信 `PASS:` 行的前提。
`-NegativeControlDemos`（默认 `compute_buffer_readback`）驱动它；这些行落在与 resize 检查相同的功能表里，
每个后端一行，该 demo 按一个功能检查计数。

失败信息：`the negative control exited 0 - the self check cannot fail`（危险情况：退出码是 `0`，demo 根本没注意到注入的故障）、
`missing MISMATCH ...`、`missing "negative control OK"`、`exit N` 和 `killed after N s`。
只返回 `0` 的占位目标因此会显示为红色负向对照行，而不是绿色行。

## 结构化检查：gpu_timing（timing demos）

`gpu_timing` 是第一个主题为**无法比较**的数字的 demo：它读取 GPU 时间戳（D3D12 查询堆 + resolve，Vulkan `VkQueryPool` 乘 `timestampPeriod`）并打印每渲染帧的毫秒数。这些毫秒数取决于 GPU、驱动和机器负载，所以像素比较或跨后端相等检查都不能说明正确性。由此产生两条门禁规则：

- **不是像素对。** 该 demo 列在 `-TimingDemos`（默认 `gpu_timing`）中，像素循环会跳过它。不跳过的话，门禁会去比较两帧调试画面；在只有 D3D12 后端存在时还会因 `only d3d12 built; vulkan_gpu_timing is missing` 失败 —— 这是第 6 步的半落地 pair 规则，针对的是*必须*一致的 demo。本检查落地之前，通用 pair 循环确实把 `gpu_timing` 当成第 11 个像素对（T43 之前的运行读数为 24 targets / 11 pairs / 2 functional；它的冻结截图碰巧一致）；移到这里后末尾读数为 24 targets / 10 pairs / 3 functional checks。
- **检查形状而非相等。** 门禁在正常 `--frames 120` 运行中（每个目标都经过第 3 步）检查坏掉的计时 demo 无法伪造的内容：

| 规则 | 值 | 捕获的问题 |
| --- | --- | --- |
| 记录格式 | 匹配 `[TIMING] frame=<N> ms=<v>` 的行 | demo 测了别的东西或什么都没打印 |
| 记录条数 | 恰好 `-Frames`（120） | 只测了第一帧，或循环提前截断 |
| 帧号 | 唯一 | 同一帧被打印 120 次 |
| 单条记录值 | 有限 double，`0 < ms <= 60000` | 查询未解析（全零）、NaN/负数、单位爆炸 |
| 均值 | 位于 `[MinTimingAvgMs 0.01, MaxTimingAvgMs 5000]`（ms）内 | 计时器全零，或把纳秒当毫秒报告；故意放宽，快 GPU 与慢 GPU 都不会误报 |
| 第 3 步已检查的一切 | 退出 `0`、无 `[ERROR]`、无非白名单 `[WARN]`、`Rendered N frames in total` | 崩溃或提前退出 |

`-TimingDemos` 中 demo 的契约：

| 要求 | 原因 |
| --- | --- |
| 每个渲染帧打印一次 `[TIMING] frame=<N> ms=<v>`，`N` 唯一，`v` 单位为毫秒 | 门禁精确解析该格式 |
| 测量 GPU 时间（D3D12 查询堆 / Vulkan `VkQueryPool`），而不是在提交外层套 CPU `chrono` | CPU 计时器同样 `> 0`；本 demo 的重点是 GPU 时间戳路径 |
| 两个后端打印相同格式 | 对 `d3d12_gpu_timing` 与 `vulkan_gpu_timing` 运行相同断言 |
| 半落地 demo（只构建了一个后端）判红 | 与像素对规则相同：`only d3d12 built; vulkan_gpu_timing is missing`；缺失的后端在计时表中得到 FAIL 行 |
| 任何后端都尚未构建 | 无行、不计数：在 `gpu_timing` 存在之前门禁保持 `2 functional check(s)` |

计数：timing demo **按 demo 计一次**（每个后端一行表，一次检查），计入判定行相同的 `functional check(s)` 槽位，因此该行对 `scripts/ci-check.ps1`（`docs.gate`）保持规范形状：`gpu_timing` 存在之前为 `2 functional check(s)`（`resize_swapchain_rebuild` + `compute_buffer_readback` 负向对照），现在两个后端都构建了 `gpu_timing` 则为 `3 functional check(s)`（第三项检查即本结构化计时检查）。落地后的 demo 在下面基线中读数为 `gpu_timing d3d12 120 0.099 PASS shape OK` 与 `gpu_timing vulkan 120 0.089 PASS shape OK`。

`FAIL` 会在 `Note` 列打印原因并把目标行也变红，例如 `120 value(s) outside 0 < ms <= 60000; mean 0.000 ms outside [0.01, 5000]`（查询从未解析）或 `saw 0 [TIMING] record(s), expected 120 (one per frame)`（demo 从未打印记录）。T43 的自测证据（在私有构建树里放一个一次性假 `gpu_timing` exe，不提交，在真实 demo 落地前运行）：两个假后端各 120 条有效记录 -> `gpu_timing d3d12 120 0.420 PASS shape OK`，所有 targets / pairs / checks PASS（多出的两个 target 就是假 pair）；全零值 -> `120 value(s) outside 0 < ms <= 60000; mean 0.000 ms outside [0.01, 5000]` -> `VERIFY FAILED: d3d12_gpu_timing | gpu_timing d3d12 (functional)`；只构建一个后端 -> `only d3d12 built; vulkan_gpu_timing is missing` -> `VERIFY FAILED: gpu_timing vulkan (functional)`；删掉假 exe -> 回到当时的 22-target 基线，无计时行也不计计时检查。

## 隔离构建目录（`build.bat <tag>`）

`out/<config>` 是共享树：两个人同时运行 `build.bat clean` 会互相删掉二进制，门禁随后就会报告真实失败与
“binary disappeared”行混杂。两种失败模式都在本仓库观察到过，所以构建脚本接受一个可选 tag：

| 命令 | 输出目录 |
| --- | --- |
| `build.bat`、`build.bat clean` | `out/debug` |
| `build.bat release` | `out/release` |
| `build.bat clean orion` | `out/orion/debug` |
| `build.bat release orion` | `out/orion/release` |

`pwsh scripts/verify.ps1 -BuildTag orion` 把 tag 传下去并在 `out/orion/debug/bin` 查找 demo，所以一个人可以保留私有构建树并运行门禁，
其他人同时重建默认树。两条相关规则保证安全：

- `clean` 只删除**正在构建的配置**（`out/debug` 或 `out/<tag>/<config>`），绝不删除整个 `out/`；全删还会清掉每个带 tag 的树，
  这正是私有构建目录过去运行中途消失的原因。
- 成功构建必须至少产出一个可执行文件。空的 `out/<config>/bin` 会让 `build.bat` 打印 `[build] FAILED (no executable produced)` 并返回非零，而不是 `Build OK`。

已知限制：每个配置仍会把 `compile_commands.json` 拷到仓库根目录（该拷贝是 CMake 目标，不属于 `build.bat`），
所以并行配置会互相覆盖这份副本。它只影响 `clice`/`clangd`，不影响构建或门禁。

## 扩展门禁

- 新 demo：把目标加入 `CMakeLists.txt` 并让它接受 `--frames <N>`（共享 runner 已为你完成）。下一次运行 `verify.ps1` 自动包含它：
  发现、逐目标运行和像素对全部由名字驱动（`d3d12_<name>` / `vulkan_<name>`）。
- 两个后端不预期产生相同像素的新 demo（resize demo）：把名字传给 `-FunctionalDemos`，并给它 `--resize-test` 风格的脚本化模式，
  至少打印 `-MinResizeStages` 条 stage 记录和 `-MinResizeEvents` 条重建记录。不要把它加入像素表，也不要用高 `-PixelMaxDiffPct` 掩盖它。
- 数值本身就会随 GPU 与驱动变化的新 demo（timing demo）：把名字传给 `-TimingDemos`；它随后每帧打印一次 `[TIMING] frame=<N> ms=<v>`，
  门禁检查该报告的形态，而不是像素或相等（见 [结构化检查：gpu_timing](#结构化检查gpu_timingtiming-demos)）。
- demo 内新增自检（任何 CPU-vs-GPU 比较）：同时给它 `--expect-failure` 模式并加入 `-NegativeControlDemos`，否则永远无法证明该检查会失败。
- 最后一行是机器可读判定，因此日志无需解析表格即可抓取。计数口径：`target(s)` = 门禁运行的每个可执行文件（15 个 demo x 2 后端 = 30），
  `pair(s)` = 跨后端像素比较的 demo 数（13，即除功能检查与计时检查外的所有 demo），`functional check(s)` = 功能 demo 加计时（结构化）demo 数，按 demo 而非按后端行计
  （今天为 3：`resize_swapchain_rebuild` + `compute_buffer_readback` 负向对照 + `gpu_timing`）：

  ```
  VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS
  VERIFY FAILED: vulkan_compute_buffer_readback | compute_buffer_readback (pixels) | compute_buffer_readback vulkan (functional)
  ```
- 新的有意警告：把子串追加到 `scripts/known-warnings.txt`，**并且**在此文件和该文件中记录原因。
- 如果某个 demo 需要超过默认时间预算，调高 `-TimeoutSec`，而不是移除超时。