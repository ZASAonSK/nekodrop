@echo off
chcp 936 >nul
title 3165 监听测试（绑定-抓日志-还原）
net session >nul 2>&1
if %errorlevel% neq 0 (
  echo 请求管理员权限...
  powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)
cd /d "%~dp0"
echo ==========================================================
echo   Intel AC 3165 监听测试
echo   确认已插网线，测试期间 Wi-Fi 会断开
echo ==========================================================
echo.
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0monitor-test.ps1"
echo.
echo 测试结束。请把上面的输出（以及桌面的 iwm-rx.log）发回。
pause
