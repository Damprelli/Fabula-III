# Native build from source: powershell -ExecutionPolicy Bypass -File build.ps1
# Needs Visual Studio 2022+ or the Build Tools (C++ workload), LLVM 22+, CMake 3.25+, Ninja, Git and Python 3.
# 1. checks game\default.xex; 2. builds the patched ReXGlue SDK once (only its codegen tool is used);
# 3. rexglue codegen -> generated\default; 4. CMake + Ninja -> out\build\native\fable3.exe
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "Visual Studio / Build Tools not found. Install 'Desktop development with C++'." }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "No Visual Studio install with the C++ x64 tools was found." }
& (Join-Path $vs "Common7\Tools\Launch-VsDevShell.ps1") -Arch amd64 -HostArch amd64 -SkipAutomaticLocation | Out-Null
if (-not (Get-Command clang -ErrorAction SilentlyContinue)) { $env:PATH = "$env:ProgramFiles\LLVM\bin;$env:PATH" }
foreach ($t in "clang", "cmake", "ninja", "git", "python") {
  if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { throw "'$t' not found on PATH (see README)." }
}
function Step($what) { & $args[0] $args[1..($args.Count - 1)]; if ($LASTEXITCODE -ne 0) { throw "$what failed" } }
Step "Game check" python tools\check_game.py
Step "SDK setup" python tools\setup_sdk.py
Step "Codegen" (Join-Path $PSScriptRoot "out\sdk\win-amd64\bin\rexglue.exe") codegen fable_3_manifest.toml
Step "Configure" cmake -S . -B out\build\native -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
Step "Build" cmake --build out\build\native
Write-Host "Built $PSScriptRoot\out\build\native\fable3.exe"
