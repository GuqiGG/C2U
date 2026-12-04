@echo off
setlocal DisableDelayedExpansion
pushd "%~dp0" || exit /b 1
set "CARGO_NET_OFFLINE=true"

if "%~1"=="" (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\play.ps1" -NoRayTracing
) else (
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\play.ps1" -NoRayTracing -Demo "%~f1"
)
set "LaunchStatus=%ERRORLEVEL%"
popd
if not "%LaunchStatus%"=="0" (
    echo.
    echo C2U could not start. See the error above.
    pause
)
exit /b %LaunchStatus%
