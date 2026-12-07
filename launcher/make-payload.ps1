# Packs the launcher payload into Fable3Launcher\payload\:
#   src.zip  project files the build needs (manifest, switch tables, CMake files, src\, config\)
#   sdk.zip  the staged, patched ReXGlue SDK (DLLs, libs, headers, CMake package,
#            rexglue codegen tool), without PDBs
# Nothing from the game is included.
# Usage: make-payload.ps1 [-Sdk <staged SDK dir>]   (default: out\sdk\win-amd64, made by build.cmd)
param([string]$Sdk = "")
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$repo = Split-Path -Parent $PSScriptRoot
if (-not $Sdk) { $Sdk = Join-Path $repo "out\sdk\win-amd64" }
foreach ($need in @("bin\rexglue.exe", "bin\rexruntime.dll", "bin\rexgpu-xenos.dll", "lib\cmake\rexglue\rexglueConfig.cmake")) {
  if (-not (Test-Path (Join-Path $Sdk $need))) { throw "SDK incomplete: $Sdk\$need missing. Run build.cmd first." }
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
$srcFiles = @("CMakeLists.txt", "CMakePresets.json", "fable_3_manifest.toml", "fable3_switch_tables.toml")
$srcFiles += Get-Relative $repo (Get-ChildItem (Join-Path $repo "src") -File -Recurse)
$srcFiles += Get-Relative $repo (Get-ChildItem (Join-Path $repo "config") -File -Recurse)
New-Zip (Join-Path $out "src.zip") $repo $srcFiles

# pt-BR translation strings (translation\pt-br.json.gz: translated text keyed by string id)
Copy-Item (Join-Path $repo "translation\pt-br.json.gz") (Join-Path $out "ptbr.json.gz") -Force

# SDK
$sdkFiles = Get-Relative $Sdk (Get-ChildItem $Sdk -File -Recurse | Where-Object { $_.Extension -ne ".pdb" -and $_.Name -ne "payload.stamp" })
New-Zip (Join-Path $out "sdk.zip") $Sdk $sdkFiles

Get-ChildItem $out | ForEach-Object { "{0,-8} {1,8:N1} MB" -f $_.Name, ($_.Length / 1MB) }
