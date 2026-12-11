#requires -RunAsAdministrator
# One-shot 3165 firmware bring-up: privilege precheck -> bind -> --fw-bringup
# -> restore. Guarantees restore via try/finally. Logs to Desktop\iwm-fw.log.
# By default also runs post_alive (SCD scheduler + DMA channels) and --cmd-test
# (host-command round-trip) after READY. Use -NoCmdTest / -NoPostAlive to skip.
param([switch]$NoPostAlive, [switch]$NoCmdTest)
$ErrorActionPreference = 'Stop'
$root   = Split-Path -Parent $PSScriptRoot          # scripts/
$bind   = Join-Path $root 'iwm-bind.ps1'
$desktop = [Environment]::GetFolderPath('Desktop')
if (-not $desktop) { $desktop = $env:TEMP }
$log    = Join-Path $desktop 'iwm-fw.log'

$radioCandidates = @(
  'C:\Program Files\nekodrop\radio\nekodrop-radio-iwm.exe',
  'C:\Program Files (x86)\nekodrop\radio\nekodrop-radio-iwm.exe',
  (Join-Path $root '..\build\iwmradio\nekodrop-radio-iwm.exe')
)
$radio = $radioCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
$fwDir = 'C:\Program Files\nekodrop\radio\iwm-firmware'

function Say($m) { Write-Host $m }

Say ''
Say '=========================================================='
Say '  3165/3168 firmware bring-up: bind -> load -> restore'
Say '=========================================================='
Say ''

# ---- 0. privilege precheck (presence in token is enough) ----
$priv = whoami /priv /fo csv 2>$null | Select-String -Pattern 'SeLockMemoryPrivilege'
if (-not $priv) {
  Say '[STOP] SeLockMemoryPrivilege not in token. Log off/on (or reboot) first.'
  Say '       No binding has been done.'
  exit 2
}
Say "[OK] privilege in token: $($priv.Line.Trim())"

if (-not $radio) {
  Say '[STOP] nekodrop-radio-iwm.exe not found.'
  exit 3
}
if (-not (Test-Path -LiteralPath (Join-Path $fwDir 'iwm-7265-17')) -and -not (Test-Path -LiteralPath (Join-Path $fwDir 'iwm-3168-29'))) {
  Say "[STOP] firmware not found in $fwDir"
  exit 4
}
Say "[OK] radio: $radio"
Say "[OK] firmware dir: $fwDir"

Say ''
Say '--- current card state ---'
& powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Status
Say ''

$bound = $false
try {
  # Cycle the card (disable/enable) before binding: a prior run can leave the
  # uCode/DMA engine in an inconsistent state, which shows up as "first run's
  # host commands work, second run's first command gets no reply". A full PnP
  # re-enumeration clears residual state. Only touches the 3165.
  Say '--- cycling 3165/3168 (disable/enable) to clear residual state ---'
  $iwmDev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
    Where-Object { $_.InstanceId -match 'PCI\\VEN_8086&DEV_(3165|24FB)' } | Select-Object -First 1
  if ($iwmDev) {
    Disable-PnpDevice -InstanceId $iwmDev.InstanceId -Confirm:$false -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
    Enable-PnpDevice -InstanceId $iwmDev.InstanceId -Confirm:$false -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 4
    Say '--- card cycled ---'
  } else {
    Say '[WARN] 3165/3168 not found for cycling'
  }

  Say '--- binding card to register proxy (Wi-Fi will drop; Ethernet is up) ---'
  & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Bind
  if ($LASTEXITCODE -ne 0) { throw 'bind failed (iwm-bind -Action Bind returned non-zero)' }
  $bound = $true

  $st = & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Status 2>&1 | Out-String
  Say $st
  if ($st -notmatch 'register proxy') {
    throw 'card not bound to register proxy after Bind; refusing to run'
  }

  $extra = @()
  if (-not $NoPostAlive) { $extra += '--post-alive' }
  if (-not $NoCmdTest) { $extra += '--cmd-test' }
  $stages = 'apm -> fwload -> alive'
  if (-not $NoPostAlive) { $stages += ' -> post_alive' }
  if (-not $NoCmdTest) { $stages += ' -> cmd_test' }
  Say "--- running staged firmware bring-up ($stages) ---"
  if (Test-Path -LiteralPath $log) { Remove-Item -LiteralPath $log -Force }
  $prevEap = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  $fwExit = -1
  try {
    & $radio 6 --fw-bringup --firmware $fwDir @extra 2> $log
    $fwExit = $LASTEXITCODE
  } finally {
    $ErrorActionPreference = $prevEap
  }
  if (Test-Path -LiteralPath $log) {
    Get-Content -LiteralPath $log | ForEach-Object { Say $_ }
  } else {
    Say "[WARN] no log produced, exit=$fwExit"
  }
  Say ''
  Say "log: $log  (fw-bringup exit=$fwExit)"
}
catch {
  Say ''
  Say '[ERROR] ' + $_.Exception.Message
  Say '  will still restore the card. Please send this output back.'
}
finally {
  if ($bound) {
    Say ''
    Say '--- restoring vendor driver ---'
    & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Restore
    Say '--- restore done ---'
  }
}

Say ''
Say '=========================================================='
Say '  Done. Please send the whole output above (with the log) back.'
Say '=========================================================='
