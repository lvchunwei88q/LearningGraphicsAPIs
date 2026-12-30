<#
.SYNOPSIS
    Release-time CI health check: repository discipline and documentation consistency
    in one command, with one PASS/WARN/FAIL line per check and an exit code.

.DESCRIPTION
    This script automates the repository-level checks that must hold before a release.
    It is read-only: nothing is checked out, staged, committed or modified. Every branch
    under test is read straight from git (ls-tree + show), so the result does not depend
    on which branch or worktree the caller happens to have checked out. The single
    exception is the opt-in -WithRelease check, which runs a Release build and writes
    only under the gitignored out/cirelease/release directory.

    Checks (one result line each):
      1. git.tracked       - the branch tracks no VirtualTeam.exe and nothing under vt-agent/ or .vt-agent/.
      2. git.index         - `git ls-files` in this worktree has no such entries either
                             (catches files that were force-added but not committed yet).
      3. git.ignore-block  - the worktree's root .gitignore still carries the block marked
                             with the VirtualTeam marker and containing /.vt-agent/ (0.19+ layout)
                             or the legacy /VirtualTeam.exe + /vt-agent/ pair, and git really
                             ignores the listed paths.
      4. build.hygiene     - build.bat and scripts/*.ps1 are ASCII-only (0 bytes > 127);
                             full-width CJK punctuation under scripts/ is reported as WARN.
      5. docs.links        - every relative Markdown link in docs/*.md resolves to an
                             existing file in the same branch tree.
      6. docs.demos        - the demo list in docs/learning-path.md, the source/<demo>/
                             rows of README.md and the directories under source/ agree.
                             Only demos marked done can FAIL; new demos being worked on
                             (shadow_map, gpu_timing, ...) or still planned are reported
                             as WARN until the docs catch up, so adding a demo never
                             produces a false FAIL.
      7. docs.gate         - README.md, docs/learning-path.md and docs/verification.md
                             quote the canonical gate summary
                             `VERIFY OK, N target(s) N PASS, N pair(s) N PASS,
                              N functional check(s) N PASS` and all quote the same
                             numbers. WARN only (numbers cross documents are allowed to
                             lag while a task is in flight).
      8. docs.gate.pages   - every other docs/*.md page (demo pages, audit notes) that
                             quotes a canonical `VERIFY OK, ...` summary must quote the
                             same numbers as docs/verification.md, the baseline source.
                             Pages should point to verification.md for the current
                             baseline and keep old readings as dated snapshots without
                             the canonical wording; any disagreement is WARN (a stale
                             historical snapshot is surfaced but does not fail the run).
      9. branch.consistency (only with -Branch both) - master and zh track the same files
                             (any difference is listed) and every shared non-doc file is
                             identical after comments and string literals are stripped.
                             Markdown docs are allowed to differ (English vs Chinese).
     10. release.build      (only with -WithRelease) - build.bat has a Release preset but
                             the regression gate has never been run on it. Runs
                             `build.bat clean release cirelease` in this worktree (output
                             under out/cirelease/release, never the shared out/release),
                             then requires exit 0, the "Build OK" banner, a non-empty
                             bin\*.exe set, every exe touched by this build, and prints the
                             d3d12 / vulkan executable counts and the elapsed time. This is
                             the only step that writes to disk (everything stays under the
                             gitignored out/); it takes minutes, so it is opt-in and every
                             other check stays read-only.

    Exit code: 0 when no check FAILED (WARN does not fail the run), 1 when any check FAILED.

.PARAMETER Branch
    Which branch tree to check: master (default), zh, or both.
    master resolves to origin/master when present (fallback: local master);
    zh resolves to origin/zh when present (fallback: local zh).
    With both, the extra branch.consistency check compares master against zh.

.PARAMETER WithRelease
    Also run check 10: a clean Release build through build.bat (out/cirelease/release)
    of the current worktree sources. Skipped by default because a clean build takes
    minutes; the published checks above remain read-only either way.

.EXAMPLE
    pwsh -NoLogo -File scripts/ci-check.ps1
    Check the published master tree.

.EXAMPLE
    pwsh -NoLogo -File scripts/ci-check.ps1 -Branch both
    Check master and zh and verify that the two branches only differ in comments,
    string literals and docs.
#>
[CmdletBinding()]
param(
    [ValidateSet('master', 'zh', 'both')]
    [string] $Branch = 'master',
    [switch] $WithRelease
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# Everything is relative to the script location, so the check works from any cwd.
$repoRoot = Split-Path -Parent $PSScriptRoot
if (-not (Test-Path -LiteralPath (Join-Path $repoRoot '.git'))) {
    Write-Host "Not inside a git worktree: $repoRoot" -ForegroundColor Red
    exit 1
}

# ---------------------------------------------------------------------------------
# Result collection and reporting
# ---------------------------------------------------------------------------------
$script:results = New-Object System.Collections.Generic.List[object]

function Add-Result {
    param(
        [ValidateSet('PASS', 'WARN', 'FAIL')][string] $Level,
        [string] $Name,
        [string] $Message
    )
    $script:results.Add([pscustomobject]@{ Level = $Level; Name = $Name; Message = $Message })
}

# ---------------------------------------------------------------------------------
# Git helpers: read-only access to branch trees (no checkout, no worktree changes)
# ---------------------------------------------------------------------------------
$script:treeFilesCache = @{}
$script:treeBlobsCache = @{}
$script:blobTextCache  = @{}

# Run git in the repository root and return its stdout as an array of lines,
# or $null when git exits non-zero. stderr is discarded: callers only care about
# success and the stdout payload.
function Invoke-GitLines {
    param([string[]] $GitArgs)
    $output = & git -C $repoRoot @GitArgs 2>$null
    if ($LASTEXITCODE -ne 0) { return $null }
    return ,@($output)
}

# master -> origin/master (published mainline) with local master as fallback;
# zh -> origin/zh with local zh as fallback. This matters because a release check
# must look at what has been pushed, not at a teammate's stale local branch.
function Resolve-BranchRef {
    param([ValidateSet('master', 'zh')][string] $Name)
    $candidates = if ($Name -eq 'master') { @('origin/master', 'master') } else { @('origin/zh', 'zh') }
    foreach ($candidate in $candidates) {
        $probe = Invoke-GitLines @('rev-parse', '--verify', '--quiet', "$candidate^{commit}")
        if ($null -ne $probe) { return $candidate }
    }
    return $null
}

# All tracked file paths of a ref, e.g. 'docs/learning-path.md' (forward slashes).
function Get-TreeFiles {
    param([string] $Ref)
    if (-not $script:treeFilesCache.ContainsKey($Ref)) {
        $lines = Invoke-GitLines @('ls-tree', '-r', '--name-only', '--full-tree', $Ref)
        $script:treeFilesCache[$Ref] = @($lines | Where-Object { $_ -ne $null -and $_ -ne '' })
    }
    return $script:treeFilesCache[$Ref]
}

# Path -> blob hash for every file of a ref. Used for byte-exact comparison of
# files that have no comment/string syntax worth stripping (ThirdParty, JSON, ...).
function Get-TreeBlobs {
    param([string] $Ref)
    if (-not $script:treeBlobsCache.ContainsKey($Ref)) {
        $map = @{}
        $lines = Invoke-GitLines @('ls-tree', '-r', '--full-tree', $Ref)
        foreach ($line in $lines) {
            if ($line -match '^\d+ blob ([0-9a-f]+)\t(.+)$') { $map[$Matches[2]] = $Matches[1] }
        }
        $script:treeBlobsCache[$Ref] = $map
    }
    return $script:treeBlobsCache[$Ref]
}

# Full text of ref:path as one string with LF line endings (git blobs keep their
# own line endings; joining with LF is enough because every comparison normalizes
# whitespace). Returns $null when the path does not exist in the ref.
function Get-RefFileText {
    param([string] $Ref, [string] $Path)
    $key = "${Ref}:${Path}"
    if (-not $script:blobTextCache.ContainsKey($key)) {
        $lines = Invoke-GitLines @('show', $key)
        $text = if ($null -eq $lines) { $null } else { $lines -join "`n" }
        $script:blobTextCache[$key] = $text
    }
    return $script:blobTextCache[$key]
}

# ---------------------------------------------------------------------------------
# Shared text helpers
# ---------------------------------------------------------------------------------

# Number of UTF-8 bytes above 127 in a string. Zero means the file is ASCII-only.
function Get-NonAsciiByteCount {
    param([string] $Text)
    $bytes = [System.Text.Encoding]::UTF8.GetBytes($Text)
    $count = 0
    foreach ($b in $bytes) { if ($b -gt 127) { $count++ } }
    return $count
}

# Strip comments and string/char literals from source-like text, then collapse
# all whitespace runs to a single space. Two branches that differ only in comment
# or string wording produce the same normalized text; any real code difference
# survives. Kind 'clike' handles // and /* */ (C++, HLSL); 'hash' handles # to
# end of line (PowerShell, CMake, .gitignore).
function Remove-CodeNoise {
    param([string] $Text, [ValidateSet('clike', 'hash')][string] $Kind)
    $sb = New-Object System.Text.StringBuilder($Text.Length)
    $n = $Text.Length
    $i = 0
    $NL = [char]10
    $CR = [char]13
    if ($Kind -eq 'clike') {
        while ($i -lt $n) {
            $c = $Text[$i]
            $d = if ($i + 1 -lt $n) { $Text[$i + 1] } else { [char]0 }
            if ($c -eq '/' -and $d -eq '/') {
                # Line comment: skip to the end of the line.
                $i += 2
                while ($i -lt $n -and $Text[$i] -ne $NL -and $Text[$i] -ne $CR) { $i++ }
                [void]$sb.Append(' ')
                continue
            }
            if ($c -eq '/' -and $d -eq '*') {
                # Block comment: skip to the closing */ (or to EOF if unterminated).
                $i += 2
                while ($i + 1 -lt $n -and -not ($Text[$i] -eq '*' -and $Text[$i + 1] -eq '/')) { $i++ }
                $i = [Math]::Min($n, $i + 2)
                [void]$sb.Append(' ')
                continue
            }
            if ($c -eq '"' -or $c -eq "'") {
                # String or character literal: skip it honouring backslash escapes.
                $quote = $c
                $i++
                while ($i -lt $n) {
                    if ($Text[$i] -eq '\') { $i += 2; continue }
                    if ($Text[$i] -eq $quote) { $i++; break }
                    $i++
                }
                [void]$sb.Append(' ')
                continue
            }
            [void]$sb.Append($c)
            $i++
        }
    } else {
        while ($i -lt $n) {
            $c = $Text[$i]
            if ($c -eq '#') {
                while ($i -lt $n -and $Text[$i] -ne $NL -and $Text[$i] -ne $CR) { $i++ }
                [void]$sb.Append(' ')
                continue
            }
            if ($c -eq '"' -or $c -eq "'") {
                # PowerShell/batch quoting: backtick escape inside double quotes,
                # doubled quote as an escaped quote in both styles.
                $quote = $c
                $i++
                while ($i -lt $n) {
                    if ($quote -eq '"' -and $Text[$i] -eq '`' -and $i + 1 -lt $n) { $i += 2; continue }
                    if ($Text[$i] -eq $quote) {
                        if ($i + 1 -lt $n -and $Text[$i + 1] -eq $quote) { $i += 2; continue }
                        $i++
                        break
                    }
                    $i++
                }
                [void]$sb.Append(' ')
                continue
            }
            [void]$sb.Append($c)
            $i++
        }
    }
    $flat = [regex]::Replace($sb.ToString(), '\s+', ' ')
    return $flat.Trim()
}

# One-line description of where two normalized texts first differ, for FAIL reasons.
function Get-FirstDiff {
    param([string] $Left, [string] $Right, [string] $LeftName, [string] $RightName)
    $n = [Math]::Min($Left.Length, $Right.Length)
    $i = 0
    while ($i -lt $n -and $Left[$i] -ceq $Right[$i]) { $i++ }
    $start = [Math]::Max(0, $i - 24)
    $takeL = [Math]::Min(56, $Left.Length - $start)
    $takeR = [Math]::Min(56, $Right.Length - $start)
    $ctxL = if ($takeL -gt 0) { $Left.Substring($start, $takeL) } else { '' }
    $ctxR = if ($takeR -gt 0) { $Right.Substring($start, $takeR) } else { '' }
    return ("first diff at char {0}: {1}='{2}' vs {3}='{4}'" -f $i, $LeftName, $ctxL, $RightName, $ctxR)
}

# ---------------------------------------------------------------------------------
# 1./2./3. Git discipline
# ---------------------------------------------------------------------------------

# The branch tree must not track the tool files: VirtualTeam.exe or anything in vt-agent/.
function Test-GitTracked {
    param([string] $Scope, [string] $Ref)
    $files = Get-TreeFiles $Ref
    $bad = @($files | Where-Object { $_ -eq 'VirtualTeam.exe' -or $_ -eq 'vt-agent' -or $_ -like 'vt-agent/*' -or $_ -eq '.vt-agent' -or $_ -like '.vt-agent/*' })
    if ($bad.Count -eq 0) {
        Add-Result 'PASS' "git.tracked[$Scope]" ("{0} tracked files in {1}; no VirtualTeam.exe and no vt-agent/ or .vt-agent/ entry" -f $files.Count, $Ref)
    } else {
        Add-Result 'FAIL' "git.tracked[$Scope]" ("{0} tracks tool file(s) that must never be committed: {1}" -f $Ref, ($bad -join ', '))
    }
}

# Literal `git ls-files` check on this worktree's index: catches files that were
# staged (even with git add -f) before they reach a commit.
function Test-GitIndex {
    $entries = Invoke-GitLines @('ls-files')
    if ($null -eq $entries) {
        Add-Result 'FAIL' 'git.index[worktree]' 'git ls-files failed'
        return
    }
    $bad = @($entries | Where-Object { $_ -eq 'VirtualTeam.exe' -or $_ -eq 'vt-agent' -or $_ -like 'vt-agent/*' -or $_ -eq '.vt-agent' -or $_ -like '.vt-agent/*' })
    if ($bad.Count -eq 0) {
        Add-Result 'PASS' 'git.index[worktree]' ("git ls-files ({0} entries): no VirtualTeam.exe / vt-agent/ or .vt-agent/ entry in the index" -f $entries.Count)
    } else {
        Add-Result 'FAIL' 'git.index[worktree]' ("the index tracks tool file(s): {0}" -f ($bad -join ', '))
    }
}

# The root .gitignore must keep the block the VirtualTeam launcher maintains.
# Current launcher (0.19+): start line ">>> VirtualTeam runtime files ... >>>" with
# "/.vt-agent/" inside. Legacy layout: marker with the Chinese words for "runtime
# files" and "/VirtualTeam.exe" + "/vt-agent/" inside. Both are accepted.
function Test-GitignoreBlock {
    $path = Join-Path $repoRoot '.gitignore'
    if (-not (Test-Path -LiteralPath $path)) {
        Add-Result 'FAIL' 'git.ignore-block[worktree]' '.gitignore does not exist at the repository root'
        return
    }
    $lines = @(Get-Content -LiteralPath $path -Encoding UTF8)
    # Two marker spellings exist: up to 0.18 the start line carried the Chinese words
    # for "runtime files", from 0.19 it reads
    # ">>> VirtualTeam runtime files (software itself, do not commit) >>>".
    # Accept any ">>> VirtualTeam" start line closed by "<<< VirtualTeam".
    $start = -1
    $end = -1
    for ($i = 0; $i -lt $lines.Count; $i++) {
        if ($start -lt 0 -and $lines[$i].Contains('>>> VirtualTeam')) { $start = $i }
        elseif ($start -ge 0 -and $lines[$i].Contains('<<< VirtualTeam')) { $end = $i; break }
    }
    if ($start -lt 0 -or $end -lt 0) {
        Add-Result 'FAIL' 'git.ignore-block[worktree]' '.gitignore has no VirtualTeam block: need a ">>> VirtualTeam ..." start line and a "<<< VirtualTeam" end line'
        return
    }
    $block = @($lines[($start + 1)..($end - 1)] | ForEach-Object { $_.Trim() })
    # 0.19 moved the software into .vt-agent/ and ignores only that folder; earlier
    # versions ignored /VirtualTeam.exe and /vt-agent/. Either layout is accepted.
    $current = $block -contains '/.vt-agent/'
    $legacy = ($block -contains '/VirtualTeam.exe') -and ($block -contains '/vt-agent/')
    if (-not ($current -or $legacy)) {
        Add-Result 'FAIL' 'git.ignore-block[worktree]' ("VirtualTeam block at .gitignore lines {0}-{1} must contain '/.vt-agent/' (or the legacy '/VirtualTeam.exe' + '/vt-agent/' pair)" -f ($start + 1), ($end + 1))
        return
    }
    $probes = if ($current) { @('.vt-agent/runtime.json') } else { @('VirtualTeam.exe', 'vt-agent/vt.js') }
    # The block only helps if git actually applies it to the tool paths.
    $notIgnored = @()
    foreach ($probe in $probes) {
        & git -C $repoRoot check-ignore -q -- $probe 2>$null
        if ($LASTEXITCODE -ne 0) { $notIgnored += $probe }
    }
    if ($notIgnored.Count -gt 0) {
        Add-Result 'FAIL' 'git.ignore-block[worktree]' ("VirtualTeam block exists at .gitignore lines {0}-{1} but git does not ignore: {2}" -f ($start + 1), ($end + 1), ($notIgnored -join ', '))
    } else {
        $layout = if ($current) { '/.vt-agent/' } else { '/VirtualTeam.exe and /vt-agent/' }
        Add-Result 'PASS' 'git.ignore-block[worktree]' ("VirtualTeam block at .gitignore lines {0}-{1} has {2} and git ignores it" -f ($start + 1), ($end + 1), $layout)
    }
}

# ---------------------------------------------------------------------------------
# 4. Script hygiene: ASCII-only build/CI scripts, no full-width punctuation in scripts/
# ---------------------------------------------------------------------------------
function Test-BuildHygiene {
    param([string] $Scope, [string] $Ref)
    $files = Get-TreeFiles $Ref

    # Required ASCII-only set: build.bat plus every PowerShell/batch script under scripts/.
    $asciiTargets = @($files | Where-Object {
        $_ -eq 'build.bat' -or ($_ -like 'scripts/*' -and $_ -match '\.(ps1|psm1|bat|cmd)$')
    } | Sort-Object)

    $tooBig = @()
    foreach ($path in $asciiTargets) {
        $text = Get-RefFileText $Ref $path
        if ($null -eq $text) { continue }
        $bytes = Get-NonAsciiByteCount $text
        if ($bytes -gt 0) { $tooBig += ("{0} ({1} non-ASCII bytes)" -f $path, $bytes) }
    }

    # Optional: full-width CJK punctuation anywhere under scripts/ (all text files).
    $cjkPunct = @()
    $punctChars = @(0xFF0C, 0xFF1B, 0xFF1A, 0xFF01, 0xFF1F, 0xFF08, 0xFF09, 0x3001, 0x3002,
                    0x201C, 0x201D, 0x2018, 0x2019, 0x3010, 0x3011, 0x300A, 0x300B, 0x2014, 0x2026, 0xFF0E)
    $punctPattern = '[' + ((($punctChars | ForEach-Object { [char]$_ }) -join '') + ']')
    foreach ($path in @($files | Where-Object { $_ -like 'scripts/*' } | Sort-Object)) {
        if ($path -match '\.(exe|dll|lib|obj|pdb|png|ppm|jpg)$') { continue }
        $text = Get-RefFileText $Ref $path
        if ($null -eq $text) { continue }
        if ([regex]::IsMatch($text, $punctPattern)) { $cjkPunct += $path }
    }

    $warnings = @()
    if ($cjkPunct.Count -gt 0) { $warnings += ("full-width punctuation found in: {0}" -f ($cjkPunct -join ', ')) }
    if ($tooBig.Count -gt 0) {
        $msg = ("must be ASCII-only (>127 bytes = 0) but found: {0}" -f ($tooBig -join ', '))
        if ($warnings.Count -gt 0) { $msg += '; ' + ($warnings -join '; ') }
        Add-Result 'FAIL' "build.hygiene[$Scope]" $msg
        return
    }
    $ok = ("{0} file(s) checked ASCII-only ({1}); 0 bytes > 127" -f $asciiTargets.Count, ($asciiTargets -join ', '))
    if ($warnings.Count -gt 0) {
        Add-Result 'WARN' "build.hygiene[$Scope]" ($ok + '; WARN: ' + ($warnings -join '; '))
    } else {
        Add-Result 'PASS' "build.hygiene[$Scope]" ($ok + '; no full-width punctuation under scripts/')
    }
}

# ---------------------------------------------------------------------------------
# 5. Documentation health: every relative Markdown link in docs/*.md resolves
# ---------------------------------------------------------------------------------

# Normalize 'dir' + 'relative/target' into a repository-relative path (forward slashes).
# Returns '' for the repository root itself.
function Resolve-RelativePath {
    param([string] $BaseDir, [string] $Target)
    $combined = if ($BaseDir) { "$BaseDir/$Target" } else { $Target }
    $stack = New-Object System.Collections.Generic.List[string]
    foreach ($part in ($combined -replace '\\', '/' -split '/')) {
        if ($part -eq '' -or $part -eq '.') { continue }
        if ($part -eq '..') {
            if ($stack.Count -gt 0) { $stack.RemoveAt($stack.Count - 1) }
            continue
        }
        $stack.Add($part)
    }
    return ($stack -join '/')
}

# Remove fenced code blocks and inline code spans so example text like
# `[x](y)` in a code sample is not mistaken for a real link.
function Get-MarkdownProse {
    param([string] $Text)
    $noFences = [regex]::Replace($Text, '(?ms)^[ \t]*```.*?^[ \t]*```[ \t]*$', '')
    return [regex]::Replace($noFences, '`[^`\n]*`', '')
}

function Test-DocsLinks {
    param([string] $Scope, [string] $Ref)
    $files = Get-TreeFiles $Ref
    # Existing paths: every file plus every ancestor directory of a file.
    $existing = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::Ordinal)
    foreach ($f in $files) {
        [void]$existing.Add($f)
        $p = $f
        while ($p.Contains('/')) {
            $p = $p.Substring(0, $p.LastIndexOf('/'))
            [void]$existing.Add($p)
        }
    }

    $docs = @($files | Where-Object { $_ -match '^docs/.+\.md$' } | Sort-Object)
    $linkCount = 0
    $missing = @()
    foreach ($doc in $docs) {
        $text = Get-RefFileText $Ref $doc
        if ($null -eq $text) { continue }
        $prose = Get-MarkdownProse $text
        $baseDir = if ($doc.Contains('/')) { $doc.Substring(0, $doc.LastIndexOf('/')) } else { '' }
        foreach ($m in [regex]::Matches($prose, '!?\[[^\]]*\]\(([^)]+)\)')) {
            $raw = $m.Groups[1].Value.Trim()
            # Drop an optional link title ("path \"title\"") and angle brackets.
            $raw = ($raw -replace '^<', '' -replace '>$', '')
            if ($raw -match '\s') { $raw = ($raw -split '\s+')[0] }
            # Pure external links, mail links and same-page anchors do not need a file.
            if ($raw -eq '' -or $raw -match '^(https?:|mailto:|ftp:|data:|//|#)') { continue }
            # A fragment (#section) is not part of the file path.
            $target = ($raw -split '#', 2)[0]
            if ($target -eq '') { continue }
            $linkCount++
            $resolved = Resolve-RelativePath $baseDir $target
            if ($resolved -ne '' -and -not $existing.Contains($resolved)) {
                $missing += ("{0} -> {1}" -f $doc, $raw)
            }
        }
    }
    if ($missing.Count -eq 0) {
        Add-Result 'PASS' "docs.links[$Scope]" ("{0} relative link(s) in {1} docs/*.md all resolve to existing files" -f $linkCount, $docs.Count)
    } else {
        Add-Result 'FAIL' "docs.links[$Scope]" ("{0} broken relative link(s): {1}" -f $missing.Count, ($missing -join '; '))
    }
}

