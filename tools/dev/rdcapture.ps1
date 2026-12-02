# Launch a program under RenderDoc, press F12 (RenderDoc's capture key) on its
# window after -Delay seconds, wait for the capture to be written, then close it.
# Usage: rdcapture.ps1 -Name recomp|xenia -Delay 150 [-Frames 1]
param(
  [ValidateSet("recomp", "xenia")] [string]$Name = "recomp",
  [int]$Delay = 150,
  [int]$Frames = 1
)
$ErrorActionPreference = "Stop"
$proj = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$gameDir = Join-Path $proj "game"
$outDir = Join-Path $proj "work\rdc"
New-Item -ItemType Directory -Force $outDir | Out-Null
$rdcmd = "C:\Program Files\RenderDoc\renderdoccmd.exe"

if ($Name -eq "recomp") {
  $wd = Join-Path $proj "out\build\win-amd64-relwithdebinfo"
  $exe = Join-Path $wd "fable_3.exe"
  $procName = "fable_3"
  $gameArgs = @("--game_data_root=$gameDir", "--fullscreen=false", "--log_file=rdcapture.log")
} else {
  $wd = Join-Path $proj "work\xenia_new"
  $exe = Join-Path $wd "xenia_canary.exe"
  $procName = "xenia_canary"
  $gameArgs = @((Join-Path $gameDir "default.xex"))
}

Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class K {
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
}
"@

$template = Join-Path $outDir $Name
$all = @("capture", "-c", $template, "-d", $wd, $exe) + $gameArgs
# Quote every argument for Start-Process.
$quoted = $all | ForEach-Object { if ($_ -match '\s') { '"' + $_ + '"' } else { $_ } }
Start-Process -FilePath $rdcmd -ArgumentList $quoted -WindowStyle Hidden | Out-Null

Start-Sleep -Seconds 5
$p = Get-Process $procName -ErrorAction SilentlyContinue | Sort-Object StartTime -Descending | Select-Object -First 1
if (-not $p) { throw "$procName did not start" }
Start-Sleep -Seconds ([Math]::Max(0, $Delay - 5))
$p.Refresh()
if ($p.HasExited) { throw "$procName exited before the capture" }

for ($i = 0; $i -lt $Frames; $i++) {
  [K]::ShowWindow($p.MainWindowHandle, 9) | Out-Null
  [K]::SetForegroundWindow($p.MainWindowHandle) | Out-Null
  Start-Sleep -Milliseconds 400
  [K]::keybd_event(0x7B, 0, 0, [UIntPtr]::Zero)      # F12 down
  Start-Sleep -Milliseconds 80
  [K]::keybd_event(0x7B, 0, 2, [UIntPtr]::Zero)      # F12 up
  Start-Sleep -Seconds 3
}
# Give RenderDoc time to serialize the capture.
Start-Sleep -Seconds 20
Stop-Process -Id $p.Id -Force
Get-ChildItem $outDir -Filter "$Name*.rdc" | Sort-Object LastWriteTime -Descending | Select-Object -First 3 Name, Length, LastWriteTime
