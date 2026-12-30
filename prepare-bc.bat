@echo off
setlocal DisableDelayedExpansion
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\prepare-all-bc.ps1"
set "Status=%ERRORLEVEL%"
if not "%Status%"=="0" pause
exit /b %Status%
