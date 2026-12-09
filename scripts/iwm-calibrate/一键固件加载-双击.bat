@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 3165 Firmware Bring-up

net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo Requesting admin rights, please click Yes...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo.
echo   This temporarily binds the 3165 to the register proxy,
echo   loads firmware, then restores the vendor driver automatically.
echo   Wi-Fi will drop during the test ^(Ethernet assumed up^).
echo.
pause

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0fw-bringup.ps1"
echo.
echo ------------------------------------------------------------
echo   Finished. Please send the entire output above back.
echo ------------------------------------------------------------
pause