# ---------------------------------------------------------------------------------
# 6. Documentation health: demo list agreement
#    source/ directories == README.md source/<demo>/ rows == docs/learning-path.md
#    status board entries.
#
#    Judging rule (deliberately tolerant of in-flight work):
#      - A demo marked `done` in the status board MUST have a source/<demo>/ directory
#        and a `source/<demo>/` row in README.md, otherwise FAIL.
#      - Anything else (planned rows such as shadow_map / gpu_timing, new source/
#        directories before the docs update lands, a README row for a demo that is
#        not done yet) is only WARN: adding a demo must never fail the gate.
# ---------------------------------------------------------------------------------
function Test-DocsDemos {
    param([string] $Scope, [string] $Ref)
    $files = Get-TreeFiles $Ref

    # Directory names under source/ except the shared 'common' scaffolding.
    $sourceDirs = @($files | ForEach-Object {
        if ($_ -match '^source/([a-z0-9_]+)/') { $Matches[1] }
    } | Where-Object { $_ -ne 'common' } | Sort-Object -Unique)

    $readmeText = Get-RefFileText $Ref 'README.md'
    $lpText = Get-RefFileText $Ref 'docs/learning-path.md'
    if ($null -eq $readmeText -or $null -eq $lpText) {
        Add-Result 'FAIL' "docs.demos[$Scope]" 'README.md or docs/learning-path.md is missing from the branch'
        return
    }

    # README rows: "| `source/<demo>/` | ..." (source/common/... excluded).
    $readmeDemos = New-Object System.Collections.Generic.List[string]
    foreach ($line in ($readmeText -split "`n")) {
        if ($line -match '^\|\s*`source/([a-z0-9_]+)/`') {
            $name = $Matches[1]
            if ($name -ne 'common' -and -not $readmeDemos.Contains($name)) { $readmeDemos.Add($name) }
        }
    }

    # Status board rows are the only 5-column rows shaped like
    # "| `demo` | ... | `d3d12_demo` | `vulkan_demo` | done |" (status text is one of
    # done / in progress / planned; anything after it, e.g. a note, is ignored).
    $board = [ordered]@{}
    foreach ($line in ($lpText -split "`n")) {
        if ($line -match '^\|\s*`([a-z0-9_]+)`[^|]*\|[^|]*\|\s*`d3d12_[a-z0-9_]+`\s*\|\s*`vulkan_[a-z0-9_]+`\s*\|\s*(done|in progress|planned)\b') {
            $board[$Matches[1]] = $Matches[2]
        }
    }

    $doneDemos  = @($board.Keys | Where-Object { $board[$_] -eq 'done' })
    $otherDemos = @($board.Keys | Where-Object { $board[$_] -ne 'done' })

    $fails = @()
    $warns = @()

    # Hard failures: only for demos the status board already calls done.
    foreach ($demo in $doneDemos) {
        if ($sourceDirs -notcontains $demo) { $fails += "done demo '$demo' has no source/$demo/ directory" }
        if ($readmeDemos -notcontains $demo) { $fails += "done demo '$demo' is missing from the README.md demo table" }
    }

    # README rows pointing at a source/ directory that does not exist.
    foreach ($demo in $readmeDemos) {
        if ($sourceDirs -notcontains $demo) {
            if ($board.Contains($demo) -and $board[$demo] -ne 'done') {
                $warns += "README lists source/$demo/ but the directory is not there yet (status: $($board[$demo]))"
            } elseif (-not $board.Contains($demo)) {
                $warns += "README lists source/$demo/ which does not exist and has no status-board row"
            } else {
                $fails += "README lists source/$demo/ but the directory does not exist"
            }
        }
    }

    # source/ directories not yet reflected in the docs: in-flight new demos -> WARN.
    foreach ($demo in $sourceDirs) {
        if (-not $board.Contains($demo)) { $warns += "source/$demo/ exists but is not on the learning-path status board yet" }
        elseif ($board[$demo] -ne 'done') { $warns += "source/$demo/ exists while the status board still says '$($board[$demo])'" }
    }

    # Status board entries without a source directory: planned/in-progress only -> WARN.
    foreach ($demo in $otherDemos) {
        if ($sourceDirs -notcontains $demo) { $warns += "status board lists '$demo' as $($board[$demo]) with no source/$demo/ directory yet" }
    }

    # Demos present in README/status board with non-done status are informational.
    foreach ($demo in @($readmeDemos | Where-Object { $board.Contains($_) -and $board[$_] -ne 'done' })) {
        $warns += "README lists source/$demo/ while the status board says '$($board[$demo])'"
    }

    # Order: README table order vs status board order (only among shared demos).
    $readmeOrder = @($readmeDemos | Where-Object { $board.Contains($_) })
    $boardOrder  = @($board.Keys | Where-Object { $readmeDemos.Contains($_) })
    if (($readmeOrder -join ',') -ne ($boardOrder -join ',')) {
        $warns += ("order differs: README=({0}) learning-path=({1})" -f ($readmeOrder -join ', '), ($boardOrder -join ', '))
    }

    $counts = ("source=({0}); README=({1}); status board: {2} done, {3} other ({4})" -f `
        ($sourceDirs -join ', '), ($readmeDemos -join ', '), $doneDemos.Count, $otherDemos.Count,
        (($otherDemos | ForEach-Object { "$_=$($board[$_])" }) -join ', '))

    if ($fails.Count -gt 0) {
        $msg = "FAIL: " + ($fails -join '; ')
        if ($warns.Count -gt 0) { $msg += " | WARN: " + ($warns -join '; ') }
        $msg += " | counts: $counts"
        Add-Result 'FAIL' "docs.demos[$Scope]" $msg
    } elseif ($warns.Count -gt 0) {
        Add-Result 'WARN' "docs.demos[$Scope]" ("all {0} done demo(s) agree across source/, README.md and learning-path; WARN: {1} | counts: {2}" -f $doneDemos.Count, ($warns -join '; '), $counts)
    } else {
        Add-Result 'PASS' "docs.demos[$Scope]" ("{0} done demo(s) agree across source/, README.md and learning-path; counts: {1}" -f $doneDemos.Count, $counts)
    }
}

# ---------------------------------------------------------------------------------
# 7. Gate wording: README.md / docs/learning-path.md / docs/verification.md must
#    quote the canonical VERIFY OK summary and agree on its numbers (WARN level).
# ---------------------------------------------------------------------------------
function Test-DocsGate {
    param([string] $Scope, [string] $Ref)
    $canonical = 'VERIFY OK,\s*(\d+)\s+target\(s\)\s+(\d+)\s+PASS,\s*(\d+)\s+pair\(s\)\s+(\d+)\s+PASS,\s*(\d+)\s+functional check\(s\)\s+(\d+)\s+PASS'
    $targets = @('README.md', 'docs/learning-path.md', 'docs/verification.md')

    $tuples = [ordered]@{}
    $warns = @()
    foreach ($file in $targets) {
        $text = Get-RefFileText $Ref $file
        if ($null -eq $text) { $warns += "$file is missing"; continue }
        $found = @([regex]::Matches($text, $canonical))
        $mentions = [regex]::Matches($text, 'VERIFY OK').Count
        if ($found.Count -eq 0) {
            $warns += "$file has no canonical 'VERIFY OK, N target(s) ...' summary"
            continue
        }
        if ($mentions -gt $found.Count) {
            $warns += "$file mentions VERIFY OK $mentions time(s) but only $($found.Count) match the canonical format"
        }
        $distinct = @()
        foreach ($m in $found) {
            $summary = "VERIFY OK, $($m.Groups[1].Value) target(s) $($m.Groups[2].Value) PASS, $($m.Groups[3].Value) pair(s) $($m.Groups[4].Value) PASS, $($m.Groups[5].Value) functional check(s) $($m.Groups[6].Value) PASS"
            if ($distinct -notcontains $summary) { $distinct += $summary }
            # PASS count must not exceed its total.
            if ([int]$m.Groups[2].Value -gt [int]$m.Groups[1].Value) { $warns += "$file says more targets PASS than exist ($summary)" }
            if ([int]$m.Groups[4].Value -gt [int]$m.Groups[3].Value) { $warns += "$file says more pairs PASS than exist ($summary)" }
            if ([int]$m.Groups[6].Value -gt [int]$m.Groups[5].Value) { $warns += "$file says more functional checks PASS than exist ($summary)" }
        }
        if ($distinct.Count -gt 1) { $warns += "$file quotes $($distinct.Count) different gate summaries" }
        $tuples[$file] = $distinct[0]
    }

    $distinctAll = @($tuples.Values | Sort-Object -Unique)
    if ($distinctAll.Count -gt 1) {
        $detail = @($tuples.Keys | ForEach-Object { "$_='$($tuples[$_])'" }) -join '; '
        $warns += "documents disagree: $detail"
        $tuples = [ordered]@{}
    }

    if ($warns.Count -eq 0 -and $distinctAll.Count -eq 1) {
        Add-Result 'PASS' "docs.gate[$Scope]" ("README.md, docs/learning-path.md and docs/verification.md all quote: {0}" -f $distinctAll[0])
    } else {
        $agreed = if ($distinctAll.Count -eq 1) { "all present copies agree on '$($distinctAll[0])'" } else { 'no single agreed summary' }
        Add-Result 'WARN' "docs.gate[$Scope]" ("{0}; WARN: {1}" -f $agreed, ($warns -join '; '))
    }
}

# ---------------------------------------------------------------------------------
# 8. Gate wording on the other docs pages: any canonical VERIFY OK summary quoted
#    outside the three files above (demo pages, audit notes, ...) must carry the
#    same numbers as docs/verification.md (the baseline source). WARN level, like
#    docs.gate: a stale snapshot left in a page is reported but never blocks a run.
# ---------------------------------------------------------------------------------
function Test-DocsGatePages {
    param([string] $Scope, [string] $Ref)
    $canonical = 'VERIFY OK,\s*(\d+)\s+target\(s\)\s+(\d+)\s+PASS,\s*(\d+)\s+pair\(s\)\s+(\d+)\s+PASS,\s*(\d+)\s+functional check\(s\)\s+(\d+)\s+PASS'
    $gateFiles = @('README.md', 'docs/learning-path.md', 'docs/verification.md')

    # The current baseline is whatever docs/verification.md quotes.
    $baseline = $null
    $verText = Get-RefFileText $Ref 'docs/verification.md'
    if ($null -ne $verText) {
        $verSummaries = @([regex]::Matches($verText, $canonical) | ForEach-Object { $_.Value } | Sort-Object -Unique)
        if ($verSummaries.Count -eq 1) { $baseline = $verSummaries[0] }
    }
    if ($null -eq $baseline) {
        Add-Result 'WARN' "docs.gate.pages[$Scope]" 'cannot determine the canonical baseline from docs/verification.md (missing, or not exactly one canonical VERIFY OK summary); page wording not checked'
        return
    }

    $files = @(Get-TreeFiles $Ref | Where-Object { $_ -match '^docs/[^/]+\.md$' -and $gateFiles -notcontains $_ } | Sort-Object)
    $pagesChecked = 0
    $quotedOk = @()
    $stale = @()
    foreach ($file in $files) {
        $text = Get-RefFileText $Ref $file
        if ($null -eq $text) { continue }
        $pagesChecked++
        foreach ($m in @([regex]::Matches($text, $canonical))) {
            $summary = $m.Value
            if ($summary -ceq $baseline) { $quotedOk += "$file"; continue }
            $lineNo = ([regex]::Matches($text.Substring(0, $m.Index), "`n")).Count + 1
            $stale += "$file`:$lineNo quotes '$summary'"
        }
    }
    if ($stale.Count -gt 0) {
        Add-Result 'WARN' "docs.gate.pages[$Scope]" ("{0} page quote(s) disagree with the current baseline '{1}': {2}" -f $stale.Count, $baseline, ($stale -join '; '))
        return
    }
    if ($quotedOk.Count -gt 0) {
        Add-Result 'PASS' "docs.gate.pages[$Scope]" ("{0} docs page(s) checked; {1} other page(s) quote the same baseline '{2}'" -f $pagesChecked, $quotedOk.Count, $baseline)
        return
    }
    Add-Result 'PASS' "docs.gate.pages[$Scope]" ("{0} docs page(s) checked; none quotes a canonical VERIFY OK summary (current baseline from docs/verification.md: '{1}')" -f $pagesChecked, $baseline)
}

