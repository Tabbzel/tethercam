# Dev helper: screenshots the main window of a running process to a PNG file.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File scripts\dev-screenshot.ps1 -Out C:\Temp\shot.png -Name tethercam-agent
param(
    [Parameter(Mandatory = $true)][string]$Out,
    [string]$Name = "tethercam-agent",
    [switch]$Passive
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class MonoShot {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT rect);
    [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr hwnd, int attr, out RECT rect, int size);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int cmd);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr hWnd, IntPtr after, int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hWnd, IntPtr hdc, uint flags);
}
"@
$p = Get-Process -Name $Name -ErrorAction Stop | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if (-not $p) { throw "No visible window for process $Name" }
$h = $p.MainWindowHandle
if (-not $Passive) {
    [MonoShot]::ShowWindow($h, 9) | Out-Null
    # Topmost for the shot so a background automation window cannot cover it; restored right after.
    [MonoShot]::SetWindowPos($h, [IntPtr](-1), 0, 0, 0, 0, 0x0013) | Out-Null
    [MonoShot]::SetForegroundWindow($h) | Out-Null
    Start-Sleep -Milliseconds 650
}
$r = New-Object MonoShot+RECT
if ([MonoShot]::DwmGetWindowAttribute($h, 9, [ref]$r, [System.Runtime.InteropServices.Marshal]::SizeOf($r)) -ne 0) {
    [MonoShot]::GetWindowRect($h, [ref]$r) | Out-Null
}
$w = $r.Right - $r.Left
$hgt = $r.Bottom - $r.Top
$bmp = New-Object System.Drawing.Bitmap($w, $hgt)
$g = [System.Drawing.Graphics]::FromImage($bmp)
if ($Passive) {
    $hdc = $g.GetHdc()
    [MonoShot]::PrintWindow($h, $hdc, 2) | Out-Null
    $g.ReleaseHdc($hdc)
} else {
    $g.CopyFromScreen($r.Left, $r.Top, 0, 0, (New-Object System.Drawing.Size($w, $hgt)))
}
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
if (-not $Passive) { [MonoShot]::SetWindowPos($h, [IntPtr](-2), 0, 0, 0, 0, 0x0013) | Out-Null }
Write-Host "Saved $Out ($w x $hgt) from window '$($p.MainWindowTitle)'"
