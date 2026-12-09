@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 第0步 - 脚本自检（不需要管理员）

echo ==========================================================
echo   第 0 步：脚本自检
echo ==========================================================
echo.
echo   本步骤不碰硬件、不需要管理员权限。
echo   看到最后一行 "iwm-bind self-test: ok" 就说明脚本正常。
echo.
echo   正在检查，请稍候...
echo.

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\iwm-bind.ps1" -SelfTest

echo.
if "%errorlevel%"=="0" (
  echo   [OK] 自检通过，可以继续做第 1 步。
) else (
  echo   [失败] 自检未通过，请把上面的文字全部发回。
)
echo.
pause
