@echo off
rem Build the Fable III recomp.
rem
rem   build.cmd            RelWithDebInfo (optimized, with symbols) - default
rem   build.cmd -release   Release
rem
rem First run: fetches and builds the patched ReXGlue SDK (needs git + network),
rem runs rexglue codegen on game\default.xex, then compiles everything.
rem Output: out\build\<preset>\fable_3.exe
setlocal
cd /d "%~dp0"

set "PRESET=win-amd64-relwithdebinfo"
if /i "%~1"=="-release" set "PRESET=win-amd64-release"
if /i "%~1"=="-r" set "PRESET=win-amd64-release"

rem --- Toolchain: Visual Studio x64 developer environment (Windows SDK, linker libs)
rem (no parenthesized blocks here: the ")" in %ProgramFiles(x86)% would end them)
if defined VSCMD_VER goto :have_vs
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" goto :find_vs
echo error: Visual Studio / Build Tools not found. Install "Desktop development with C++".
exit /b 1
:find_vs
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if defined VSDIR goto :load_vs
echo error: no Visual Studio install with the C++ x64 tools was found.
exit /b 1
:load_vs
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1
:have_vs
rem LLVM's default install location, if clang is not on PATH yet.
where clang >nul 2>nul || set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
for %%t in (clang cmake ninja git python) do (
  where %%t >nul 2>nul || (
    echo error: '%%t' not found on PATH. See README, "Building".
    exit /b 1
  )
)

rem --- Game files (your own copy, extracted into game\)
python tools\check_game.py || exit /b 1

rem --- Patched SDK (fetched and built once, then reused)
python tools\setup_sdk.py || exit /b 1
set "SDK=%~dp0out\sdk\win-amd64"

rem --- Codegen bootstrap: generated\rexglue.cmake is written by the first run.
if not exist "generated\rexglue.cmake" (
  "%SDK%\bin\rexglue.exe" codegen fable_3_manifest.toml || exit /b 1
)

rem (quoted -D values inline: cmd cannot carry them in a variable with spaces)
cmake --preset %PRESET% -DCMAKE_PREFIX_PATH="%SDK%" -Drexglue_DIR="%SDK%\lib\cmake\rexglue" || exit /b 1
rem CMake only lists the generated sources once codegen has written them.
if not exist "generated\default\sources.cmake" (
  cmake --build out\build\%PRESET% --target fable_3_codegen || exit /b 1
  cmake out\build\%PRESET% || exit /b 1
)
cmake --build out\build\%PRESET% || exit /b 1
echo.
echo Built out\build\%PRESET%\fable_3.exe - start it with run.cmd
