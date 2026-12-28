<#
.SYNOPSIS
    Pixel-level comparison of two binary PPM (P6) images.

.DESCRIPTION
    Reads two P6 files, checks that they have the same size, and counts how many pixels
    differ at all and how many differ by more than -Tolerance on any channel. The verdict
    follows the rule used by scripts/verify.ps1: at least 100 - MaxDiffPct percent of the
    pixels must be within tolerance.

    Written for the regression gate: it must never need a human, printed numbers must be
    enough to reproduce the verdict, and the exit code is the result (0 = within rule).

.PARAMETER Reference
    First image, usually the D3D12 capture.

.PARAMETER Candidate
    Second image, usually the Vulkan capture.

.PARAMETER Tolerance
    Per-channel tolerance, 0..255. A pixel counts as "beyond tolerance" when any of its
    R/G/B channels differs by more than this value. Default 8.

.PARAMETER MaxDiffPct
    Share of pixels that may exceed the tolerance, in percent. Default 0.5, i.e. 99.5%
    of the pixels must match - the same rule the gate documents.

.EXAMPLE
    pwsh scripts/compare-ppm.ps1 -Reference out/debug/verify-pixels/d3d12_x.ppm -Candidate out/debug/verify-pixels/vulkan_x.ppm
    Print the numbers and exit 0 when the images match within the rule.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Reference,
    [Parameter(Mandatory)][string] $Candidate,
    [ValidateRange(0, 255)][int] $Tolerance = 8,
    [ValidateRange(0, 100)][double] $MaxDiffPct = 0.5
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# --- Header ----------------------------------------------------------------------
# A P6 header is "P6 <width> <height> <maxval>" with whitespace/comments between the
# tokens. Only the header is parsed here; the pixel data is compared by the compiled
# helper below, because a PowerShell loop over 2.7 million bytes takes seconds and this
# script runs once per demo pair.
function Read-Ppm([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) {
        throw "PPM file not found: $Path"
    }
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 15) { throw "File is too small to be a PPM: $Path" }

    $pos = 0
    $tokens = @()
    while ($tokens.Count -lt 4 -and $pos -lt $bytes.Length) {
        # Skip whitespace and '#' comments.
        while ($pos -lt $bytes.Length) {
            $c = $bytes[$pos]
            if ($c -eq 35) {                                  # '#'
                while ($pos -lt $bytes.Length -and $bytes[$pos] -ne 10) { $pos++ }
            } elseif ($c -eq 32 -or $c -eq 9 -or $c -eq 10 -or $c -eq 13) {
                $pos++
            } else {
                break
            }
        }
        $start = $pos
        while ($pos -lt $bytes.Length -and $bytes[$pos] -ne 32 -and $bytes[$pos] -ne 9 -and
               $bytes[$pos] -ne 10 -and $bytes[$pos] -ne 13) { $pos++ }
        $tokens += [System.Text.Encoding]::ASCII.GetString($bytes, $start, $pos - $start)
    }
    if ($tokens.Count -lt 4 -or $tokens[0] -ne 'P6') {
        throw "Not a binary PPM (P6) file: $Path"
    }
    $pos++                                                    # single whitespace after maxval
    $width  = [int]$tokens[1]
    $height = [int]$tokens[2]
    $maxVal = [int]$tokens[3]
    $expected = $width * $height * 3
    $actual = $bytes.Length - $pos
    if ($actual -ne $expected) {
        throw ("Pixel data size mismatch in {0}: header says {1}x{2} -> {3} bytes, file has {4}" -f $Path, $width, $height, $expected, $actual)
    }
    $pixels = New-Object byte[] $expected
    [System.Array]::Copy($bytes, $pos, $pixels, 0, $expected)
    return [pscustomobject]@{
        Path   = $Path
        Width  = $width
        Height = $height
        MaxVal = $maxVal
        Pixels = $pixels
    }
}

# --- Comparison kernel ------------------------------------------------------------
if (-not ('PpmDiff' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
public static class PpmDiff
{
    // Returns "differing beyondTolerance maxDelta x0 y0 x1 y1" as a space separated string.
    public static string Run(byte[] a, byte[] b, int width, int height, int tolerance)
    {
        long differing = 0;
        long beyond = 0;
        int maxDelta = 0;
        int x0 = int.MaxValue, y0 = int.MaxValue, x1 = -1, y1 = -1;

        for (int y = 0; y < height; y++)
        {
            int row = y * width * 3;
            for (int x = 0; x < width; x++)
            {
                int i = row + x * 3;
                int dr = Math.Abs(a[i] - b[i]);
                int dg = Math.Abs(a[i + 1] - b[i + 1]);
                int db = Math.Abs(a[i + 2] - b[i + 2]);
                int d = Math.Max(dr, Math.Max(dg, db));
                if (d == 0) continue;

                differing++;
                if (d > maxDelta) maxDelta = d;
                if (d > tolerance)
                {
                    beyond++;
                    if (x < x0) x0 = x;
                    if (y < y0) y0 = y;
                    if (x > x1) x1 = x;
                    if (y > y1) y1 = y;
                }
            }
        }
        if (x1 < 0) { x0 = y0 = x1 = y1 = -1; }
        return string.Join(" ", new string[] {
            differing.ToString(), beyond.ToString(), maxDelta.ToString(),
            x0.ToString(), y0.ToString(), x1.ToString(), y1.ToString()
        });
    }
}
'@
}

$ref = Read-Ppm $Reference
$cand = Read-Ppm $Candidate

if ($ref.Width -ne $cand.Width -or $ref.Height -ne $cand.Height) {
    Write-Output ("size mismatch: {0}x{1} vs {2}x{3}" -f $ref.Width, $ref.Height, $cand.Width, $cand.Height)
    Write-Output 'RESULT: FAIL (size mismatch)'
    exit 1
}

$parts = [PpmDiff]::Run($ref.Pixels, $cand.Pixels, $ref.Width, $ref.Height, $Tolerance).Split(' ')
$differing = [long]$parts[0]
$beyond    = [long]$parts[1]
$maxDelta  = [int]$parts[2]
$total     = [long]$ref.Width * $ref.Height
$diffPct   = 100.0 * $differing / $total
$beyondPct = 100.0 * $beyond / $total

Write-Output ('size {0}x{1} ({2} px)' -f $ref.Width, $ref.Height, $total)
Write-Output ('differing pixels (any delta): {0} ({1:N2}%)' -f $differing, $diffPct)
Write-Output ('pixels beyond tolerance {0}: {1} ({2:N3}%)  -> {3}' -f $Tolerance, $beyond, $beyondPct,
    $(if ($beyondPct -le $MaxDiffPct) { 'WITHIN RULE' } else { 'EXCEEDS RULE' }))
Write-Output ('max channel delta: {0}' -f $maxDelta)
if ($beyond -gt 0) {
    Write-Output ('difference bbox: x {0}..{1}, y {2}..{3}' -f $parts[3], $parts[5], $parts[4], $parts[6])
}

if ($beyondPct -le $MaxDiffPct) {
    Write-Output ('RESULT: PASS ({0:N3}% beyond tolerance, allowed {1}%)' -f $beyondPct, $MaxDiffPct)
    exit 0
}
Write-Output ('RESULT: FAIL ({0:N3}% beyond tolerance, allowed {1}%)' -f $beyondPct, $MaxDiffPct)
exit 1

