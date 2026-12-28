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

.EXAMPLE
    pwsh scripts/verify.ps1
    Clean rebuild, run all demos with --frames 120, print the table.

.EXAMPLE
    pwsh scripts/verify.ps1 -SkipBuild -SkipPixel
    Reuse the binaries and skip the pixel check: the fastest smoke run.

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
    [int]    $PixelTolerance = 8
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
                if (-not ($pair.ContainsKey('d3d12') -and $pair.ContainsKey('vulkan'))) {
                    continue   # one-backend-only demo: nothing to compare against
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
                $pixelRows += [pscustomobject]@{
                    Pair      = $name
                    BeyondTol = $beyondText
                    MaxDelta  = $deltaText
                    Result    = $(if ($compareExit -eq 0) { 'PASS' } else { 'FAIL' })
                    Note      = $(if ($compareExit -eq 0) { '' } else { 'backends disagree' })
                }
            }
            if ($pixelRows.Count -eq 0) {
                Write-Host '    no pair with both d3d12 and vulkan build - pixel check skipped' -ForegroundColor Yellow
            }
        }
    }
}

# --- 5. Report --------------------------------------------------------------------
Write-Header 'Regression table'
if (-not $buildOk) {
    Write-Host 'Build step failed - no demo was executed.' -ForegroundColor Red
    exit 1
}
if ($results.Count -eq 0) {
    Write-Host 'No executable found: nothing was verified.' -ForegroundColor Red
    exit 1
}

$results | Format-Table -AutoSize | Out-String | Write-Host

$failed = @($results | Where-Object { $_.Result -ne 'PASS' })
$summary = '{0} target(s): {1} PASS, {2} FAIL' -f $results.Count, ($results.Count - $failed.Count), $failed.Count
Write-Host $summary
Write-Host "Per-target stdout/stderr: $logDir"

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

if ($failed.Count -eq 0 -and $pixelFailed.Count -eq 0) {
    Write-Host 'VERIFY OK' -ForegroundColor Green
    exit 0
}
$reasons = @()
if ($failed.Count -gt 0) { $reasons += (($failed | ForEach-Object { $_.Target }) -join ', ') }
if ($pixelFailed.Count -gt 0) { $reasons += (($pixelFailed | ForEach-Object { $_.Pair + ' (pixels)' }) -join ', ') }
Write-Host ('VERIFY FAILED: ' + ($reasons -join ' | ')) -ForegroundColor Red
exit 1
