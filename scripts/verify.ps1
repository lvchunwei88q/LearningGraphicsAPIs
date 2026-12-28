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

.EXAMPLE
    pwsh scripts/verify.ps1
    Clean rebuild, run all demos with --frames 120, print the table.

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
    [string[]] $Expect = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# --- Layout -----------------------------------------------------------------------
# Everything is derived from the script location so the gate works from any cwd.
$repoRoot  = Split-Path -Parent $PSScriptRoot
$buildDir  = Join-Path $repoRoot (Join-Path 'out' $Config)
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
    Write-Header "Build: build.bat clean ($Config)"
    $buildLog = Join-Path $env:TEMP ("verify-build-{0}.log" -f $PID)
    $buildArgs = @('/c', 'build.bat', 'clean')
    if ($Config -eq 'release') { $buildArgs += 'release' }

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
            $proc = Start-Process -FilePath $exe.FullName -ArgumentList '--frames', $Frames `
                -WorkingDirectory $exe.DirectoryName -PassThru -NoNewWindow `
                -RedirectStandardOutput $stdout -RedirectStandardError $stderr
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
if ($failed.Count -eq 0) {
    Write-Host 'VERIFY OK' -ForegroundColor Green
    exit 0
}
Write-Host ('VERIFY FAILED: ' + (($failed | ForEach-Object { $_.Target }) -join ', ')) -ForegroundColor Red
exit 1