# ---------------------------------------------------------------------------------
# 9. Branch consistency (master vs zh): same file set; shared non-doc files
#    identical after comments and string literals are stripped.
# ---------------------------------------------------------------------------------

# How a shared file is compared between the two branches:
#   doc    - Markdown documentation: language differs by design, not compared.
#   binary - no comment/string syntax we strip (ThirdParty, JSON, ...): byte-exact
#            via blob hash.
#   clike / hash - comments and string literals stripped, whitespace collapsed.
function Get-CompareKind {
    param([string] $Path)
    if ($Path -like 'ThirdParty/*') { return 'binary' }
    $ext = [System.IO.Path]::GetExtension($Path).ToLowerInvariant()
    if ($ext -eq '.md') { return 'doc' }
    if ($ext -in '.h', '.hpp', '.hh', '.hxx', '.c', '.cpp', '.cxx', '.cc', '.inl', '.hlsl', '.fx', '.cs') { return 'clike' }
    if ($ext -in '.ps1', '.psm1', '.psd1', '.bat', '.cmd', '.cmake') { return 'hash' }
    if ($Path -in 'CMakeLists.txt', '.gitignore', '.gitattributes') { return 'hash' }
    return 'binary'
}

function Test-BranchConsistency {
    param([string] $MasterRef, [string] $ZhRef)
    $mBlobs = Get-TreeBlobs $MasterRef
    $zBlobs = Get-TreeBlobs $ZhRef
    $mFiles = @($mBlobs.Keys | Sort-Object)
    $zFiles = @($zBlobs.Keys | Sort-Object)

    # File set difference: listed explicitly. Allowed by the branch policy (zh may
    # lag behind master while a follow-up translation lands), so WARN not FAIL.
    $onlyMaster = @($mFiles | Where-Object { -not $zBlobs.ContainsKey($_) })
    $onlyZh     = @($zFiles | Where-Object { -not $mBlobs.ContainsKey($_) })
    $setWarn = @()
    if ($onlyMaster.Count -gt 0) { $setWarn += ("only in {0}: {1}" -f $MasterRef, ($onlyMaster -join ', ')) }
    if ($onlyZh.Count -gt 0)     { $setWarn += ("only in {0}: {1}" -f $ZhRef, ($onlyZh -join ', ')) }

    # Content comparison on shared files.
    $common = @($mFiles | Where-Object { $zBlobs.ContainsKey($_) })
    $mismatch = @()
    $docsDiffer = 0
    $codeCompared = 0
    foreach ($path in $common) {
        $kind = Get-CompareKind $path
        if ($kind -eq 'doc') { continue }   # docs are allowed to differ (English vs Chinese)
        if ($kind -eq 'binary') {
            if ($mBlobs[$path] -ne $zBlobs[$path]) { $mismatch += "$path (byte hash differs)" }
            continue
        }
        $codeCompared++
        $mText = Get-RefFileText $MasterRef $path
        $zText = Get-RefFileText $ZhRef $path
        if ($null -eq $mText -or $null -eq $zText) { $mismatch += "$path (unreadable blob)"; continue }
        $mNorm = Remove-CodeNoise $mText $kind
        $zNorm = Remove-CodeNoise $zText $kind
        if ($mNorm -cne $zNorm) {
            $mismatch += ("{0} ({1})" -f $path, (Get-FirstDiff $mNorm $zNorm 'master' 'zh'))
        }
    }
    foreach ($path in $common) {
        if ((Get-CompareKind $path) -eq 'doc' -and $mBlobs[$path] -ne $zBlobs[$path]) { $docsDiffer++ }
    }

    $info = ("{0} vs {1}: {2} shared files ({3} code/text compared after stripping comments+strings, {4} markdown docs differ by design, {5} other byte-identical)" -f `
        $MasterRef, $ZhRef, $common.Count, $codeCompared, $docsDiffer, ($common.Count - $codeCompared - $docsDiffer))

    if ($mismatch.Count -gt 0) {
        Add-Result 'FAIL' 'branch.consistency' ("{0} file(s) differ in code after stripping comments/strings: {1} | {2}{3}" -f `
            $mismatch.Count, ($mismatch -join '; '), $info, $(if ($setWarn.Count -gt 0) { ' | file-set: ' + ($setWarn -join '; ') } else { '' }))
    } elseif ($setWarn.Count -gt 0) {
        Add-Result 'WARN' 'branch.consistency' ("shared files are consistent; file-set differs (allowed, listed): {0} | {1}" -f ($setWarn -join '; '), $info)
    } else {
        Add-Result 'PASS' 'branch.consistency' ("same {0} files and consistent content: {1}" -f $common.Count, $info)
    }
}

