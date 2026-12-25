# Dev helper: sends a synthetic click (window DIP coordinates) or key to the agent's preview window.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File scripts\dev-ui.ps1 -DipX 964 -DipY 731
#        powershell -NoProfile -ExecutionPolicy Bypass -File scripts\dev-ui.ps1 -Key 0x79   # F10
param(
    [int]$DipX = -1,
    [int]$DipY = -1,
    [int]$Key = 0,
    [switch]$Double
)
$ErrorActionPreference = "Stop"
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class MonoUi {
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr hWnd);
}
"@
$p = Get-Process -Name "tethercam-agent" -ErrorAction Stop | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if (-not $p) { throw "No visible tethercam-agent window" }
$h = $p.MainWindowHandle
if ($Key -ne 0) {
    [MonoUi]::PostMessage($h, 0x0100, [IntPtr]$Key, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 350
}
if ($DipX -ge 0 -and $DipY -ge 0) {
    $scale = [MonoUi]::GetDpiForWindow($h) / 96.0
    $x = [int]($DipX * $scale)
    $y = [int]($DipY * $scale)
    $lp = [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF))
    $times = 2
    if (-not $Double) { $times = 1 }
    for ($i = 0; $i -lt $times; $i++) {
        [MonoUi]::PostMessage($h, 0x0201, [IntPtr]1, $lp) | Out-Null
        Start-Sleep -Milliseconds 90
        [MonoUi]::PostMessage($h, 0x0202, [IntPtr]0, $lp) | Out-Null
        Start-Sleep -Milliseconds 250
    }
}
