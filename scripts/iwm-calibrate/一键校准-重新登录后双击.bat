@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 一键校准 - 重新登录后双击

rem ---------- 自动申请管理员权限 ----------
net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo 正在申请管理员权限，请在弹出的窗口点“是”...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo.
echo   提示：请确认已经【注销并重新登录】过 Windows。
echo         如果没重新登录，脚本会在权限检查处停止，不会绑定网卡。
echo.
pause

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0一键校准-绑定探测还原.ps1"
echo.
echo ------------------------------------------------------------
echo   脚本已结束。请把上面整段输出发回。
echo ------------------------------------------------------------
pause
