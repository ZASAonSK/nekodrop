@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 第1步 - 查看网卡状态

rem ---------- 自动申请管理员权限（双击即可，不用手动右键） ----------
net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo 正在申请管理员权限，请在弹出的窗口点“是”...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo ==========================================================
echo   第 1 步：查看网卡与驱动状态
echo ==========================================================
echo.
echo   如果显示 "bound to: vendor driver"，说明可以往下做。
echo   如果显示 "bound to: register proxy"，说明已绑定过，
echo   请直接跳到第 3 步抓日志。
echo.
echo   --- 诊断报告 ---
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\..\installer\report.ps1"
echo.
echo   --- 3165 绑定状态 ---
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\iwm-bind.ps1" -Action Status
echo.
echo   以上输出请全部发回（内容是本机网卡信息，不含密码）。
echo.
pause