# ---------------------------------------------------------------------------------
# 10. Release build (opt-in, -WithRelease): the regression gate has only ever run on a
#     Debug build, so a Release-only break (NDEBUG paths, #ifdef _DEBUG helpers, a missing
#     symbol that only Release links, ...) would never show up. Runs
#     `build.bat clean release cirelease` in this worktree: the output lands in
#     out/cirelease/release, never in the shared out/release, and the clean step only
#     wipes that one directory. This is the single check that writes to disk; all of it
#     stays under the gitignored out/.
# ---------------------------------------------------------------------------------
function Test-ReleaseBuild {
    $tag = 'cirelease'
    $relDir = Join-Path $repoRoot ("out\{0}\release" -f $tag)
    $binDir = Join-Path $relDir 'bin'

    $headLines = Invoke-GitLines @('rev-parse', '--short', 'HEAD')
    $head = if ($null -ne $headLines -and $headLines.Count -gt 0) { "$($headLines[0])" } else { 'unknown' }

    $logPath = Join-Path $env:TEMP ("ci-check-release-{0}.log" -f $PID)
    Remove-Item -LiteralPath $logPath, ($logPath + '.err') -ErrorAction SilentlyContinue
    $buildArgs = @('/c', 'build.bat', 'clean', 'release', $tag)
    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    Push-Location $repoRoot
    try {
        & cmd.exe @buildArgs 1> $logPath 2> ($logPath + '.err')
        $exit = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    $timer.Stop()
    $secs = '{0:N1}s' -f $timer.Elapsed.TotalSeconds

    $logLines = if (Test-Path -LiteralPath $logPath) { @(Get-Content -LiteralPath $logPath) } else { @() }
    $banner = @($logLines | Where-Object { $_ -match '^Build OK' }).Count -gt 0
    $exes = if (Test-Path -LiteralPath $binDir) { @(Get-ChildItem -LiteralPath $binDir -Filter *.exe -File | Sort-Object Name) } else { @() }
    $names = @($exes | ForEach-Object { $_.BaseName })
    $d3dCount = @($names | Where-Object { $_ -like 'd3d12_*' }).Count
    $vkCount = @($names | Where-Object { $_ -like 'vulkan_*' }).Count
    $stale = @($exes | Where-Object { $_.Length -le 0 })

    $problems = @()
    if ($exit -ne 0) { $problems += "build.bat exit $exit" }
    if (-not $banner) { $problems += 'no "Build OK" banner in the build log' }
    if ($exes.Count -eq 0) { $problems += "no .exe under out/$tag/release/bin" }
    elseif ($stale.Count -gt 0) { $problems += ("{0} empty exe file(s)" -f $stale.Count) }

    $detail = ("HEAD {0} (worktree sources); build.bat clean release {1} in {2}; out/{1}/release/bin: {3} exe ({4} d3d12, {5} vulkan)" -f `
        $head, $tag, $secs, $exes.Count, $d3dCount, $vkCount)
    if ($problems.Count -gt 0) {
        $tail = @($logLines | Select-Object -Last 5) -join ' | '
        Add-Result 'FAIL' 'release.build' ("Release build FAILED: {0}; {1}; log tail: {2}" -f ($problems -join '; '), $detail, $tail)
    } else {
        Add-Result 'PASS' 'release.build' ("Release build OK: {0}" -f $detail)
    }
}

# ---------------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------------
$branchesToRun = if ($Branch -eq 'both') { @('master', 'zh') } else { @($Branch) }
$resolved = [ordered]@{}
foreach ($name in $branchesToRun) {
    $ref = Resolve-BranchRef $name
    if ($null -eq $ref) {
        Add-Result 'FAIL' "branch.ref[$name]" "cannot resolve branch '$name' (no origin/$name and no local $name)"
    } else {
        $resolved[$name] = $ref
    }
}

# Worktree-level checks (once): git index and the software-maintained .gitignore block.
Test-GitIndex
Test-GitignoreBlock

# Per-branch repository checks.
foreach ($name in $resolved.Keys) {
    $ref = $resolved[$name]
    Test-GitTracked  -Scope $name -Ref $ref
    Test-BuildHygiene -Scope $name -Ref $ref
    Test-DocsLinks   -Scope $name -Ref $ref
    Test-DocsDemos   -Scope $name -Ref $ref
    Test-DocsGate    -Scope $name -Ref $ref
    Test-DocsGatePages -Scope $name -Ref $ref
}

# Cross-branch consistency (only with -Branch both and both refs resolved).
if ($Branch -eq 'both' -and $resolved.Contains('master') -and $resolved.Contains('zh')) {
    Test-BranchConsistency -MasterRef $resolved['master'] -ZhRef $resolved['zh']
}

# Opt-in Release build check (the only step that writes to disk; output under out/cirelease/release).
if ($WithRelease) { Test-ReleaseBuild }

# ---------------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------------
Write-Host ''
Write-Host ('=' * 78)
Write-Host 'LearningGraphicsAPIs - CI check'
Write-Host ("root   : {0}" -f $repoRoot)
$branchDesc = @($resolved.Keys | ForEach-Object { "$_ -> $($resolved[$_])" }) -join ', '
Write-Host ("branch : {0}" -f $branchDesc)
Write-Host ('=' * 78)

foreach ($r in $script:results) {
    $line = '[{0}] {1} - {2}' -f $r.Level, $r.Name, $r.Message
    $color = switch ($r.Level) { 'PASS' { 'Green' } 'WARN' { 'Yellow' } default { 'Red' } }
    Write-Host $line -ForegroundColor $color
}
if (-not $WithRelease) {
    Write-Host 'Release build check: skipped (pass -WithRelease to run build.bat clean release cirelease)' -ForegroundColor DarkGray
}

$passCount = @($script:results | Where-Object { $_.Level -eq 'PASS' }).Count
$warnCount = @($script:results | Where-Object { $_.Level -eq 'WARN' }).Count
$failCount = @($script:results | Where-Object { $_.Level -eq 'FAIL' }).Count

Write-Host ('-' * 78)
Write-Host ("Summary: {0} PASS, {1} WARN, {2} FAIL" -f $passCount, $warnCount, $failCount)
if ($failCount -gt 0) {
    Write-Host 'CI CHECK FAILED' -ForegroundColor Red
    exit 1
}
Write-Host 'CI CHECK OK' -ForegroundColor Green
exit 0