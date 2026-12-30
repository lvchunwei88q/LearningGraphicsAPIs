<#
.SYNOPSIS
    Regression gate: build the project, run every demo headless for a fixed number of
    frames, and print one PASS/FAIL table.

.DESCRIPTION
    This is the single command that answers "is the repo still healthy?":

      1. (optional) clean rebuild through build.bat, so the binaries under test are
         produced from the current sources, not from a stale build tree.
      2. Discover every executable in the build output directory. Nothing is hard
         coded, so a newly added demo is picked up automatically.
      3. Run each executable with `--frames <N>`; the demos exit by themselves after
         that many frames, which makes them usable without a human touching the window.
      4. Collect the exit code plus the [ERROR] / [WARN] lines the demos print, and
         compare the warnings against a small whitelist of known driver/validation
         quirks (see scripts/known-warnings.txt).
      5. Print a table and exit with 0 only when every target passed.

    The script is CI style: no prompts, no UI interaction, all paths relative to the
    repository root, exit code carries the verdict.

.PARAMETER Frames
    Frames to render per demo before it exits on its own. Default 120.

.PARAMETER TimeoutSec
    Hard per-executable timeout. A demo that hangs is killed and reported as FAIL.

.PARAMETER SkipBuild
    Reuse the existing binaries in the output directory instead of rebuilding.

.PARAMETER Config
    debug (default) or release. Selects out/<config>/bin and the build.bat argument.

.PARAMETER Expect
    Extra target names that must exist in the output directory. Used to prove the gate
    fails when a promised demo is missing (self test), and useful in CI where a target
    list is pinned by the pipeline.

.PARAMETER SkipPixel
    Skip the cross-backend pixel check. Use it while iterating on a single backend; the
    check is part of the default run because "both APIs draw the same picture" is the
    property these examples exist to teach.

.PARAMETER PixelFrames
    Frames rendered before the screenshot is taken in the pixel check. Default 30, enough
    to get past any first-frame state and much faster than a full run.

.PARAMETER FreezeTime
    Value passed to --freeze-time, so both backends capture the very same animation phase.
    Default 0.723 s. Without a frozen time the comparison would measure wall-clock drift,
    not the renderer (see docs/verification.md).

.PARAMETER PixelMaxDiffPct
    Share of pixels, in percent, that may exceed -PixelTolerance on any channel. Default
    0.5, i.e. 99.5% of the pixels must match.

.PARAMETER PixelTolerance
    Per-channel tolerance for the pixel check, 0..255. Default 8.

.PARAMETER FunctionalDemos
    Demos that are verified with a functional check instead of the cross-backend pixel
    comparison, because "the two windows show the same pixels" is not a property they
    have: `resize_swapchain_rebuild` rebuilds the swap chain, RTV/DSV and viewports on a
    window resize, and the two backends reach the same state through different call
    sequences and timings. They are instead run with `--resize-test` and must report at
    least three size changes with no [ERROR]. Default: resize_swapchain_rebuild.

.PARAMETER MinResizeEvents
    How many lines mentioning `resize` a `--resize-test` run must print, i.e. evidence that
    something was actually rebuilt. Default 3 (the script does three rebuilds).

.PARAMETER MinResizeStages
    How many `[resize-test] stage N/M` records the run must print. Default 4, the number of
    sizes in the committed script: 1280x720, 960x540, 1600x900, 1280x720.

.PARAMETER NumericDemos
    Demos whose stdout must contain a numerical verdict, not just pictures. A demo that
    copies GPU results back to the CPU (`compute_buffer_readback`) prints
    `[INFO] [verify] PASS: ...`; without that line the gate would accept a demo that
    silently stopped validating. Default: compute_buffer_readback.

.PARAMETER NegativeControlDemos
    Demos that implement `--expect-failure`, a deliberate-fault mode used to prove the
    self check can actually fail (a self test that always prints PASS is worthless). The
    gate runs them with `--expect-failure` and requires a **non-zero** exit plus the
    `negative control OK` line. Default: compute_buffer_readback.

.PARAMETER TimingDemos
    Demos that measure GPU time and print one `[TIMING] frame=<N> ms=<v>` record per
    rendered frame (`gpu_timing`). Wall-clock numbers differ by GPU and driver, so these
    demos are never compared pixel by pixel and never compared across backends. The gate
    checks the shape of the report instead, on the normal `--frames` run: exactly one
    record per frame, unique frame numbers, every value finite and inside
    (0, 60000] ms, and the mean inside [MinTimingAvgMs, MaxTimingAvgMs]. Each demo counts
    as one structural check (it shares the `functional check(s)` slot of the verdict
    line). A demo that is not built on any backend is skipped and not counted, so the
    parameter can name a demo before it lands. Default: gpu_timing.

.PARAMETER MinTimingAvgMs
    Lower bound for the mean of the `[TIMING]` ms values. Default 0.01: catches a query
    that was never resolved (all zeros) or an uninitialised timer.

.PARAMETER MaxTimingAvgMs
    Upper bound for the mean of the `[TIMING]` ms values. Default 5000: catches a unit
    mix-up (nanoseconds reported as milliseconds) without pinning a real number.

.PARAMETER OnlyDemos
    Run only the named demos instead of the whole set (bare demo names such as `gpu_timing`
    or `shadow_map`, given as separate arguments or as one comma-separated list; a `d3d12_`
    / `vulkan_` prefix is ignored): their `--frames` targets, their pixel pair, and their
    functional / negative-control / timing checks. Meant for
    fast local iteration together with -SkipBuild; without -SkipBuild the build step still
    rebuilds everything. A name that was not built at all is reported as a FAIL row.
    Default: empty (run every demo). The verdict line keeps its canonical shape, but its
    counts describe only the selected demos, so a filtered run is a development aid - the
    release gate is a run without -OnlyDemos.

.EXAMPLE
    pwsh scripts/verify.ps1
    Clean rebuild, run all demos with --frames 120, print the table.

.EXAMPLE
    pwsh scripts/verify.ps1 -SkipBuild -SkipPixel
    Reuse the binaries and skip the pixel check: the fastest smoke run.

