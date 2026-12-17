# Packs the launcher payload into Fable3Launcher\payload\:
#   src.zip  project files the build needs: CMakeLists.txt, manifest, switch tables, src\, include\ and
#            thirdparty\ (FFmpeg subset, SIMDe, FSR 3.1 and XeSS headers + runtime DLLs with their licenses)
#   sdk.zip  the ReXGlue codegen tool (bin\rexglue.exe + bin\rexruntime.dll), which turns the player's
#            default.xex into C++ on their PC
# Nothing from the game is included.
# Usage: make-payload.ps1 [-Sdk <staged SDK dir>]   (default: out\sdk\win-amd64)
param([string]$Sdk = "")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$repo = Split-Path -Parent $PSScriptRoot
if (-not $Sdk) { $Sdk = Join-Path $repo "out\sdk\win-amd64" }
$sdkFiles = @("bin\rexglue.exe", "bin\rexruntime.dll")
foreach ($need in $sdkFiles) {
  if (-not (Test-Path (Join-Path $Sdk $need))) { throw "SDK incomplete: $Sdk\$need missing." }
}
$out = Join-Path $PSScriptRoot "Fable3Launcher\payload"
New-Item -ItemType Directory -Force $out | Out-Null

function New-Zip($zipPath, $baseDir, $relativeFiles) {
  if (Test-Path $zipPath) { Remove-Item $zipPath }
  $zip = [System.IO.Compression.ZipFile]::Open($zipPath, "Create")
  try {
    foreach ($rel in $relativeFiles) {
      $entry = $rel.Replace('\', '/')
      [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, (Join-Path $baseDir $rel), $entry, "Optimal") | Out-Null
    }
  } finally { $zip.Dispose() }
}

function Get-Relative($baseDir, $items) {
  $base = (Resolve-Path $baseDir).Path.TrimEnd('\') + '\'
  $items | ForEach-Object { $_.FullName.Substring($base.Length) }
}

# Project files
$srcFiles = @("CMakeLists.txt", "fable_3_manifest.toml", "fable3_switch_tables.toml", "LICENSE.rexglue-xenia")
foreach ($dir in @("src", "include", "thirdparty")) {
  $srcFiles += Get-Relative $repo (Get-ChildItem (Join-Path $repo $dir) -File -Recurse |
    Where-Object { $_.Name -ne "rexglue-sdk-fable3.patch" -and $_.FullName -notlike "*\ffmpeg-overlay-build\*" })
}
New-Zip (Join-Path $out "src.zip") $repo $srcFiles

# pt-BR translation strings (translation\pt-br.json.gz: translated text keyed by string id)
Copy-Item (Join-Path $repo "translation\pt-br.json.gz") (Join-Path $out "ptbr.json.gz") -Force

# Codegen tool
New-Zip (Join-Path $out "sdk.zip") $Sdk $sdkFiles

Get-ChildItem $out | ForEach-Object { "{0,-14} {1,8:N1} MB" -f $_.Name, ($_.Length / 1MB) }
