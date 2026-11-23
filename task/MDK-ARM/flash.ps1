# flash.ps1 - program the Keil .hex into the board via ST-LINK_CLI (bypasses Keil Download)
# usage: flash.bat   (or: powershell -NoProfile -ExecutionPolicy Bypass -File .\flash.ps1)
# why: Keil feeds the hex record-by-record (16 bytes); converting to .bin writes 271KB in ~20s.

param(
    [string]$Hex = "$PSScriptRoot\FreeRTOS_F407VET6\FreeRTOS_F407VET6.hex",
    [string]$Cli = "C:\Program Files (x86)\STMicroelectronics\STM32 ST-LINK Utility\ST-LINK Utility\ST-LINK_CLI.exe"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $Hex)) { throw "hex not found: $Hex (Build in Keil first)" }
if (-not (Test-Path $Cli)) { throw "ST-LINK_CLI.exe not found: $Cli" }

# ---------- 1. Intel HEX -> raw binary (FLASH region from 0x08000000) ----------
$base = 0
$img  = New-Object System.Collections.Generic.List[byte]
foreach ($line in Get-Content $Hex) {
    if ($line.Length -lt 11 -or $line[0] -ne ':') { continue }
    $len  = [Convert]::ToInt32($line.Substring(1, 2), 16)
    $addr = [Convert]::ToInt32($line.Substring(3, 4), 16)
    $type = [Convert]::ToInt32($line.Substring(7, 2), 16)
    if ($type -eq 4) { $base = [Convert]::ToInt32($line.Substring(9, 4), 16) -shl 16; continue }
    if ($type -ne 0) { continue }
    $off = $base + $addr
    while ($img.Count -lt ($off - 0x08000000)) { $img.Add(0xFF) }
    for ($i = 0; $i -lt $len; $i++) {
        $b   = [Convert]::ToByte($line.Substring(9 + $i * 2, 2), 16)
        $idx = $off - 0x08000000 + $i
        if ($idx -lt $img.Count) { $img[$idx] = $b } else { $img.Add($b) }
    }
}

$bin = Join-Path $env:TEMP "fw_flash.bin"
[IO.File]::WriteAllBytes($bin, $img.ToArray())
"image: {0} bytes ({1:N1} KB)" -f $img.Count, ($img.Count / 1024)

# ---------- 2. download + verify + reset&run ----------
$sw = [Diagnostics.Stopwatch]::StartNew()
& $Cli -c SWD UR -P $bin 0x08000000 -V after_programming -Rst -Q *>&1 |
    Where-Object { $_ -match 'rogramming|erify|Reset|rror' } |
    ForEach-Object { $_.ToString().Trim() }
"elapsed: {0:N1} s" -f $sw.Elapsed.TotalSeconds