.EXAMPLE
    pwsh scripts/verify.ps1 -SkipBuild -BuildTag dev -OnlyDemos gpu_timing,shadow_map
    Re-run only the two named demos (their targets, the shadow_map pixel pair and the
    gpu_timing structural check) on the binaries already built into out/dev/debug; the
    machine-readable summary still lands in out/dev/debug/verify-summary.json.

.EXAMPLE
    pwsh scripts/verify.ps1 -SkipBuild -Expect d3d12_texture
    Fail because d3d12_texture does not exist yet - this is how the negative path is tested.
#>
[CmdletBinding()]
param(
    [int]    $Frames = 120,
    [int]    $TimeoutSec = 120,
    [switch] $SkipBuild,
    [ValidateSet('debug', 'release')]
    [string] $Config = 'debug',
    [string] $BuildTag = '',
    [string[]] $Expect = @(),
    [switch] $SkipPixel,
    [int]    $PixelFrames = 30,
    [double] $FreezeTime = 0.723,
    [double] $PixelMaxDiffPct = 0.5,
    [ValidateRange(0, 255)]
    [int]    $PixelTolerance = 8,
    [string[]] $FunctionalDemos = @('resize_swapchain_rebuild'),
    [int]    $MinResizeEvents = 3,
    [int]    $MinResizeStages = 4,
    [string[]] $NumericDemos = @('compute_buffer_readback'),
    [string[]] $NegativeControlDemos = @('compute_buffer_readback'),
    [string[]] $TimingDemos = @('gpu_timing'),
    [double] $MinTimingAvgMs = 0.01,
    [double] $MaxTimingAvgMs = 5000,
    [string[]] $OnlyDemos = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# --- Layout -----------------------------------------------------------------------
# Everything is derived from the script location so the gate works from any cwd.
$repoRoot  = Split-Path -Parent $PSScriptRoot
# A build tag moves the whole gate into out/<tag>/<config>, so a run cannot be disturbed
# by somebody else rebuilding the shared out/<config> tree (that failure mode showed up
# twice: binaries vanish between discovery and launch, and a build reports OK with an
# empty bin folder because another clean deleted the files mid-flight).
if ($BuildTag) {
    $buildDir = Join-Path $repoRoot (Join-Path 'out' (Join-Path $BuildTag $Config))
} else {
    $buildDir = Join-Path $repoRoot (Join-Path 'out' $Config)
}
$binDir    = Join-Path $buildDir 'bin'
$logDir    = Join-Path $buildDir 'verify-logs'
$whitelist = Join-Path $PSScriptRoot 'known-warnings.txt'

# --- Helpers ----------------------------------------------------------------------
function Write-Header([string]$Text) {
    Write-Host ''
    Write-Host ('=' * 78)
    Write-Host $Text
    Write-Host ('=' * 78)
}

# Load the whitelist: one substring per line, '#' starts a comment.
function Get-Whitelist {
    if (-not (Test-Path -LiteralPath $whitelist)) { return @() }
    $patterns = @()
    foreach ($line in Get-Content -LiteralPath $whitelist) {
        $trimmed = $line.Trim()
        if ($trimmed -eq '' -or $trimmed.StartsWith('#')) { continue }
        $patterns += $trimmed
    }
    return $patterns
}

# A [WARN] line counts as whitelisted only if it contains one of the known substrings.
function Test-Whitelisted([string]$Line, [string[]]$Patterns) {
    foreach ($p in $Patterns) {
        if ($Line.Contains($p)) { return $true }
    }
    return $false
}

# Write a JSON document (UTF-8, no BOM) to $Path; the parent directory must exist. Used for
# the machine-readable summary out/<...>/verify-summary.json, never for the verdict itself.
function Write-JsonFile([string]$Path, $Object) {
    $dir = Split-Path -Parent $Path
    if (-not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $json = $Object | ConvertTo-Json -Depth 8
    [System.IO.File]::WriteAllText($Path, $json + "`n", (New-Object System.Text.UTF8Encoding($false)))
}

# -OnlyDemos filter, normalized to bare demo names ("d3d12_foo" -> "foo"). Accepts both
# separate arguments and a comma-separated list (pwsh -File passes "a,b" as one string);
# empty means every demo.
$onlySet = @($OnlyDemos | ForEach-Object { $_ -split ',' } |
    ForEach-Object { ($_.Trim() -replace '^(d3d12|vulkan)_', '') } |
    Where-Object { $_ -ne '' } | Select-Object -Unique)

# --- 1. Build ---------------------------------------------------------------------
$buildOk = $true
$buildStart = Get-Date   # used below to prove that the binaries really were rebuilt
if ($SkipBuild) {
    Write-Header "Build: skipped (-SkipBuild), reusing $binDir"
} else {
    Write-Header ("Build: build.bat clean ({0}{1})" -f $Config, $(if ($BuildTag) { ', tag ' + $BuildTag } else { '' }))
    $buildLog = Join-Path $env:TEMP ("verify-build-{0}.log" -f $PID)
    $buildArgs = @('/c', 'build.bat', 'clean')
    if ($Config -eq 'release') { $buildArgs += 'release' }
    if ($BuildTag) { $buildArgs += $BuildTag }

    # Run build.bat through cmd.exe and let PowerShell wait for the exit code. Two
    # notes:
    #  - the batch file must stay ASCII-only on this machine (cmd parses it with the
    #    active code page), so nothing here is translated;
    #  - `Start-Process -Wait` is avoided on purpose: it also waits for handles that
    #    grandchildren inherited, and the build hangs there even after ninja is done.
    $buildTimer = [System.Diagnostics.Stopwatch]::StartNew()
    Push-Location $repoRoot
    try {
        & cmd.exe @buildArgs 1> $buildLog 2> ($buildLog + '.err')
        $buildExit = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    $buildTimer.Stop()
    # Echo the interesting part of the build log: errors first, then the last lines.
    $buildText = @()
    if (Test-Path -LiteralPath $buildLog) { $buildText = Get-Content -LiteralPath $buildLog }
    $buildErrors = @($buildText | Where-Object { $_ -match 'error|FAILED' })
    if ($buildErrors.Count -gt 0) {
        Write-Host 'Build log (lines mentioning error/FAILED):' -ForegroundColor Red
        $buildErrors | Select-Object -First 40 | ForEach-Object { Write-Host "  $_" }
    }
    $buildText | Select-Object -Last 8 | ForEach-Object { Write-Host "  $_" }
    Write-Host ("Build exit code: {0}  ({1:N1}s)" -f $buildExit, $buildTimer.Elapsed.TotalSeconds)

    if ($buildExit -ne 0) {
        $buildOk = $false
        Write-Host 'Build FAILED - the demos would be stale, stopping here.' -ForegroundColor Red
    }
}

# --- 2. Discover executables ------------------------------------------------------
$results = @()
$pixelRows = @()
$pixelDetails = @{}
$functionalRows = @()
$timingRows = @()
$patterns = Get-Whitelist

if ($buildOk) {
    if (-not (Test-Path -LiteralPath $binDir)) {
        Write-Host "Output directory not found: $binDir" -ForegroundColor Red
        $buildOk = $false
    } else {
        New-Item -ItemType Directory -Force -Path $logDir | Out-Null
        $exes = @(Get-ChildItem -LiteralPath $binDir -Filter *.exe -File | Sort-Object Name)

        # Freshness guard. build.bat used to print "Build OK" and return 0 even when the
        # linker failed, which would leave the previous binaries in place and turn this
        # gate into a very convincing lie (4/4 PASS on stale executables). A build step
        # that did not touch an executable therefore fails the run here.
        if (-not $SkipBuild) {
            foreach ($exe in $exes) {
                if ($exe.LastWriteTime -lt $buildStart) {
                    $results += [pscustomobject]@{
                        Target      = $exe.BaseName
                        ExitCode    = '-'
                        Errors      = '-'
                        BadWarnings = '-'
                        Result      = 'FAIL'
                        Note        = ('binary not rebuilt (mtime {0:HH:mm:ss} < build start {1:HH:mm:ss})' -f $exe.LastWriteTime, $buildStart)
                    }
                }
            }
        }

        # Targets named in -Expect that were not produced: the negative path of the gate.
        $foundNames = @($exes | ForEach-Object { $_.BaseName })
        foreach ($expected in $Expect) {
            if ($foundNames -notcontains $expected) {
                $results += [pscustomobject]@{
                    Target        = $expected
                    ExitCode      = '-'
                    Errors        = '-'
                    BadWarnings   = '-'
                    Result        = 'FAIL'
                    Note          = 'missing target (expected but not built)'
                }
            }
        }

        # -OnlyDemos keeps just the requested demos (both backends) for the --frames loop,
        # the pixel pairs and the functional / negative-control / timing checks. A requested
        # name that produced no executable at all is a FAIL row, not a silent skip.
        if ($onlySet.Count -gt 0) {
            $presentDemos = @($exes | ForEach-Object { $_.BaseName -replace '^(d3d12|vulkan)_', '' } | Select-Object -Unique)
            foreach ($wanted in $onlySet) {
                if ($presentDemos -notcontains $wanted) {
                    $results += [pscustomobject]@{
                        Target      = $wanted
                        ExitCode    = '-'
                        Errors      = '-'
                        BadWarnings = '-'
                        Result      = 'FAIL'
                        Note        = 'requested by -OnlyDemos but not built'
                    }
                }
            }
            $exes = @($exes | Where-Object { $onlySet -contains ($_.BaseName -replace '^(d3d12|vulkan)_', '') })
            Write-Host ("OnlyDemos filter: {0} ({1} executable(s) selected)" -f ($onlySet -join ', '), $exes.Count)
        }

        # --- 3./4. Run each demo headless and collect the verdict ---------------
        foreach ($exe in $exes) {
            $stdout = Join-Path $logDir ($exe.BaseName + '.stdout.txt')
            $stderr = Join-Path $logDir ($exe.BaseName + '.stderr.txt')
            Remove-Item -LiteralPath $stdout, $stderr -ErrorAction SilentlyContinue

            $timer = [System.Diagnostics.Stopwatch]::StartNew()
            # out/<config> is a shared build tree: a second person running build.bat clean
            # at the same time deletes the binaries this loop just discovered. Say that out
            # loud instead of letting Start-Process throw an unhelpful "file not found".
            if (-not (Test-Path -LiteralPath $exe.FullName)) {
                $results += [pscustomobject]@{
                    Target      = $exe.BaseName
                    ExitCode    = '-'
                    Errors      = '-'
                    BadWarnings = '-'
                    Result      = 'FAIL'
                    Note        = 'binary disappeared before launch (concurrent build in the same out tree?)'
                }
                Write-Host "    $($exe.BaseName): binary disappeared before launch - someone else is building in $buildDir" -ForegroundColor Yellow
                continue
            }
            try {
                $proc = Start-Process -FilePath $exe.FullName -ArgumentList '--frames', $Frames `
                    -WorkingDirectory $exe.DirectoryName -PassThru -NoNewWindow `
                    -RedirectStandardOutput $stdout -RedirectStandardError $stderr
            } catch {
                # Even the existence check above races with a concurrent clean; a throw here
                # would abort the whole run and hide which target was affected.
                $results += [pscustomobject]@{
                    Target      = $exe.BaseName
                    ExitCode    = '-'
                    Errors      = '-'
                    BadWarnings = '-'
                    Result      = 'FAIL'
                    Note        = 'could not start: ' + $_.Exception.Message
                }
                Write-Host "    $($exe.BaseName): could not start - $($_.Exception.Message)" -ForegroundColor Yellow
                continue
            }
            $finished = $proc.WaitForExit($TimeoutSec * 1000)
            $timer.Stop()
            if (-not $finished) {
                try { $proc.Kill() } catch { }
                $exitCode = 'timeout'
                $note = "killed after $TimeoutSec s"
            } else {
                $exitCode = $proc.ExitCode
                $note = ('{0:N1}s' -f $timer.Elapsed.TotalSeconds)
            }

            $outLines = @()
            if (Test-Path -LiteralPath $stdout) { $outLines = Get-Content -LiteralPath $stdout }

            # Group the log into records: a line tagged with [INFO]/[WARN]/[ERROR] starts a
            # record, and every following untagged line belongs to it. The Vulkan validation
            # layer prints its verdict indented below the [WARN] line, so the whitelist has to
            # be matched against the whole record, not against the first line alone.
            $records = New-Object System.Collections.ArrayList
            foreach ($line in $outLines) {
                if ($line -match '^\[(INFO|WARN|ERROR)\]') {
                    [void]$records.Add([pscustomobject]@{
                        Tag  = $Matches[1]
                        Text = $line
                    })
                } elseif ($records.Count -gt 0) {
                    $last = $records[$records.Count - 1]
                    $last.Text = $last.Text + "`n" + $line
                }
            }

            $errorRecords = @($records | Where-Object { $_.Tag -eq 'ERROR' })
            $warnRecords  = @($records | Where-Object { $_.Tag -eq 'WARN' })
            $badWarns     = @($warnRecords | Where-Object { -not (Test-Whitelisted $_.Text $patterns) })

            $passed = ($exitCode -eq 0) -and ($errorRecords.Count -eq 0) -and ($badWarns.Count -eq 0)
            if (-not $passed -and $badWarns.Count -gt 0) {
                $note = $note + '; non-whitelisted WARN'
            }
            if (-not $passed -and $errorRecords.Count -gt 0) {
                $note = $note + '; [ERROR] present'
            }

            # A demo has to prove it actually ran. Without this, an empty binary (a target
            # that links a placeholder .cpp while the real source is still being written, or
            # one that bails out on an unknown argument) exits 0 with no output and would be
            # counted as PASS - the same class of lie as a build that "succeeds" while the
            # linker failed. The shared runner always prints this closing line.
            $ranFrames = 'Rendered ' + $Frames + ' frames in total'
            if (-not ($outLines -match [regex]::Escape($ranFrames))) {
                $passed = $false
                $note = $note + '; missing "' + $ranFrames + '" (demo did not run to completion)'
            }

            # Numerical demos additionally have to print their CPU-side verdict. Without
            # this, a readback demo whose validation quietly stopped running (or quietly
            # stopped comparing) would look exactly like a passing one: exit 0, frames
            # rendered, no warnings.
            $demoName = $exe.BaseName -replace '^(d3d12|vulkan)_', ''
            if ($NumericDemos -contains $demoName) {
                if (-not ($outLines -match '\[verify\] PASS:')) {
                    $passed = $false
                    $note = $note + '; missing "[verify] PASS:" (numeric validation did not run or did not pass)'
                }
            }

            # Timing demos (`gpu_timing`) measure wall-clock GPU time. Those numbers differ
            # between GPUs and drivers, so there is nothing to compare pixel by pixel or
            # backend against backend; what the gate can and must check is the shape of the
            # report. The three ways a broken timing demo still exits 0 with a clean log:
            # the queries were never resolved (every value is 0), only the first frame was
            # measured (one record instead of one per frame), or a unit mix-up reports
            # nanoseconds as milliseconds. Each one is caught below; none of the checks
            # pins a real timing value.
            if ($TimingDemos -contains $demoName) {
                $timingValues = New-Object 'System.Collections.Generic.List[double]'
                $timingFrames = New-Object 'System.Collections.Generic.HashSet[int]'
                $timingUnparsed = 0
                foreach ($line in $outLines) {
                    if ($line -notmatch '\[TIMING\]\s+frame\s*=\s*(\d+)\s+ms\s*=\s*(\S+)') { continue }
                    $frameNo = 0
                    [void][int]::TryParse($Matches[1], [ref]$frameNo)
                    [void]$timingFrames.Add($frameNo)
                    $ms = 0.0
                    $parsed = [double]::TryParse($Matches[2], [System.Globalization.NumberStyles]::Float,
                        [System.Globalization.CultureInfo]::InvariantCulture, [ref]$ms)
                    if (-not $parsed -or [double]::IsNaN($ms) -or [double]::IsInfinity($ms)) {
                        $timingUnparsed++
                        continue
                    }
                    $timingValues.Add($ms)
                }
                $timingAvg = 0.0
                if ($timingValues.Count -gt 0) {
                    $timingAvg = ($timingValues | Measure-Object -Average).Average
                }
                $timingReasons = @()
                if ($timingValues.Count -ne $Frames) {
                    $timingReasons += ('saw {0} [TIMING] record(s), expected {1} (one per frame)' -f $timingValues.Count, $Frames)
                }
                if ($timingFrames.Count -ne ($timingValues.Count + $timingUnparsed)) {
                    $timingReasons += 'frame numbers repeat or do not parse'
                }
                if ($timingUnparsed -gt 0) {
                    $timingReasons += ('{0} ms value(s) did not parse as a finite number' -f $timingUnparsed)
                }
                $outOfRange = @($timingValues | Where-Object { $_ -le 0 -or $_ -gt 60000 })
                if ($outOfRange.Count -gt 0) {
                    $timingReasons += ('{0} value(s) outside 0 < ms <= 60000' -f $outOfRange.Count)
                }
                if ($timingValues.Count -gt 0 -and ($timingAvg -lt $MinTimingAvgMs -or $timingAvg -gt $MaxTimingAvgMs)) {
                    $timingReasons += ('mean {0:N3} ms outside [{1}, {2}]' -f $timingAvg, $MinTimingAvgMs, $MaxTimingAvgMs)
                }
                $timingPassed = ($timingReasons.Count -eq 0)
                if (-not $timingPassed) {
                    $passed = $false
                    $note = $note + '; timing check FAIL: ' + ($timingReasons -join '; ')
                }
                $backendName = $(if ($exe.BaseName.StartsWith('vulkan_')) { 'vulkan' } else { 'd3d12' })
                $timingRows += [pscustomobject]@{
                    Demo    = $demoName
                    Backend = $backendName
                    Records = $timingValues.Count
                    AvgMs   = ('{0:N3}' -f $timingAvg)
                    Result  = $(if ($timingPassed) { 'PASS' } else { 'FAIL' })
                    Note    = $(if ($timingPassed) { 'shape OK' } else { $timingReasons -join '; ' })
                }
            }

            $results += [pscustomobject]@{
                Target      = $exe.BaseName
                ExitCode    = $exitCode
                Errors      = $errorRecords.Count
                BadWarnings = $badWarns.Count
                Result      = $(if ($passed) { 'PASS' } else { 'FAIL' })
                Note        = $note
            }

            # Show the offending records immediately; the full stdout stays in the log file.
            foreach ($rec in (@($errorRecords) + @($badWarns) | Select-Object -First 3)) {
                Write-Host "    $($exe.BaseName): $($rec.Text)" -ForegroundColor Yellow
            }
        }

        # A timing demo is promised on both backends as well. The pixel loop skips it, so the
        # "only one backend was built" rule of step 6 does not reach it; apply the same rule
        # here, otherwise a half-landed timing demo (only d3d12 built) would count as a green
        # structural check instead of showing up as a red row.
        foreach ($name in $TimingDemos) {
            if ($onlySet.Count -gt 0 -and ($onlySet -notcontains $name)) { continue }
            $built = @($timingRows | Where-Object { $_.Demo -eq $name })
            if ($built.Count -eq 1) {
                $present = ($built | ForEach-Object { $_.Backend }) -join '/'
                $absent = $(if ($present -eq 'd3d12') { 'vulkan' } else { 'd3d12' })
                $timingRows += [pscustomobject]@{
                    Demo    = $name
                    Backend = $absent
                    Records = '-'
                    AvgMs   = '-'
                    Result  = 'FAIL'
                    Note    = "only $present built; ${absent}_$name is missing"
                }
                Write-Host "    ${name}: only $present built - ${absent}_${name} is missing" -ForegroundColor Yellow
            }
        }

        # --- 5. Cross-backend pixel check --------------------------------------
        # Every <name> that exists as both d3d12_<name> and vulkan_<name> is a pair: the
        # same geometry, shaders and state driven through two APIs, so a frozen animation
        # phase must produce the same picture. This is the check that catches the mistakes
        # a log-only gate cannot see (winding order, depth func, transpose of the matrix).
        $pixelRows = @()
        if (-not $SkipPixel) {
            Write-Header ("Cross-backend pixel check (--frames {0} --freeze-time {1})" -f $PixelFrames, $FreezeTime)
            $pixelDir = Join-Path $buildDir 'verify-pixels'
            New-Item -ItemType Directory -Force -Path $pixelDir | Out-Null
            $compareScript = Join-Path $PSScriptRoot 'compare-ppm.ps1'

            $pairs = @{}
            foreach ($exe in $exes) {
                if ($exe.BaseName -match '^(d3d12|vulkan)_(.+)$') {
                    $backend = $Matches[1]
                    $name    = $Matches[2]
                    if (-not $pairs.ContainsKey($name)) { $pairs[$name] = @{} }
                    $pairs[$name][$backend] = $exe
                }
            }

            foreach ($name in ($pairs.Keys | Sort-Object)) {
                $pair = $pairs[$name]
                if ($FunctionalDemos -contains $name) {
                    continue   # not a pixel-comparable demo: checked functionally below
                }
                if ($TimingDemos -contains $name) {
                    # A timing demo reports wall-clock milliseconds, which differ by GPU and
                    # driver; there is nothing to compare across backends. Leaving it in the
                    # pair loop would both compare meaningless pixels and - while only one
                    # backend has landed - fail on "only d3d12 built"; its structural check
                    # is in the main loop instead.
                    continue
                }
                if (-not ($pair.ContainsKey('d3d12') -and $pair.ContainsKey('vulkan'))) {
                    # A demo is promised as a pair, so "only one backend was built" is a
                    # failure, not a reason to skip silently. Renaming or deleting one of the
                    # two executables (this gate's negative test) lands exactly here, and a
                    # half-landed batch shows up as a red row instead of a missing row.
                    $present = (@($pair.Keys | Sort-Object) -join '/')
                    $absent  = $(if ($pair.ContainsKey('d3d12')) { 'vulkan' } else { 'd3d12' })
                    $pixelRows += [pscustomobject]@{
                        Pair      = $name
                        BeyondTol = '-'
                        MaxDelta  = '-'
                        Result    = 'FAIL'
                        Note      = ("only $present built; ${absent}_$name is missing")
                    }
                    Write-Host "    ${name}: only $present built - ${absent}_$name is missing" -ForegroundColor Yellow
                    continue
                }

                $ppm = @{}
                $runNote = @()
                foreach ($backend in 'd3d12', 'vulkan') {
                    $exe    = $pair[$backend]
                    $target = Join-Path $pixelDir ($name + '.' + $backend + '.ppm')
                    $log    = Join-Path $pixelDir ($name + '.' + $backend + '.log')
                    Remove-Item -LiteralPath $target, $log -ErrorAction SilentlyContinue
                    if (-not (Test-Path -LiteralPath $exe.FullName)) {
                        $runNote += "$backend binary missing (concurrent build?)"
                        continue
                    }
                    # Absolute screenshot path: the demos resolve --screenshot against their
                    # own working directory, so a relative path would land next to the exe.
                    $proc = Start-Process -FilePath $exe.FullName `
                        -ArgumentList '--frames', $PixelFrames, '--freeze-time', $FreezeTime, '--screenshot', $target `
                        -WorkingDirectory $exe.DirectoryName -PassThru -NoNewWindow `
                        -RedirectStandardOutput $log -RedirectStandardError ($log + '.err')
                    if (-not $proc.WaitForExit($TimeoutSec * 1000)) {
                        try { $proc.Kill() } catch { }
                        $runNote += "$backend timeout"
                    } elseif ($proc.ExitCode -ne 0) {
                        $runNote += "$backend exit $($proc.ExitCode)"
                    }
                    if (-not (Test-Path -LiteralPath $target)) {
                        $runNote += "$backend no screenshot"
                    }
                    $ppm[$backend] = $target
                }

                if ($runNote.Count -gt 0) {
                    $pixelRows += [pscustomobject]@{
                        Pair        = $name
                        BeyondTol   = '-'
                        MaxDelta    = '-'
                        Result      = 'FAIL'
                        Note        = ($runNote -join '; ')
                    }
                    continue
                }

                $compareOutput = & $compareScript -Reference $ppm['d3d12'] -Candidate $ppm['vulkan'] `
                    -Tolerance $PixelTolerance -MaxDiffPct $PixelMaxDiffPct 2>&1
                $compareExit = $LASTEXITCODE
                foreach ($line in $compareOutput) { Write-Host "    $line" }

                $beyondText = '-'
                $deltaText  = '-'
                foreach ($line in $compareOutput) {
                    if ($line -match 'pixels beyond tolerance \d+: \d+ \(([\d.]+)%\)') { $beyondText = $Matches[1] + '%' }
                    if ($line -match 'max channel delta: (\d+)')                         { $deltaText  = $Matches[1] }
                }
                # Numeric twin of the table row for verify-summary.json (the printed table
                # keeps its string columns so existing logs stay comparable).
                $detail = [ordered]@{
                    TotalPixels    = $null
                    DifferingPx    = $null
                    BeyondPixels   = $null
                    BeyondTolPct   = $null
                    MaxDelta       = $null
                }
                foreach ($line in $compareOutput) {
                    if ($line -match 'size \d+x\d+ \((\d+) px\)') {
                        $detail.TotalPixels = [int]$Matches[1]
                    } elseif ($line -match 'differing pixels \(any delta\): (\d+)') {
                        $detail.DifferingPx = [int]$Matches[1]
                    } elseif ($line -match 'pixels beyond tolerance \d+: (\d+) \(([\d.]+)%\)') {
                        $detail.BeyondPixels = [int]$Matches[1]
                        $detail.BeyondTolPct = [double]::Parse($Matches[2], [System.Globalization.NumberStyles]::Float,
                            [System.Globalization.CultureInfo]::InvariantCulture)
                    } elseif ($line -match 'max channel delta: (\d+)') {
                        $detail.MaxDelta = [int]$Matches[1]
                    }
                }
                $pixelDetails[$name] = $detail
                $pixelRows += [pscustomobject]@{
                    Pair      = $name
                    BeyondTol = $beyondText
                    MaxDelta  = $deltaText
                    Result    = $(if ($compareExit -eq 0) { 'PASS' } else { 'FAIL' })
                    Note      = $(if ($compareExit -eq 0) { '' } else { 'backends disagree' })
                }
            }
            if ($pixelRows.Count -eq 0) {
                if ($onlySet.Count -gt 0) {
                    Write-Host ("    no pixel-comparable demo selected by -OnlyDemos ({0})" -f ($onlySet -join ', ')) -ForegroundColor Yellow
                } else {
                    Write-Host '    no pair with both d3d12 and vulkan build - pixel check skipped' -ForegroundColor Yellow
                }
            }
        }

        # --- 6. Functional checks ---------------------------------------------
        # Some demos cannot be compared pixel by pixel even though both backends exist.
        # `resize_swapchain_rebuild` is the case here: it is about *rebuilding* the swap
        # chain, render targets and viewports after a size change, and the two APIs reach
        # that state through different sequences (ResizeBuffers + recreate RTVs vs
        # vkDeviceWaitIdle + new VkSwapchainKHR + render pass + framebuffers). The pictures
        # are allowed to differ while the windows are mid-resize, so the honest check is a
        # functional one: run `--resize-test`, require exit 0, no [ERROR] record, and at
        # least -MinResizeEvents size changes reported.
        $functionalRows = @()
        Write-Header 'Functional checks (demos that are not pixel-comparable)'
        foreach ($name in $FunctionalDemos) {
            if ($onlySet.Count -gt 0 -and ($onlySet -notcontains $name)) { continue }
            $pairFound = @()
            foreach ($backend in 'd3d12', 'vulkan') {
                $targetName = "${backend}_$name"
                $exe = $exes | Where-Object { $_.BaseName -eq $targetName } | Select-Object -First 1
                if (-not $exe) { continue }   # demo not implemented on this backend yet
                $pairFound += $targetName

                $log = Join-Path $logDir ($targetName + '.resize-test.log')
                Remove-Item -LiteralPath $log -ErrorAction SilentlyContinue
                $timer = [System.Diagnostics.Stopwatch]::StartNew()
                try {
                    $proc = Start-Process -FilePath $exe.FullName -ArgumentList '--resize-test' `
                        -WorkingDirectory $exe.DirectoryName -PassThru -NoNewWindow `
                        -RedirectStandardOutput $log -RedirectStandardError ($log + '.err')
                } catch {
                    $functionalRows += [pscustomobject]@{
                        Demo = $name; Backend = $backend; ResizeEvents = '-'; Result = 'FAIL'
                        Note = 'could not start: ' + $_.Exception.Message
                    }
                    continue
                }
                $finished = $proc.WaitForExit($TimeoutSec * 1000)
                $timer.Stop()
                if (-not $finished) {
                    try { $proc.Kill() } catch { }
                    $functionalRows += [pscustomobject]@{
                        Demo = $name; Backend = $backend; ResizeEvents = '-'; Result = 'FAIL'
                        Note = "killed after $TimeoutSec s"
                    }
                    continue
                }
                $lines = if (Test-Path -LiteralPath $log) { @(Get-Content -LiteralPath $log) } else { @() }
                $errorCount = @($lines | Where-Object { $_ -match '^\[ERROR\]' }).Count
                $resizeCount = @($lines | Where-Object { $_ -match 'resize' }).Count
                $stageCount  = @($lines | Where-Object { $_ -match '\[resize-test\] stage \d+/\d+' }).Count
                $passed = ($proc.ExitCode -eq 0) -and ($errorCount -eq 0) -and
                          ($stageCount -ge $MinResizeStages) -and ($resizeCount -ge $MinResizeEvents)
                $note = ('{0:N1}s; {1} stage(s), {2} resize record(s)' -f $timer.Elapsed.TotalSeconds, $stageCount, $resizeCount)
                if ($proc.ExitCode -ne 0) { $note += "; exit $($proc.ExitCode)" }
                if ($errorCount -gt 0)    { $note += "; [ERROR] present" }
                if ($stageCount -lt $MinResizeStages) {
                    $note += "; only $stageCount stage record(s), need >= $MinResizeStages (does the demo support --resize-test?)"
                }
                if ($resizeCount -lt $MinResizeEvents) {
                    $note += "; only $resizeCount resize record(s), need >= $MinResizeEvents (nothing was rebuilt?)"
                }
                $functionalRows += [pscustomobject]@{
                    Demo = $name; Backend = $backend; ResizeEvents = $resizeCount
                    Result = $(if ($passed) { 'PASS' } else { 'FAIL' }); Note = $note
                }
            }
            if ($pairFound.Count -eq 0) {
                Write-Host "    ${name}: no executable yet - functional check skipped" -ForegroundColor Yellow
            }
        }
        # --- 7. Negative controls (--expect-failure) --------------------------
        # A self test that can only ever print PASS is not evidence. Demos that implement
        # `--expect-failure` deliberately corrupt one value on the GPU and must then FAIL:
        # non-zero exit plus a MISMATCH record and the "negative control OK" line. Running
        # this on every gate run is what keeps the numerical check honest.
        foreach ($name in $NegativeControlDemos) {
            if ($onlySet.Count -gt 0 -and ($onlySet -notcontains $name)) { continue }
            foreach ($backend in 'd3d12', 'vulkan') {
                $targetName = "${backend}_$name"
                $exe = $exes | Where-Object { $_.BaseName -eq $targetName } | Select-Object -First 1
                if (-not $exe) { continue }
                $log = Join-Path $logDir ($targetName + '.expect-failure.log')
                Remove-Item -LiteralPath $log -ErrorAction SilentlyContinue
                $timer = [System.Diagnostics.Stopwatch]::StartNew()
                try {
                    $proc = Start-Process -FilePath $exe.FullName -ArgumentList '--expect-failure' `
                        -WorkingDirectory $exe.DirectoryName -PassThru -NoNewWindow `
                        -RedirectStandardOutput $log -RedirectStandardError ($log + '.err')
                } catch {
                    $functionalRows += [pscustomobject]@{
                        Demo = $name; Backend = $backend; ResizeEvents = 'n/a'; Result = 'FAIL'
                        Note = 'negative control could not start: ' + $_.Exception.Message
                    }
                    continue
                }
                $finished = $proc.WaitForExit($TimeoutSec * 1000)
                $timer.Stop()
                if (-not $finished) {
                    try { $proc.Kill() } catch { }
                    $functionalRows += [pscustomobject]@{
                        Demo = $name; Backend = $backend; ResizeEvents = 'n/a'; Result = 'FAIL'
                        Note = 'negative control killed after ' + $TimeoutSec + ' s'
                    }
                    continue
                }
                $lines = if (Test-Path -LiteralPath $log) { @(Get-Content -LiteralPath $log) } else { @() }
                $sawMismatch = @($lines | Where-Object { $_ -match 'MISMATCH' }).Count -gt 0
                $sawOk       = @($lines | Where-Object { $_ -match 'negative control OK' }).Count -gt 0
                $passed = ($proc.ExitCode -ne 0) -and $sawMismatch -and $sawOk
                $note = ('{0:N1}s; exit {1} as required' -f $timer.Elapsed.TotalSeconds, $proc.ExitCode)
                if ($proc.ExitCode -eq 0) { $note = '; negative control exited 0 - the self check cannot fail' }
                if (-not $sawMismatch) { $note += '; no MISMATCH record' }
                if (-not $sawOk)       { $note += '; no "negative control OK" record' }
                $functionalRows += [pscustomobject]@{
                    Demo = $name; Backend = $backend; ResizeEvents = 'n/a'
                    Result = $(if ($passed) { 'PASS' } else { 'FAIL' }); Note = $note
                }
            }
        }

        if ($functionalRows.Count -gt 0) {
            $functionalRows | Format-Table -AutoSize | Out-String | Write-Host
        }
    }
}

# --- 5. Report --------------------------------------------------------------------
$summaryPath = Join-Path $buildDir 'verify-summary.json'
Write-Header 'Regression table'
if (-not $buildOk) {
    Write-Host 'Build step failed - no demo was executed.' -ForegroundColor Red
    Write-JsonFile $summaryPath ([ordered]@{
        schema = 1
        generatedAt = (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK')
        config = $Config
        buildTag = $BuildTag
        onlyDemos = @($onlySet)
        ok = $false
        verdict = 'VERIFY FAILED: build step failed'
        error = 'build failed'
        counts = [ordered]@{ targets = 0; targetsPass = 0; targetsFail = 0; pairs = 0; pairsPass = 0; pairsFail = 0; checks = 0; checksPass = 0; checksFail = 0 }
        targets = @()
        pixels = @()
        functional = @()
        timing = @()
    })
    exit 1
}
if ($results.Count -eq 0) {
    Write-Host 'No executable found: nothing was verified.' -ForegroundColor Red
    Write-JsonFile $summaryPath ([ordered]@{
        schema = 1
        generatedAt = (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK')
        config = $Config
        buildTag = $BuildTag
        onlyDemos = @($onlySet)
        ok = $false
        verdict = 'VERIFY FAILED: no executable found'
        error = 'no executable found'
        counts = [ordered]@{ targets = 0; targetsPass = 0; targetsFail = 0; pairs = 0; pairsPass = 0; pairsFail = 0; checks = 0; checksPass = 0; checksFail = 0 }
        targets = @()
        pixels = @()
        functional = @()
        timing = @()
    })
    exit 1
}

$results | Format-Table -AutoSize | Out-String | Write-Host

$failed = @($results | Where-Object { $_.Result -ne 'PASS' })
$summary = '{0} target(s): {1} PASS, {2} FAIL' -f $results.Count, ($results.Count - $failed.Count), $failed.Count
Write-Host $summary
Write-Host "Per-target stdout/stderr: $logDir"

$pixelFailed = @()
if (-not $SkipPixel) {
    Write-Header 'Cross-backend pixel table'
    if ($pixelRows.Count -gt 0) {
        $pixelRows | Format-Table -AutoSize | Out-String | Write-Host
    } else {
        Write-Host 'No d3d12/vulkan pair to compare.'
    }
    $pixelFailed = @($pixelRows | Where-Object { $_.Result -ne 'PASS' })
    $pixelSummary = '{0} pair(s): {1} PASS, {2} FAIL' -f $pixelRows.Count, ($pixelRows.Count - $pixelFailed.Count), $pixelFailed.Count
    Write-Host $pixelSummary
    Write-Host "Screenshots: $(Join-Path $buildDir 'verify-pixels')"
}

# Functional checks and structural (timing) checks are both counted per demo (one row per
# backend, one check per demo), because "resize works" or "the timing report has the right
# shape" is a property of the demo pair, not of a single executable. Both share the
# `functional check(s)` slot of the verdict line so the line keeps its canonical shape;
# a timing demo that is not built on any backend contributes no row and no count, so the
# slot only grows from 2 to 3 once `gpu_timing` actually exists.
$functionalFailed = @($functionalRows | Where-Object { $_.Result -ne 'PASS' })
$functionalDemosChecked = @($functionalRows | ForEach-Object { $_.Demo } | Select-Object -Unique)
$functionalDemosPassed = @($functionalDemosChecked | Where-Object {
    $demo = $_
    @($functionalRows | Where-Object { $_.Demo -eq $demo -and $_.Result -ne 'PASS' }).Count -eq 0
})
$timingFailed = @($timingRows | Where-Object { $_.Result -ne 'PASS' })
$timingDemosChecked = @($timingRows | ForEach-Object { $_.Demo } | Select-Object -Unique)
$timingDemosPassed = @($timingDemosChecked | Where-Object {
    $demo = $_
    @($timingRows | Where-Object { $_.Demo -eq $demo -and $_.Result -ne 'PASS' }).Count -eq 0
})
if ($timingDemosChecked.Count -gt 0) {
    Write-Header 'Structural check summary (timing demos)'
    $timingRows | Format-Table -AutoSize | Out-String | Write-Host
}
$checkDemos  = @($functionalDemosChecked) + @($timingDemosChecked)
$checkPassed = @($functionalDemosPassed) + @($timingDemosPassed)
$checkFailed = @($functionalFailed) + @($timingFailed)
if ($checkDemos.Count -gt 0) {
    Write-Header 'Functional check summary'
    Write-Host ('{0} functional check(s): {1} PASS, {2} FAIL' -f $checkDemos.Count,
        $checkPassed.Count, ($checkDemos.Count - $checkPassed.Count))
    Write-Host "Per-check logs: $logDir (*.resize-test.log)"
}

$verdict = 'VERIFY OK, {0} target(s) {1} PASS, {2} pair(s) {3} PASS, {4} functional check(s) {5} PASS' -f `
    $results.Count, ($results.Count - $failed.Count), $pixelRows.Count,
    ($pixelRows.Count - $pixelFailed.Count), $checkDemos.Count, $checkPassed.Count

$ok = ($failed.Count -eq 0 -and $pixelFailed.Count -eq 0 -and $checkFailed.Count -eq 0)
$reasons = @()
if ($failed.Count -gt 0) { $reasons += (($failed | ForEach-Object { $_.Target }) -join ', ') }
if ($pixelFailed.Count -gt 0) { $reasons += (($pixelFailed | ForEach-Object { $_.Pair + ' (pixels)' }) -join ', ') }
if ($checkFailed.Count -gt 0) { $reasons += (($checkFailed | ForEach-Object { $_.Demo + ' ' + $_.Backend + ' (functional)' }) -join ', ') }
$verdictText = if ($ok) { $verdict } else { 'VERIFY FAILED: ' + ($reasons -join ' | ') }

# Machine-readable twin of the tables: <buildDir>/verify-summary.json (for a tagged run
# that is out/<tag>/<config>/verify-summary.json). The printed verdict line above and the
# exit code are unchanged; this file exists so two runs can be diffed per demo or per pair
# (maxDelta, beyond-tolerance pixel count, verdict) without parsing table text.
$pixelJson = @()
foreach ($row in $pixelRows) {
    $d = $null
    if ($pixelDetails.ContainsKey($row.Pair)) { $d = $pixelDetails[$row.Pair] }
    $pixelJson += [ordered]@{
        pair         = $row.Pair
        result       = $row.Result
        beyondTolPct = $(if ($null -ne $d) { $d.BeyondTolPct } else { $null })
        beyondPixels = $(if ($null -ne $d) { $d.BeyondPixels } else { $null })
        differingPx  = $(if ($null -ne $d) { $d.DifferingPx } else { $null })
        maxDelta     = $(if ($null -ne $d) { $d.MaxDelta } else { $null })
        totalPixels  = $(if ($null -ne $d) { $d.TotalPixels } else { $null })
        note         = $row.Note
    }
}
$timingJson = @()
foreach ($row in $timingRows) {
    $avg = $row.AvgMs
    $avgNum = 0.0
    if ($avg -is [string] -and [double]::TryParse($avg, [System.Globalization.NumberStyles]::Float,
            [System.Globalization.CultureInfo]::InvariantCulture, [ref]$avgNum)) { $avg = $avgNum }
    $timingJson += [ordered]@{
        demo    = $row.Demo
        backend = $row.Backend
        records = $row.Records
        avgMs   = $avg
        result  = $row.Result
        note    = $row.Note
    }
}
Write-JsonFile $summaryPath ([ordered]@{
    schema          = 1
    generatedAt     = (Get-Date).ToString('yyyy-MM-ddTHH:mm:ssK')
    config          = $Config
    buildTag        = $BuildTag
    onlyDemos       = @($onlySet)
    frames          = $Frames
    pixelCheck      = (-not $SkipPixel)
    pixelFrames     = $PixelFrames
    freezeTime      = $FreezeTime
    pixelTolerance  = $PixelTolerance
    pixelMaxDiffPct = $PixelMaxDiffPct
    ok              = $ok
    verdict         = $verdictText
    counts          = [ordered]@{
        targets     = $results.Count
        targetsPass = ($results.Count - $failed.Count)
        targetsFail = $failed.Count
        pairs       = $pixelRows.Count
        pairsPass   = ($pixelRows.Count - $pixelFailed.Count)
        pairsFail   = $pixelFailed.Count
        checks      = $checkDemos.Count
        checksPass  = $checkPassed.Count
        checksFail  = ($checkDemos.Count - $checkPassed.Count)
    }
    targets         = @($results)
    pixels          = @($pixelJson)
    functional      = @($functionalRows)
    timing          = @($timingJson)
})
Write-Host "Machine-readable summary: $summaryPath"

if ($ok) {
    Write-Host $verdict -ForegroundColor Green
    exit 0
}
Write-Host $verdictText -ForegroundColor Red
exit 1
