# Builds tools/spkguard.c into the pak binary port/Tools/.nxredux/spkguard
# (static aarch64 Linux musl, no runtime dependencies).
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\build_spkguard.ps1
#   ... -Zig C:\path\to\zig.exe
param(
    [string]$Zig = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $PSScriptRoot "spkguard.c"
$out = Join-Path $root "port\Tools\.nxredux\spkguard"

if (-not $Zig) {
    $cands = @(
        "C:\Users\Mr712\AppData\Local\Temp\opencode\zig-windows-x86_64-0.13.0\zig.exe",
        "zig"
    )
    foreach ($c in $cands) {
        if ($c -eq "zig") {
            $g = Get-Command zig -ErrorAction SilentlyContinue
            if ($g) { $Zig = $g.Source; break }
        } elseif (Test-Path -LiteralPath $c) { $Zig = $c; break }
    }
}
if (-not $Zig) { Write-Error "zig.exe not found; pass -Zig <path>"; exit 1 }

& $Zig cc -target aarch64-linux-musl -O2 -static -s -o $out $src
if ($LASTEXITCODE -ne 0) { Write-Error "zig cc failed"; exit 1 }
$fi = Get-Item -LiteralPath $out
Write-Host ("BUILT {0} ({1} bytes)" -f $fi.FullName, $fi.Length)
