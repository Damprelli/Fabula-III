# Starts the native build with the game files in game\: powershell -ExecutionPolicy Bypass -File run.ps1
$exe = Join-Path $PSScriptRoot "out\build\native\fable3.exe"
if (-not (Test-Path $exe)) { throw "Build first: build.ps1" }
Start-Process $exe -ArgumentList "--game", "`"$(Join-Path $PSScriptRoot 'game')`"" -WorkingDirectory (Split-Path $exe)
