# Builds the player release into out\dist:
#   Fable3Recompiled-vX.Y.Z-Windows-x64.zip  (Fable3Launcher.exe, recomplauncher.json,
#                                            README.md - the RecompLauncher / GitHub asset)
#   Fable3Launcher-X.Y.Z.exe                 (the launcher on its own)
# No game files or game code are included: the launcher recompiles the game on
# the player's PC. Usage: package.ps1 [-Sdk <staged SDK dir>]  (default out\sdk\win-amd64)
param([string]$Sdk = "")
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
$launcher = Join-Path $root "launcher"
if ($Sdk) { & (Join-Path $launcher "make-payload.ps1") -Sdk $Sdk } else { & (Join-Path $launcher "make-payload.ps1") }
Push-Location (Join-Path $launcher "Fable3Launcher")
dotnet publish -c Release -o (Join-Path $root "out\launcher") -r win-x64 --self-contained true `
  -p:PublishSingleFile=true -p:IncludeNativeLibrariesForSelfExtract=true -p:EnableCompressionInSingleFile=true
$code = $LASTEXITCODE
Pop-Location
if ($code -ne 0) { throw "dotnet publish failed" }

$csproj = [xml](Get-Content (Join-Path $launcher "Fable3Launcher\Fable3Launcher.csproj"))
$version = ($csproj.Project.PropertyGroup | Where-Object { $_.Version } | Select-Object -First 1).Version
$name = "Fable3Recompiled-v$version-Windows-x64"
$dist = Join-Path $root "out\dist"
New-Item -ItemType Directory -Force $dist | Out-Null
$exe = Join-Path $root "out\launcher\Fable3Launcher.exe"
Copy-Item $exe (Join-Path $dist "Fable3Launcher-$version.exe") -Force

$zip = Join-Path $dist "$name.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
# ZipFile with "/" separators (Compress-Archive on PowerShell 5.1 writes "\",
# which RecompLauncher and Linux read as one flat file name).
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
try {
  $files = @{ "Fable3Launcher.exe" = $exe;
              "recomplauncher.json" = (Join-Path $root "recomplauncher.json");
              "README.md" = (Join-Path $root "README.md") }
  foreach ($entry in $files.Keys) {
    [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $files[$entry], "$name/$entry",
      [IO.Compression.CompressionLevel]::Optimal) | Out-Null
  }
} finally { $archive.Dispose() }

Get-ChildItem $dist | Where-Object { $_.Name -like "*$version*" } |
  ForEach-Object { "{0,-48} {1,8:N1} MB" -f $_.Name, ($_.Length / 1MB) }
