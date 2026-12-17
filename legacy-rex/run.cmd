@echo off
rem Start the Fable III recomp with the game files in game\.
rem   run.cmd              windowed, log in fable_3.log next to the exe
rem   run.cmd <flags...>   extra runtime flags (e.g. --fullscreen=true)
setlocal
set "EXEDIR=%~dp0out\build\win-amd64-release"
if not exist "%EXEDIR%\fable_3.exe" set "EXEDIR=%~dp0out\build\win-amd64-relwithdebinfo"
if not exist "%EXEDIR%\fable_3.exe" (
  echo fable_3.exe not found - run build.cmd first.
  exit /b 1
)
cd /d "%EXEDIR%"
start "" fable_3.exe "--game_data_root=%~dp0game" --fullscreen=false --log_file=fable_3.log %*
