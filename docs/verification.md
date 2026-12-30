# Regression verification

One command answers "is this repository still healthy?":

```powershell
pwsh scripts/verify.ps1
```

Everything below is derived from that entry point. Paths are relative to the repository
root, no path is hard coded in the script, and the exit code carries the verdict so the
gate can run unattended (CI style, no prompts, no UI interaction).

## What the gate does

1. **Build** - runs `build.bat clean` (`debug` by default, `release` with `-Config release`),
   so the binaries under test come from the current sources and not from a stale build
   tree. A failing build stops the gate with a non-zero exit code (see
   [Build script contract](#build-script-contract-t7)); after a successful build the gate
   also checks that every executable is newer than the moment the build started, so
   "4/4 PASS on yesterday's binaries" cannot happen. The build is skipped with
   `-SkipBuild` when you only want to re-run the checks.
2. **Discover targets** - enumerates every `*.exe` in `out/<config>/bin`. Nothing is
   hard coded: a demo that gets added to `CMakeLists.txt` is picked up by the next run
   with no edit here.
3. **Run headless** - each executable runs with `--frames 120`, so the demos exit by
   themselves after a fixed number of frames; no human has to close a window. A demo
   that hangs is killed after `-TimeoutSec` (default 120 s) and reported as `FAIL`.
4. **Collect evidence** - per target it records the exit code and parses stdout into
   `[INFO]` / `[WARN]` / `[ERROR]` records. Untagged lines (the indented continuation
   that the Vulkan validation layer prints under its warning) belong to the record
   above them, so a whitelist entry can match anywhere in the whole message.
5. **Decide** - a target is `PASS` only when the exit code is `0`, there is no
   `[ERROR]` record, every `[WARN]` record matches `scripts/known-warnings.txt`, **and**
   the log contains the closing `[INFO] Rendered <N> frames in total` line for the
   requested frame count. The last condition exists because an empty or half-wired binary
   (a target still linked against a placeholder, or a demo that bails out on an unknown
   argument) exits `0` while printing nothing, which would otherwise be a `PASS`.
   The script exits `0` only when all targets pass; otherwise it exits `1` and lists
   the failing targets.
6. **Compare the backends** - every name that exists as both `d3d12_<name>` and
   `vulkan_<name>` is captured with `--frames <PixelFrames> --freeze-time <FreezeTime>`
   and the two PPM files are compared pixel by pixel by `scripts/compare-ppm.ps1`.
   A pair `PASS`es when at least `100 - PixelMaxDiffPct` percent of its pixels are within
   `PixelTolerance` (default: 99.5% of the pixels within 8 per channel). This is the only
   check that can see a wrong winding order, depth function or matrix convention, because
   those mistakes keep the log perfectly clean. Skipped with `-SkipPixel`. Demos named in
   `-FunctionalDemos` are deliberately left out of this step (see
   [Functional check: resize_swapchain_rebuild](#functional-check-resize_swapchain_rebuild)).
7. **Functional checks** - a demo that cannot be compared pixel by pixel (today:
   `resize_swapchain_rebuild`, `compute_buffer_readback`) or that needs a deliberate-fault
   run is driven through its scripted mode instead. `resize_swapchain_rebuild` runs
   `--resize-test`: each backend must exit `0`, print no `[ERROR]` record, print
   `-MinResizeStages` (default 4) `[resize-test] stage N/M` records and at least
   `-MinResizeEvents` (default 3) lines mentioning `resize`, i.e. evidence that something
   was actually rebuilt. `compute_buffer_readback` runs `--expect-failure`: it must exit
   **non-zero** and print a `MISMATCH` record plus `negative control OK`, which is what
   proves the readback self check can fail at all.

   Counting is **per demo, not per row**: the table prints one row per backend (for
   diagnosis), but `resize_swapchain_rebuild` counts as one functional check and
   `compute_buffer_readback` counts as one. A demo counts as PASS only when every one of
   its rows passes; one red row fails the demo, and one failed demo fails the gate. Step 9
   adds a third check (`gpu_timing`), so the tail reads `3 functional check(s)` today.
8. **Numerical verdicts** - a target whose name is listed in `-NumericDemos` (today
   `compute_buffer_readback`) must also print `[INFO] [verify] PASS:` in the normal
   `--frames 120` run. Frame counts and a clean log prove a picture was drawn; they do not
   prove the GPU-to-CPU comparison still ran.
9. **Structural check for timing demos** - a demo listed in `-TimingDemos` (today
   `gpu_timing`, built on both backends since master@f30b4e7) measures GPU time and prints
   one `[TIMING] frame=<N> ms=<v>` record per rendered frame. Milliseconds differ by GPU
   and driver, so this demo is never compared across backends and never enters the pixel
   table; the gate checks the *shape* of the report on the normal `--frames 120` run
   instead: exactly `-Frames` records, unique frame numbers, every value finite and inside
   `(0, 60000]` ms, and the mean inside `[MinTimingAvgMs 0.01, MaxTimingAvgMs 5000]`. A
   demo listed there that is not built on any backend contributes no rows and no count, so
   the slot only grows when the demo exists; with `gpu_timing` built the tail reads
   `3 functional check(s)`. See
   [Structural check: gpu_timing](#structural-check-gpu_timing-timing-demos).

Per-target stdout/stderr is kept in `out/<config>/verify-logs/` for later inspection
(the folder is inside the build tree, therefore ignored by Git).

## Commands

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

Prerequisites match the normal build: Visual Studio with the x64 C++ tools, Ninja
(found on `PATH` or shipped with VS), and the Vulkan SDK (`VULKAN_SDK` set, it provides
`dxc`). The Debug build enables the D3D12 debug layer and the Vulkan validation layer,
which is what the warning whitelist is about - run the gate in Debug when you want
those diagnostics.

## Warning whitelist

`scripts/known-warnings.txt` holds one substring per line; a `[WARN]` record passes only
when it contains one of them. The list is deliberately short - an entry is a claim that
"this warning is understood and not caused by the code under test".

Current entry:

| Entry | Why it is allowed |
| --- | --- |
| `VUID-VkSwapchainCreateInfoKHR-flags-parameter` | The Vulkan validation layer on this machine (AMD Radeon 860M + `VK_LAYER_KHRONOS_validation`) reports `VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR`, although `VkSwapchainCreateInfoKHR` is zero-initialised and `flags` is never written in `VkContext::CreateSwapChain()`. Confirmed false positive; the same warning appears on the Chinese baseline branch. Documented in `docs/graphics-pipeline-notes.md` ("Known observations"). |

Adding an entry requires a written reason in this file. A new warning that nobody
explains must fail the gate - that is the point of the whitelist.

## Baseline on master (648d352, historical)

The first recorded baseline, kept for comparison because it is the smallest one: four targets, no
pixel step yet. **It is not the current expectation** - the repository now builds 30 targets
(15 demo pairs) and the gate also compares the two backends pixel by pixel; the live numbers are in
[Cross-backend pixel gate](#cross-backend-pixel-gate) below.

Recorded 2026-12-28, Debug build, `--frames 120`, single run of
`pwsh scripts/verify.ps1`:

The measurement was taken on a pristine snapshot of commit `648d352` (exported with
`git archive`), because the shared working tree was carrying in-progress refactoring
from another task at that moment and therefore did not compile. The script used for the
measurement is exactly the version committed here.

| Target | Exit code | `[ERROR]` | Non-whitelisted `[WARN]` | Result |
| --- | --- | --- | --- | --- |
| `d3d12_min_triangle` | 0 | 0 | 0 | PASS |
| `d3d12_resource_binding` | 0 | 0 | 0 | PASS |
| `vulkan_min_triangle` | 0 | 0 | 1 (whitelisted) | PASS |
| `vulkan_resource_binding` | 0 | 0 | 1 (whitelisted) | PASS |

Overall: 4 targets, 4 PASS, script exit code `0`. The clean build took about 11 s and each
demo ran for 2-3 s.

## Negative checks (the gate must be able to fail)

Both were run against the same build tree, and both exited `1`:

| Scenario | Command | Observed |
| --- | --- | --- |
| A promised demo does not exist | `pwsh scripts/verify.ps1 -SkipBuild -Expect d3d12_texture` | `d3d12_texture` reported `FAIL / missing target`, other four `PASS`, overall `VERIFY FAILED` |
| Unexplained warning appears | whitelist temporarily emptied, `pwsh scripts/verify.ps1 -SkipBuild` | both Vulkan demos `FAIL / non-whitelisted WARN`, overall `VERIFY FAILED` |
| Build cannot link | hold `out/debug/bin/d3d12_min_triangle.exe` open, touch one source file, run `cmd /c build.bat` | exit `1`, last line `[build] FAILED (exit=-1) - scroll up to the first "error" / "FAILED:" line.` (before T7: exit `0`, last line `Build OK. Run:`) |
| Binaries not rebuilt | gate run where the build step touched no executable (observed with an incremental `build.bat` instead of `build.bat clean`) | all five binaries (four demos + one deliberately stale copy) reported `FAIL / binary not rebuilt (mtime ... < build start ...)`, overall `VERIFY FAILED`, exit `1` |

## Build script contract (T7)

**`build.bat` never reports success for a failed build, and its exit code is the build
verdict.** Reasons this needs to be written down:

- A failed link used to be swallowed. Measured case: keep `d3d12_min_triangle.exe` open
  with a read/write/no-share handle, touch `source/min_triangle/d3d12/main.cpp` (mtime
  only, content unchanged) so ninja has to relink, then run `cmd /c build.bat`. The log
  contained `FAILED: [code=4294967295] bin/d3d12_min_triangle.exe`,
  `LINK : fatal error LNK1104` and `ninja: build stopped: subcommand failed.`, yet the
  script printed `Build OK. Run:` and returned exit code `0`. On the same scenario after
  the fix it prints `[build] FAILED (exit=-1)` and returns `1`.
- Two independent signals are checked now, because the exit code alone proved unreliable:
  the captured exit code of `cmake --build --preset <preset>`, and a scan of the captured
  build log for `ninja: build stopped`, `FAILED:`, `fatal error LNK` and `error C`. The
  configure step has its own failure path (`[config] FAILED (exit=N)`).
- The build output is redirected to `out/<config>/build-log.txt` and echoed afterwards
  instead of being piped, so no pipeline can replace the exit code with the exit code of
  the last pipe element.
- The `Run:` list printed after a successful build is read from `out/<config>/bin/*.exe`
  instead of being typed out by hand, so a new demo shows up in it (and in the gate) with
  no edit to `build.bat`.
- `verify.ps1` adds the second half of the guard: after a successful build it asserts that
  every executable it is about to test has an mtime later than the build start. Otherwise
  the gate would happily report `4/4 PASS` on binaries from a previous run - the most
  convincing possible lie, because every number would be real. The gate builds with
  `build.bat clean` for exactly this reason: a clean build relinks every executable, so a
  stale mtime always means something went wrong rather than "nothing needed rebuilding".

## Baseline -> skeleton refactor comparison (T1)

The shared runner (`common/DemoRunner.h`) moved the window/device/frame-loop boilerplate
out of the demos. Because that kind of refactor is supposed to change *nothing* visible,
the gate was run again on the refactored tree and the raw stdout of every demo was
compared line by line against the raw stdout captured before the refactor.

Snapshot under test: `4082633` "Add shared DemoRunner skeleton, math/vertex headers,
frame capture and migrate existing demos".

| Target | Exit code (before -> after) | `[ERROR]` | `[WARN]` (before -> after) | Log lines (before -> after) | Log text |
| --- | --- | --- | --- | --- | --- |
| `d3d12_min_triangle` | 0 -> 0 | 0 -> 0 | 0 -> 0 | 9 -> 9 | frame-count line reworded, see below |
| `d3d12_resource_binding` | 0 -> 0 | 0 -> 0 | 0 -> 0 | 10 -> 10 | frame-count line reworded, see below |
| `vulkan_min_triangle` | 0 -> 0 | 0 -> 0 | 1 -> 1 (whitelisted) | 17 -> 17 | identical |
| `vulkan_resource_binding` | 0 -> 0 | 0 -> 0 | 1 -> 1 (whitelisted) | 18 -> 18 | identical |

Overall: 4 targets, 4 PASS, script exit code `0`; clean build 12.8 s.

At `4082633` the only text difference was the last line of the two D3D12 demos:
`[INFO] Rendered 120 frames in total` became `[INFO] Rendered 120 frames`, i.e. the
refactor moved D3D12 onto the wording the Vulkan demos already used. That state was
transient and is **not** the baseline any more (see the next section).

### Final wording baseline after the T6 unification

`449cfcd` "Unify shutdown log lines across D3D12 and Vulkan" closed the wording gap from
the other side: both backends now print the same two closing lines, and only the backend
name in the teardown line differs.

| Closing line | D3D12 demos | Vulkan demos |
| --- | --- | --- |
| frame count | `[INFO] Rendered 120 frames in total` | `[INFO] Rendered 120 frames in total` |
| teardown | `[INFO] D3D12 resources released` | `[INFO] Vulkan resources released` |

Gate re-run on `449cfcd`: 4 targets, 4 PASS, exit code `0`, clean build 14.6 s, `[ERROR]`
0 per target, `[WARN]` 0 / 0 / 1 / 1 (the single whitelisted Vulkan VUID still appears in
both Vulkan demos). Treat exactly these strings as expected from now on; a different
frame-count or teardown line is a regression.

Capabilities added by the refactor, exercised during this comparison (not part of the
gate yet):

- `--self-test`: every demo verifies that the captured frame is not just the clear colour
  and returns a non-zero exit code when it is. `--frames 30 --self-test` -> 4/4 exit `0`,
  `[ERROR]` 0.
- `--screenshot <out.ppm>`: all four demos write a 1280x720 P6 image.

Pixel comparison between backends needs a static picture: with `--frames 30` the
`resource_binding` demos animate their constants from wall-clock time, so two runs of the
*same* backend already differ by ~4% of the pixels. `min_triangle` is static and its
D3D12 and Vulkan captures were pixel-identical (0 differing pixels out of 921600).

## Cross-backend pixel comparison with `--freeze-time` (T10)

`--freeze-time <seconds>` gives every frame the same `FrameInfo::time`, so an animated demo
can be captured at an identical phase on both backends. The switch lives in
`common/AppCommon.h` / `common/DemoRunner.h`, therefore every demo supports it without
demo-side code.

Measured on `37c6844` with `depth_test` (rotating cube, the demo that started this rule):

| Command (both backends) | Differing pixels of 921600 |
| --- | --- |
| `--frames 30 --freeze-time 0.35 --screenshot <abs.ppm>` | 0 (0.00%) |
| `--frames 30 --freeze-time 0.723 --screenshot <abs.ppm>` | 0 (0.00%) |
| `--frames 30 --freeze-time 1.15 --screenshot <abs.ppm>` | 0 (0.00%) |

Three independent phases, bit-identical output: the D3D12 and Vulkan `depth_test` paths
agree on geometry, winding, depth test and colour, not just "within tolerance". This is
what pins down the contract detail `frontFace = COUNTER_CLOCKWISE` + `cullMode = BACK` (the
reasoning chain is in `docs/depth_test.md` and in `DepthTestDemo.h`).

The same comparison is now step 6 of every gate run (see above). On `37c6844`, gate run on
a clean export of the commit:

| Pair | Pixels beyond tolerance | Max channel delta | Result |
| --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS |
| `min_triangle` | 0.000% | 0 | PASS |
| `resource_binding` | 0.000% | 0 | PASS |

`resource_binding` is the interesting row: before `--freeze-time` this pair differed by
~4-5% because its constants follow wall-clock time, and it was written off as "an animated
demo cannot be compared". Frozen, the two backends are bit-identical, so the write-off is
gone and any future difference there is a real regression.

Negative evidence, both paths exercised:

| Scenario | Observed |
| --- | --- |
| Two captures of the same demo at different frozen phases (`compare-ppm.ps1` by hand) | `20.851% beyond tolerance`, `max delta 255` -> `RESULT: FAIL`, exit `1` |
| Gate run on a tree whose `vulkan_texture_sampling` was still linked against a placeholder | regression table: `FAIL ... missing "Rendered 120 frames in total"`; pixel table: `FAIL ... vulkan no screenshot`; overall exit `1` |

Without `--freeze-time` the same comparison is meaningless: capturing `depth_test` once per
backend at `--frames 30` gave **19.9%** differing pixels, and `max channel delta 255` -
that number is a phase difference, not a defect, and it must never be written down as a
regression.

Capture cost, same commit (`--frames 120 --self-test --screenshot <abs.ppm>`): D3D12 2.4 s,
Vulkan 2.9 s. Before T10 the Vulkan capture path copied the back buffer every frame and the
same run took 61.8 s (~0.5 s/frame); the copy now happens only on the final frame, so
screenshot runs are no longer something to avoid.

## Cross-backend pixel gate

Step 6 of the gate answers the question the log cannot: *do the two backends draw the same picture?*
A wrong winding order, a flipped depth function or a transposed matrix all keep stdout perfectly
clean, so every pair `d3d12_<name>` / `vulkan_<name>` is captured at the same frozen phase
(`--frames 30 --freeze-time 0.723`, overridable via `-PixelFrames` / `-FreezeTime`) and the two PPM
files are compared by `scripts/compare-ppm.ps1`.

**The verdict is the number of pixels outside the tolerance band, not equality.**

| Rule | Value |
| --- | --- |
| Per-channel tolerance | `max(|dR|, |dG|, |dB|) <= 8` (8-bit channels) |
| Pass condition | **zero** pixels outside that band, i.e. `beyond-tolerance pixels = 0%` (the script allows up to `-PixelMaxDiffPct` 0.5% by default and the committed runs report 0.000%) |
| `maxDelta` column | informational: it may be 1 LSB without failing, as long as no pixel exceeds the tolerance |
| Not a criterion | `SHA-256` of the two files. The D3D12 (DXIL) and Vulkan (SPIR-V) compile of the same HLSL round differently in the last bit, so equal hashes are coincidence, not proof |

That last row is the one that keeps getting argued about, so state it plainly: **`maxDelta = 1` on a
handful of pixels is legal and the pair still passes; two byte-identical captures would also pass,
but a differing hash alone says nothing.** The reason `render_to_texture` shows `maxDelta 1` (2 pixels
off by one) is the `frac()` bright band: DXIL and SPIR-V round the fractional coordinate differently
in the last bit. Judging by "how many pixels exceed the tolerance" makes that a non-issue while still
catching any real difference, which shows up as thousands of pixels, not two.

**Why `--freeze-time` is mandatory here.** Without it every capture happens at a wall-clock-dependent
animation phase and the comparison is meaningless: the very first attempt compared `depth_test` once
per backend at `--frames 30` and got **19.9% differing pixels, max delta 255**. That number was a
phase difference, not a defect - do not record it as a regression. Frozen at any fixed phase the two
backends are bit-identical, which is why `resource_binding` (constants driven by `sin(0.9t)` etc.) is
no longer exempt from the comparison.

Measured on a clean `git archive` export of the commit that introduced this section, then re-measured
after batch 3 landed (`pwsh scripts/verify.ps1 -BuildTag orion`, Debug, 20 targets) - the batch-3
snapshot, kept as history. The current table is one subsection below.

| Pair | Pixels beyond tolerance | Max channel delta | Result | Note |
| --- | --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS | |
| `min_triangle` | 0.000% | 0 | PASS | static demo |
| `resource_binding` | 0.000% | 0 | PASS | bit-identical once frozen |
| `texture_sampling` | 0.000% | 0 | PASS | |
| `instancing` | 0.000% | 0 | PASS | |
| `render_to_texture` | 0.000% | 1 | PASS | 2 pixels 1 LSB apart (`frac()` rounding), still inside the tolerance |
| `compute_shader` | 0.000% | 1 | PASS | same 1-LSB story on the plasma `frac()` band |
| `blending_msaa` | 0.000% | 0 | PASS | bit-identical once frozen, including the 4x MSAA resolve |
| `compute_buffer_readback` | 0.000% | 0 | PASS | bit-identical, so the readback itself agrees across backends, not just each backend with its CPU reference |

**9 of 9 pairs passed with 0.000% beyond tolerance** in that run: at most two pixels per pair
differed and they differed by one unit, on the two demos that use `frac()` in a bright band. Only
`resize_swapchain_rebuild` is absent from the pixel table, by design: it is a functional check
(see below) because two captures taken while a window is being resized are not comparable.

### Current baseline: after batch 5 (`deferred_mrt` + `cubemap_skybox` + `resource_states`) - 30 targets / 13 pairs / 3 functional checks

Re-measured on master at `a1a19e8` (clean build + full gate, Debug, `pwsh scripts/verify.ps1
-BuildTag t53`, measured 2026-12-30). 30 targets = 15 demos x 2 backends; 13 of them form pixel
pairs (table below); the structural timing check is not a pair and reads from the same run:
`gpu_timing d3d12` 120 records, avg `0.085 ms` PASS, `gpu_timing vulkan` 120 records, avg
`0.080 ms` PASS (averages differ between backends and between runs by design - the gate only
checks the shape). Functional checks: `resize_swapchain_rebuild` PASS on both backends (d3d12
4 stages / 26 resize records, vulkan 4 stages / 25 resize records) and the
`compute_buffer_readback` negative control PASS on both backends (exit 1 as required). Overall
verdict: OK, 30 targets 30 PASS, 13 pairs 13 PASS, 3 functional checks 3 PASS (tail line under
"Extending the gate"; machine-readable `out/t53/debug/verify-summary.json`, counts targets
30/30, pairs 13/13, checks 3/3).

| Pair | Pixels beyond tolerance | Max channel delta | Result | Note |
| --- | --- | --- | --- | --- |
| `depth_test` | 0.000% | 0 | PASS | |
| `min_triangle` | 0.000% | 0 | PASS | static demo |
| `resource_binding` | 0.000% | 0 | PASS | bit-identical once frozen |
| `texture_sampling` | 0.000% | 0 | PASS | |
| `instancing` | 0.000% | 0 | PASS | |
| `render_to_texture` | 0.000% (2 of 921,600 px differ) | 1 | PASS | 2 pixels 1 LSB apart (`frac()` rounding), still inside the tolerance |
| `compute_shader` | 0.000% (1,568 of 921,600 px differ) | 1 | PASS | same 1-LSB story on the plasma `frac()` band |
| `blending_msaa` | 0.000% | 0 | PASS | bit-identical once frozen, including the 4x MSAA resolve |
| `compute_buffer_readback` | 0.000% | 0 | PASS | bit-identical readback, not just each backend against its CPU reference |
| `shadow_map` | 0.001% (6 of 921,600 px) | 29 | PASS | 3x3 PCF tap 1-ULP flip on shadow outlines; known boundary, see below |
| `deferred_mrt` | 0.000% | 0 | PASS | bit-identical once frozen (G-buffer + lighting pass, batch 5) |
| `cubemap_skybox` | 0.000% (4 of 921,600 px differ) | 1 | PASS | 4 pixels 1 LSB apart from cube-face sampling rounding; known LSB boundary, see below |
| `resource_states` | 0.000% | 0 | PASS | bit-identical once frozen (offscreen texture through the five-state cycle, batch 5) |

**13 of 13 pairs pass.** Nine pairs are bit-identical (`maxDelta 0`); `render_to_texture` (2 px)
and `compute_shader` (1,568 px) stay at `maxDelta 1` from `frac()` rounding; the three batch-5
pairs behave as follows: `deferred_mrt` and `resource_states` are byte-identical across backends
at the frozen phase, and `cubemap_skybox` differs in 4 pixels by 1 LSB (next paragraph).
`shadow_map` is the one pair whose `maxDelta` is neither 0 nor 1; its boundary is stated below.

**Known boundary: `cubemap_skybox` - 4 pixels 1 LSB apart, `maxDelta 1`.** At
`--frames 30 --freeze-time 0.723` the two 1280x720 captures differ in **4 of 921,600 pixels**
(0.00043%), all four inside the 8/255 tolerance band, so the pair passes with 0.000% beyond
tolerance. Both backends build the same procedural 6-face cube map and upload the faces in the
same order; the difference sits on sky/reflection pixels where DXIL and SPIR-V round the
interpolated cube-face sample one ULP apart, the same class of rounding as the `frac()` rows
above. Accepted as a known LSB boundary: it is not bit-identical, but no pixel crosses the
tolerance band, and a real cube-map face-order or seam mistake shows up as thousands of pixels,
not four.

**Known boundary: `shadow_map` - 6 pixels beyond tolerance, `maxDelta 29`.** At
`--frames 30 --freeze-time 0.723` the two 1280x720 captures differ in **6 of 921,600 pixels**
(0.00065%, printed as `0.001%` by the table because the column rounds to three decimals; the
`0.0007%` in `docs/shadow_map.md` is the same six pixels), all six beyond the 8/255 band, largest
single-channel delta **29**, difference bounding box x 485..1013, y 361..467. All six sit on shadow
silhouette edges: there the 3x3 PCF comparison taps fall on opposite sides of a shadow-map texel in
the two APIs (the same comparison rounds 1 ULP apart in DXIL vs SPIR-V and flips a tap, so one
backend is fully lit on that pixel and the other shows a partial-PCF ring; e.g. `(678, 467)` Vulkan
`(113,113,119)` vs D3D12 `(85,85,90)`).

Two control experiments ruled out a shader-side cause rather than just bias: raising the shader
constant `kShadowBias` from `0.0008` to `0.0009` (both backends rebuilt) leaves the six pixels
unchanged, and quantizing `refDepth` to a `1/131072` grid in `shaders/shadow_map.hlsl` (plus a
coarse `1/1024` grid as a control) again produces the same six pixels byte for byte (both tried
and reverted, never committed). The per-pixel deltas are `29/29/14/14/10/10` at
`(678,467) (485,408) (846,439) (794,361) (1013,461) (976,407)`; the remaining explanation is the
rasterizer itself - D3D12 snaps vertex positions to a 1/256 sub-pixel grid while Vulkan
rasterizes at float precision, so on a silhouette a pixel centre can land just inside or just
outside the PCF kernel in one API and not the other. Accepted as a known boundary rather than
chased to `maxDelta <= 1`: 6 px is 0.00065% against the `-PixelMaxDiffPct 0.5` ceiling - two
orders of magnitude of headroom - and a real parity bug shows up as thousands of pixels (the
19.9% phase mismatch above), not six. What this file does **not** claim: that `shadow_map` is
bit-identical, or that its `maxDelta` is 1. A future change that grows those six pixels into a
ring or a band is a regression and will turn the row red.

## Functional check: resize_swapchain_rebuild

This demo exists on both backends but is **not** part of the pixel table, on purpose. It
teaches "rebuild everything after a size change", and the two APIs get there in different
ways and different orders:

- D3D12: `ResizeBuffers` (after releasing every back-buffer reference), recreate RTV heap and
  views, recreate the depth resource + DSV, then a new viewport/scissor.
- Vulkan: `vkDeviceWaitIdle`, destroy the old `VkSwapchainKHR`, create the new one, recreate
  image views, render pass and framebuffers, and handle `VK_ERROR_OUT_OF_DATE_KHR` /
  `VK_SUBOPTIMAL_KHR`.

So the pictures are allowed to differ while a resize is in flight (different back-buffer
counts, different intermediate sizes, different frame timing), and comparing two captures of
"a window that is being resized" would produce failures that mean nothing. What must be
proved instead is that the rebuild *works*: the window ends up drawing at the new size, the
self test still sees real geometry, and nothing errors out.

The demo therefore has a scripted mode, and the gate drives it:

```powershell
out\orion\debug\bin\d3d12_resize_swapchain_rebuild.exe --resize-test
out\orion\debug\bin\vulkan_resize_swapchain_rebuild.exe --resize-test
```

Contract for `--resize-test` (what a new demo of this kind has to implement):

| Requirement | Why |
| --- | --- |
| Runs a fixed script of at least three size changes without a human (today: 1280x720 -> 960x540 -> 1600x900 -> 1280x720, 10 frames each) | The rebuild path is the subject; one resize would only test the easy first case |
| Prints one `[INFO] [resize-test] stage N/M` record per stage, plus `[INFO] [resize] ...` lines for what was rebuilt | The gate counts `stage` records (`>= -MinResizeStages`, default 4) **and** lines mentioning `resize` (`>= -MinResizeEvents`, default 3), so neither a demo that silently skips the script nor one that prints the script but rebuilds nothing can pass |
| Exits `0` and keeps the normal `[INFO] Rendered <N> frames in total` behaviour for `--frames` | Same "the binary really ran" guard as every other target |
| Prints no `[ERROR]` | The resize path is where stale resource references surface (RTV still alive during `ResizeBuffers`, image views still bound during swap chain recreation) |
| Really changes the window size, not only the requested extent (Vulkan) | `vkCreateSwapchainKHR` cannot exceed the surface's `currentExtent`: with the GLFW window left at 1280x720, a request for 960x540 came back as a 1280x720 swap chain with `VK_SUBOPTIMAL_KHR` - no error, just a silent clamp, and only the demo's own `requested vs actual` comparison caught it (`[ERROR] [resize] size mismatch after rebuild`). D3D12 `ResizeBuffers(960,540)` has no such coupling to the HWND |

A functional check `FAIL`s with a note that names the reason (`only N stage record(s), need
>= 4 (does the demo support --resize-test?)`, `only N resize record(s), need >= 3 (nothing
was rebuilt?)`, `exit N`, `[ERROR] present`, `killed after N s`), so a placeholder target is
reported as "the demo does not implement `--resize-test`" rather than as a mysterious pixel
failure. Current state (30 targets, batch 5 complete, `-BuildTag t53` on master at `a1a19e8`,
measured 2026-12-30): both
backends `PASS` -
`d3d12` 4 stages / 26 resize records, `vulkan` 4 stages / 25 resize records (three
`[resize] swap chain rebuilt` lines, 960x540, 1600x900 and 1280x720, each handing the old
swap chain over through `oldSwapchain`).

## Negative control gate

`compute_buffer_readback` copies a compute shader's output buffer back to the CPU and compares it
element by element against `common::ComputeReadbackExpected()`. A check like that has one obvious
failure mode: it can be written so that it always passes (wrong buffer compared, early return,
tolerance so wide that anything matches). This is how a gate quietly rots into decoration - it
prints `PASS`, everybody nods, and nothing is actually verified. So the gate does not trust its own
self checks: every run also drives the deliberate-fault mode, on both backends.

```powershell
out\orion\debug\bin\d3d12_compute_buffer_readback.exe --expect-failure
```

The demo then tells the shader to drop the `+1` on the last element's `X` channel, and the process
must end with:

| Signal | Expected |
| --- | --- |
| Exit code | **non-zero** (the gate FAILs an exit of `0`: "the self check cannot fail") |
| Log | `[ERROR] [verify] MISMATCH element 1023 channel 0: expected -1.500000, got -2.500000` |
| Log | `[INFO] [verify] --expect-failure negative control OK: caught the deliberate last-element fault` |

The normal run has its own guard: the target must print `[INFO] [verify] PASS: 1024/1024 elements
(4096/4096 channels) match the CPU reference exactly`, otherwise it FAILs with
`missing "[verify] PASS:"`. Together the two runs mean "the numbers were compared" and "a wrong
number is noticed", which is exactly what a picture cannot prove.

Why `--expect-failure` counts as a function of the gate and not as a separate demo test: it is not
testing the demo's feature, it is testing the demo's *test*. A self check that can only ever pass
has zero information content, so the gate treats "the negative control caught the fault" as a
precondition for believing the `PASS:` line at all. `-NegativeControlDemos` (default
`compute_buffer_readback`) drives it; the rows land in the same functional table as the resize
check, one row per backend, and the demo counts as one functional check.

Failure notes: `the negative control exited 0 - the self check cannot fail` (the dangerous case:
exit code was `0`, so the demo never noticed the injected fault), `missing MISMATCH ...`,
`missing "negative control OK"`, `exit N` and `killed after N s`. A placeholder target that just
returns `0` therefore shows up as a red negative control row, not as a green one.

## Structural check: gpu_timing (timing demos)

`gpu_timing` is the first demo whose subject is a number that **cannot** be compared: it reads
GPU timestamps (D3D12 query heap + resolve, Vulkan `VkQueryPool` times `timestampPeriod`) and
prints milliseconds per rendered frame. Those milliseconds depend on the GPU, the driver and the
load on the machine, so neither a pixel comparison nor a cross-backend equality check says
anything about correctness. Two gate rules follow:

- **Not a pixel pair.** The demo is listed in `-TimingDemos` (default `gpu_timing`) and the pixel
  loop skips it. Without the skip the gate would compare two debug frames and, while only the
  D3D12 backend existed, fail on `only d3d12 built; vulkan_gpu_timing is missing` - step 6's
  half-landed-pair rule, which is about demos that *do* have to match. Until this check landed,
  the generic pair loop did pick `gpu_timing` up as an 11th pixel pair (the runs before T43 read
  24 targets / 11 pairs / 2 functional; its frozen screenshots happen to match); moving it here
  makes the tail read 24 targets / 10 pairs / 3 functional checks.
- **Shape instead of equality.** The gate checks what a broken timing demo cannot fake, on the
  normal `--frames 120` run every target gets in step 3:

| Rule | Value | What it catches |
| --- | --- | --- |
| Record format | lines matching `[TIMING] frame=<N> ms=<v>` | demo measures something else or prints nothing |
| Record count | exactly `-Frames` (120) | only the first frame measured, or the loop cut short |
| Frame numbers | unique | one frame printed 120 times |
| Per-record value | finite double, `0 < ms <= 60000` | unresolved query (all zeros), NaN/negative, unit blow-up |
| Mean value | inside `[MinTimingAvgMs 0.01, MaxTimingAvgMs 5000]` (ms) | all-zero timer, or nanoseconds reported as ms; deliberately loose so a fast or slow GPU never fails |
| Everything step 3 already checks | exit `0`, no `[ERROR]`, no non-whitelisted `[WARN]`, `Rendered N frames in total` | crash or early exit |

Contract for a demo in `-TimingDemos`:

| Requirement | Why |
| --- | --- |
| Prints `[TIMING] frame=<N> ms=<v>` once per rendered frame, `N` unique, `v` in milliseconds | the gate parses exactly that format |
| Measures GPU time (D3D12 query heap / Vulkan `VkQueryPool`), not a CPU `chrono` around submit | a CPU timer is also `> 0`; the point of the demo is the GPU timestamp path |
| Both backends print the same format | identical assertions run on `d3d12_gpu_timing` and `vulkan_gpu_timing` |
| A half-landed demo (only one backend built) is red | same rule as pixel pairs: `only d3d12 built; vulkan_gpu_timing is missing`; the missing backend gets a FAIL row in the timing table |
| Not built on any backend yet | no rows, no count: the gate stays at `2 functional check(s)` until `gpu_timing` exists |

Counting: a timing demo counts **once per demo** (one table row per backend, one check) into the
same `functional check(s)` slot of the verdict line, so the line keeps its canonical shape for
`scripts/ci-check.ps1` (`docs.gate`): `2 functional check(s)` before `gpu_timing` existed
(`resize_swapchain_rebuild` + the `compute_buffer_readback` negative control), `3 functional
check(s)` now that `gpu_timing` is built on both backends (the third check is this structural
timing check). The landed demo reads `gpu_timing d3d12 120 0.099 PASS shape OK` and `gpu_timing
vulkan 120 0.089 PASS shape OK` on the baseline below.

A `FAIL` prints the reasons in the `Note` column and turns the target row red as well, e.g.
`120 value(s) outside 0 < ms <= 60000; mean 0.000 ms outside [0.01, 5000]` (queries never
resolved) or `saw 0 [TIMING] record(s), expected 120 (one per frame)` (the demo never printed
records). Self-test evidence from T43 (a throw-away fake `gpu_timing` exe in the private build
tree, not committed, run before the real demo landed): 120 valid records on both fake backends ->
`gpu_timing d3d12 120 0.420 PASS shape OK`, all targets / pairs / checks PASS (the two extra
targets were the fake pair); all-zero values -> `120 value(s) outside 0 < ms <= 60000; mean 0.000
ms outside [0.01, 5000]` -> `VERIFY FAILED: d3d12_gpu_timing | gpu_timing d3d12 (functional)`;
only one backend built -> `only d3d12 built; vulkan_gpu_timing is missing` -> `VERIFY FAILED:
gpu_timing vulkan (functional)`; fake deleted -> back to the 22-target baseline of that moment
with no timing rows and no timing count.

## Isolated build directories (`build.bat <tag>`)

`out/<config>` is a shared tree: two people running `build.bat clean` at the same time
delete each other's binaries, and the gate then reports a mixture of real failures and
"binary disappeared" rows. Both failure modes were observed on this repository, so the
build script accepts an optional tag:

| Command | Output directory |
| --- | --- |
| `build.bat`, `build.bat clean` | `out/debug` |
| `build.bat release` | `out/release` |
| `build.bat clean orion` | `out/orion/debug` |
| `build.bat release orion` | `out/orion/release` |

`pwsh scripts/verify.ps1 -BuildTag orion` passes the tag through and looks for the demos
in `out/orion/debug/bin`, so one person can keep a private build tree and run the gate
while others rebuild the default one. Two related rules make that safe:

- `clean` removes **only** the configuration being built (`out/debug` or
  `out/<tag>/<config>`), never all of `out/`; wiping everything also wiped every tagged
  tree, which is exactly how a private build folder used to disappear mid-run.
- A successful build must have produced at least one executable. An empty
  `out/<config>/bin` makes `build.bat` print `[build] FAILED (no executable produced)`
  and return non-zero instead of `Build OK`.

Known limitation: every configuration still copies `compile_commands.json` to the
repository root (the copy is a CMake target, not part of `build.bat`), so parallel
configurations overwrite each other's copy. It only affects `clice`/`clangd`, not the
build or the gate.

## Extending the gate

- New demo: add the target to `CMakeLists.txt` and make it accept `--frames <N>` (the
  shared runner does this for you). The next `verify.ps1` run includes it automatically:
  discovery, the per-target run and the pixel pair are all name-driven
  (`d3d12_<name>` / `vulkan_<name>`).
- New demo whose two backends are not expected to produce the same pixels (a resize demo):
  pass its name to `-FunctionalDemos` and give it a `--resize-test`-style scripted mode that
  prints at least `-MinResizeStages` stage records and `-MinResizeEvents` rebuild records.
  Do not add it to the pixel table and do not paper over it with a high `-PixelMaxDiffPct`.
- New demo whose numbers differ by GPU and driver by nature (a timing demo): pass its name
  to `-TimingDemos`; it then prints `[TIMING] frame=<N> ms=<v>` once per frame and the gate
  checks the shape of that report instead of pixels or equality (see
  [Structural check: gpu_timing](#structural-check-gpu_timing-timing-demos)).
- New self check inside a demo (a CPU-vs-GPU comparison of any kind): also give it an
  `--expect-failure` mode and add its name to `-NegativeControlDemos`, otherwise the check
  is never proven to be able to fail.
- The last line is the machine-readable verdict, so a log can be scraped without parsing
  the tables. Counts are: `target(s)` = every executable the gate runs (15 demos x 2
  backends = 30), `pair(s)` = demos compared cross-backend by pixels (13, i.e. every demo
  except the functional and timing demos), `functional check(s)` = functional demos plus
  timing (structural) demos, one per demo and not one per backend row (3 today:
  `resize_swapchain_rebuild` + the `compute_buffer_readback` negative control + `gpu_timing`):

  ```
  VERIFY OK, 30 target(s) 30 PASS, 13 pair(s) 13 PASS, 3 functional check(s) 3 PASS
  ```
  and when something is red, the same line turns into `VERIFY FAILED:` followed by the
  failed rows (`vulkan_<demo>`, `<demo> (pixels)`, `<demo> vulkan (functional)`), so a
  scraper never has to parse the tables.
- New deliberate warning: append the substring to `scripts/known-warnings.txt` **and**
  document the reason there and in this file.
- If a demo needs more than the default time budget, raise `-TimeoutSec` rather than
  removing the timeout.
