@echo off
rem Player release in out\dist (zip for GitHub/RecompLauncher + standalone launcher).
rem   package.cmd [<staged SDK dir>]   (default: out\sdk\win-amd64, made by build.cmd)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0package.ps1" %1 %2
exit /b %errorlevel%
