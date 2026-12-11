@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 第4步 - 还原网卡到原厂驱动

rem ---------- 自动申请管理员权限 ----------
net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo 正在申请管理员权限，请在弹出的窗口点“是”...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo ==========================================================
echo   第 4 步：还原网卡到 Intel 原厂驱动
echo ==========================================================
echo.
echo   本步骤会把网卡交还 Windows，Wi-Fi 应该会恢复。
echo.

echo   正在还原，请稍候...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\iwm-bind.ps1" -Action Restore

echo.
if "%errorlevel%"=="0" (
  echo   [OK] 还原命令执行完成。
  echo   请找到 "bound to: vendor driver" 这一行确认成功。
  echo   若提示需要重启，请重启后重新双击本文件确认。
) else (
  echo   [失败] 还原出错，请把上面的文字全部发回。
  echo   此时 Wi-Fi 可能仍是断开的，可先接网线或 USB 共享。
)
echo.
echo   再复查一次状态：
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\iwm-bind.ps1" -Action Status
echo.
pause
