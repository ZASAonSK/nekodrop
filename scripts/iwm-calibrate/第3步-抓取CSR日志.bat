@echo off
chcp 936 >nul
setlocal
cd /d "%~dp0"
title 第3步 - 抓取 CSR 寄存器日志（只读）

rem ---------- 自动申请管理员权限 ----------
net session >nul 2>&1
if not "%errorlevel%"=="0" (
  echo 正在申请管理员权限，请在弹出的窗口点“是”...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

echo ==========================================================
echo   第 3 步：抓取 CSR 寄存器日志
echo ==========================================================
echo.
echo   本步骤只读取寄存器，不发包、不启动无线功能。
echo   前提：第 2 步已成功，状态是 "bound to: register proxy"。
echo.

rem ---------- 定位守护进程 ----------
set "RADIO_EXE="
if exist "C:\Program Files\nekodrop\radio\nekodrop-radio-iwm.exe" set "RADIO_EXE=C:\Program Files\nekodrop\radio\nekodrop-radio-iwm.exe"
if exist "C:\Program Files (x86)\nekodrop\radio\nekodrop-radio-iwm.exe" set "RADIO_EXE=C:\Program Files (x86)\nekodrop\radio\nekodrop-radio-iwm.exe"
if exist "%~dp0..\..\build\iwmradio\nekodrop-radio-iwm.exe" set "RADIO_EXE=%~dp0..\..\build\iwmradio\nekodrop-radio-iwm.exe"

if not defined RADIO_EXE (
  echo   [找不到程序] 没有找到 nekodrop-radio-iwm.exe。
  echo.
  echo   请先把本分支的安装包装上，或者把该 exe 放到：
  echo     C:\Program Files\nekodrop\radio\
  echo   然后再双击本文件。
  echo.
  pause
  exit /b 1
)
echo   程序位置：%RADIO_EXE%
echo.

rem ---------- 日志位置 ----------
set "LOGDIR=%USERPROFILE%\Desktop"
if not exist "%LOGDIR%" set "LOGDIR=%TEMP%"
set "LOG=%LOGDIR%\iwm-probe.log"
if exist "%LOG%" del /f /q "%LOG%" >nul 2>&1

echo   正在抓取，一般几秒内完成...
echo.

rem ---------- 关键：日志走 stderr，必须用 2^> 重定向；信道 6 不能省 ----------
"%RADIO_EXE%" 6 --hw-probe 2> "%LOG%"

echo.
echo ====================== 日志内容（请全部发回）======================
if exist "%LOG%" (
  type "%LOG%"
) else (
  echo   [警告] 没有生成日志文件：%LOG%
)
echo ==================================================================
echo.
echo   日志已保存到：%LOG%
echo   请把上面整段内容原样发回，不要删改。
echo.
pause
