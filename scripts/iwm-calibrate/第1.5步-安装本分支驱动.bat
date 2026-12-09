@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 第1.5步 - 安装本分支驱动（含3165）

rem ---------- 自动申请管理员权限 ----------
net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo 正在申请管理员权限，请在弹出的窗口点“是”...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo ==========================================================
echo   第 1.5 步：安装含 3165 驱动的本分支安装包
echo ==========================================================
echo.
echo   桌面上应该有这个文件：
echo     nekodrop-2.9.4-IWM3165-setup.exe
echo.
echo   这是专门构建的版本，含支持 3165 的寄存器代理驱动。
echo   安装时会弹向导，一路点“下一步/安装”即可。
echo   中途若出现“3165 暂不支持”的提示，属正常，继续即可——
echo   驱动仍会被装进系统，供校准使用。
echo.
echo   装完可能需要重启，按提示操作。
echo.

set "SETUP=%USERPROFILE%\Desktop\nekodrop-2.9.4-IWM3165-setup.exe"
if not exist "%SETUP%" (
  echo   [找不到] %SETUP%
  echo   请确认安装包在桌面上。
  echo.
  pause
  exit /b 1
)

echo   正在启动安装程序，请在向导里点“下一步”...
echo.
start "" /wait "%SETUP%"

echo.
echo   安装程序已退出。
echo   若提示重启，请先重启，再双击第 1 步复查状态，
echo   然后继续第 2 步绑定网卡。
echo.
pause
