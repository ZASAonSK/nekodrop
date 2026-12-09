#requires -RunAsAdministrator
# One-shot 3165 calibration: privilege precheck -> bind -> hw-probe -> restore.
# Guarantees restore via try/finally. Logs to Desktop\iwm-probe.log.
$ErrorActionPreference = 'Stop'
$root   = Split-Path -Parent $PSScriptRoot          # scripts/
$bind   = Join-Path $root 'iwm-bind.ps1'
$desktop = [Environment]::GetFolderPath('Desktop')
if (-not $desktop) { $desktop = $env:TEMP }
$log    = Join-Path $desktop 'iwm-probe.log'

$radioCandidates = @(
  'C:\Program Files\nekodrop\radio\nekodrop-radio-iwm.exe',
  'C:\Program Files (x86)\nekodrop\radio\nekodrop-radio-iwm.exe',
  (Join-Path $root '..\build\iwmradio\nekodrop-radio-iwm.exe')
)
$radio = $radioCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1

function Say($m) { Write-Host $m }

Say ''
Say '=========================================================='
Say '  一键校准：检查权限 -> 绑定 -> 抓取 -> 还原'
Say '=========================================================='
Say ''

# ---- 0. privilege precheck (must be in token; requires re-login to appear) ----
$priv = whoami /priv /fo csv 2>$null | Select-String -Pattern 'SeLockMemoryPrivilege'
if (-not $priv -or $priv.Line -notmatch '已启用|Enabled') {
  Say '[停止] 锁定内存页权限不在当前会话中。'
  Say ''
  Say '  请先注销并重新登录 Windows（重启也可以），'
  Say '  然后重新双击本脚本。权限在登录时才写入令牌。'
  Say ''
  Say '  当前未做任何改动，网卡没有绑定。'
  exit 2
}
Say '[OK] 锁定内存页权限已生效。'

if (-not $radio) {
  Say '[停止] 找不到 nekodrop-radio-iwm.exe。'
  Say '  请确认已安装本分支安装包，或把 exe 放到：'
  Say '  C:\Program Files\nekodrop\radio\'
  exit 3
}
Say "[OK] 探测程序：$radio"

# ---- 1. show starting state ----
Say ''
Say '--- 当前网卡状态 ---'
& powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Status
Say ''

$bound = $false
try {
  # ---- 2. bind ----
  Say '--- 绑定网卡到寄存器代理（Wi-Fi 会断，以太网已连接）---'
  & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Bind
  if ($LASTEXITCODE -ne 0) { throw '绑定失败（iwm-bind -Action Bind 返回非 0）' }
  $bound = $true

  # confirm bound
  $st = & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Status 2>&1 | Out-String
  Say $st
  if ($st -notmatch 'register proxy') {
    throw '绑定后状态未显示 "bound to: register proxy"，停止以免抓到无效数据'
  }

  # ---- 3. probe (stderr -> log) ----
  Say '--- 抓取 CSR + SRAM alive + DMA 校准日志 ---'
  if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }
  $err = & $radio 6 --hw-probe 2>&1
  $err | Out-File -FilePath $log -Encoding utf8
  $err | ForEach-Object { Say $_ }
  Say ''
  Say "日志已保存：$log"
}
catch {
  Say ''
  Say '[错误] ' + $_.Exception.Message
  Say '  仍会执行还原网卡。请把错误内容发回。'
}
finally {
  # ---- 4. always restore ----
  if ($bound) {
    Say ''
    Say '--- 还原网卡到 Intel 原厂驱动 ---'
    & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Restore
    Say '--- 还原完成 ---'
  }
}

Say ''
Say '=========================================================='
Say '  完成。请把上面的整段输出原样发回（含日志）。'
Say '=========================================================='
