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
   tree. The build is skipped with `-SkipBuild` when you only want to re-run the checks.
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
   `[ERROR]` record, and every `[WARN]` record matches `scripts/known-warnings.txt`.
   The script exits `0` only when all targets pass; otherwise it exits `1` and lists
   the failing targets.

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

## Baseline on master (648d352)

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

## Extending the gate

- New demo: add the target to `CMakeLists.txt` and make it accept `--frames <N>` (the
  shared runner does this for you). The next `verify.ps1` run includes it automatically.
- New deliberate warning: append the substring to `scripts/known-warnings.txt` **and**
  document the reason there and in this file.
- If a demo needs more than the default time budget, raise `-TimeoutSec` rather than
  removing the timeout.
