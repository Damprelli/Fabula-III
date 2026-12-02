@echo off
rem Build the launcher/installer into out\launcher\Fable3Launcher.exe (one self-contained file).
rem   build-launcher.cmd [<staged SDK dir>]
rem The SDK (default out\sdk\win-amd64, made by build.cmd) and the project files are
rem embedded as the payload the launcher compiles the game with. Needs the .NET 8 SDK+.
setlocal
cd /d "%~dp0"
if "%~1"=="" (
  powershell -NoProfile -ExecutionPolicy Bypass -File make-payload.ps1 || exit /b 1
) else (
  powershell -NoProfile -ExecutionPolicy Bypass -File make-payload.ps1 -Sdk "%~1" || exit /b 1
)
cd Fable3Launcher
dotnet publish -c Release -o "%~dp0..\out\launcher" -r win-x64 --self-contained true -p:PublishSingleFile=true -p:IncludeNativeLibrariesForSelfExtract=true -p:EnableCompressionInSingleFile=true || exit /b 1
echo Built %~dp0..\out\launcher\Fable3Launcher.exe
