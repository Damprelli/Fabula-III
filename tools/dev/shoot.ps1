# Launch the recomp, take a screenshot of its window every $Interval seconds,
# then close it. Usage: shoot.ps1 -Tag name [-Seconds 180] [-Interval 20] [-Extra "--cvar=x"]
#   -Exe/-ArgList run another program instead (e.g. Xenia for a reference run).
param(
  [string]$Tag = "shot",
  [int]$Seconds = 180,
  [int]$Interval = 20,
  [string[]]$Extra = @(),
  [string]$Exe = "",
  [string[]]$ArgList = @(),
  [switch]$Minimized
)
$winStyle = if ($Minimized) { "Minimized" } else { "Normal" }
$ErrorActionPreference = "Stop"
$proj = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$exeDir = Join-Path $proj "out\build\win-amd64-relwithdebinfo"
$outDir = Join-Path $proj "work\shots\$Tag"
New-Item -ItemType Directory -Force $outDir | Out-Null

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class W {
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
"@
[W]::SetProcessDPIAware() | Out-Null

$args = @("--game_data_root=`"$(Join-Path $proj 'game')`"", "--fullscreen=false",
          "--log_file=shoot_$Tag.log", "--log_flush_interval=1") + $Extra
if ($Exe) {
  $p = Start-Process -FilePath $Exe -WorkingDirectory (Split-Path -Parent $Exe) -ArgumentList $ArgList -PassThru -WindowStyle $winStyle
} else {
  $p = Start-Process -FilePath (Join-Path $exeDir "fable_3.exe") -WorkingDirectory $exeDir -ArgumentList $args -PassThru -WindowStyle $winStyle
}
try {
  for ($t = $Interval; $t -le $Seconds; $t += $Interval) {
    Start-Sleep -Seconds $Interval
    $p.Refresh()
    if ($p.HasExited) { Write-Output "exited early ($($p.ExitCode)) at ~${t}s"; break }
    $h = $p.MainWindowHandle
    if ($h -eq [IntPtr]::Zero) { Write-Output "no window yet at ${t}s"; continue }
    $r = New-Object W+RECT
    [W]::GetWindowRect($h, [ref]$r) | Out-Null
    $w = $r.R - $r.L; $hgt = $r.B - $r.T
    $bmp = New-Object System.Drawing.Bitmap $w, $hgt
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    # PW_RENDERFULLCONTENT (2) captures D3D12 swap chains of background windows
    $hdc = $g.GetHdc(); [W]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc)
    $file = Join-Path $outDir ("{0:D3}s.png" -f $t)
    $bmp.Save($file, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    Write-Output "saved $file"
  }
} finally {
  if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
}
