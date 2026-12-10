@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
set "RC=%ERRORLEVEL%"
if not "%RC%"=="0" (
    echo.
    echo Installation failed (exit code %RC%^).
    echo If you see an Access Denied error, right-click install.bat and choose "Run as administrator".
)
echo.
if "%~1"=="" pause
exit /b %RC%
