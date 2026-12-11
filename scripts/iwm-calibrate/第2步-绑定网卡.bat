@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 第2步 - 临时绑定网卡到寄存器代理

rem ---------- 自动申请管理员权限 ----------
net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo 正在申请管理员权限，请在弹出的窗口点“是”...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo ==========================================================
echo   第 2 步：临时绑定 Intel AC 3165
echo ==========================================================
echo.
echo   [注意] 绑定后这台电脑的 Wi-Fi 会立即断开！
echo          请先确认已经插好网线，或手机已开 USB 网络共享。
echo.
echo   绑定后原厂驱动会自动备份，第 4 步可以一键还原。
echo.
set /p "CONFIRM=   确认已接好网线/USB 共享？输入 Y 然后回车继续： "
if /i not "%CONFIRM%"=="Y" (
  echo   已取消，没有改动任何东西。
  echo.
  pause
  exit /b
)

echo.
echo   正在绑定，请稍候...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\iwm-bind.ps1" -Action Bind

echo.
if "%errorlevel%"=="0" (
  echo   [OK] 绑定命令执行完成。
  echo   请找到 "bound to: register proxy" 这一行确认成功。
  echo   若提示需要重启，请重启后再双击本文件一次。
  echo   然后继续做第 3 步抓日志。
) else (
  echo   [失败] 绑定出错，请把上面的文字全部发回，先不要做第 3 步。
)
echo.
pause
