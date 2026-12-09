#requires -RunAsAdministrator
# Real-hardware monitor test for the 3165: privilege check -> bind -> run the
# iwmradio pipe daemon on channel 6 for 20 seconds -> quit -> restore.
# The daemon logs everything to stderr; we capture it to Desktop\iwm-rx.log.
param([int]$Seconds = 20, [int]$Channel = 6)
$ErrorActionPreference = 'Stop'
$root    = Split-Path -Parent $PSScriptRoot          # scripts/
$bind    = Join-Path $root 'iwm-bind.ps1'
$desktop = [Environment]::GetFolderPath('Desktop')
if (-not $desktop) { $desktop = $env:TEMP }
$log     = Join-Path $desktop 'iwm-rx.log'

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
Say '  3165 monitor test: bind -> daemon -> restore'
Say '=========================================================='
Say ''

$priv = whoami /priv /fo csv 2>$null | Select-String -Pattern 'SeLockMemoryPrivilege'
if (-not $priv) {
  Say '[STOP] SeLockMemoryPrivilege not in token. Log off/on (or reboot) first.'
  Say '       No binding has been done.'
  exit 2
}
Say "[OK] privilege in token: $($priv.Line.Trim())"
if (-not $radio) { Say '[STOP] nekodrop-radio-iwm.exe not found.'; exit 3 }
if (-not (Test-Path -LiteralPath (Join-Path $fwDir 'iwm-7265-17'))) {
  Say "[STOP] firmware not found in $fwDir"; exit 4
}
Say "[OK] radio: $radio"
Say "[OK] firmware dir: $fwDir"

$bound = $false
try {
  $iwmDev = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
    Where-Object { $_.InstanceId -match 'PCI\\VEN_8086&DEV_3165' } | Select-Object -First 1
  if ($iwmDev) {
    Disable-PnpDevice -InstanceId $iwmDev.InstanceId -Confirm:$false -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
    Enable-PnpDevice -InstanceId $iwmDev.InstanceId -Confirm:$false -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 4
  }

  Say '--- binding card to register proxy (Wi-Fi will drop; keep Ethernet connected) ---'
  & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Bind
  if ($LASTEXITCODE -ne 0) { throw 'bind failed' }
  $bound = $true
  $st = & powershell -NoProfile -ExecutionPolicy Bypass -File $bind -Action Status 2>&1 | Out-String
  if ($st -notmatch 'register proxy') { throw 'card not bound after Bind; refusing to run' }
  Say $st

  Say "--- running iwmradio monitor on channel $Channel for $Seconds seconds ---"
  $lines = New-Object 'System.Collections.Generic.List[string]'
  $proc = New-Object System.Diagnostics.Process
  $proc.StartInfo.FileName = $radio
  $proc.StartInfo.UseShellExecute = $false
  $proc.StartInfo.CreateNoWindow = $true
  $proc.StartInfo.RedirectStandardInput = $true
  $proc.StartInfo.RedirectStandardOutput = $true
  $proc.StartInfo.RedirectStandardError = $true
  $proc.StartInfo.WorkingDirectory = Split-Path -Parent $radio
  [void]$proc.StartInfo.ArgumentList.Add($Channel.ToString())
  [void]$proc.StartInfo.ArgumentList.Add('--width')
  [void]$proc.StartInfo.ArgumentList.Add('20')
  [void]$proc.StartInfo.ArgumentList.Add('--firmware')
  [void]$proc.StartInfo.ArgumentList.Add($fwDir)
  $proc.add_ErrorDataReceived({ param($sender, $e) if ($e.Data) { $lines.Add($e.Data) } })
  $proc.add_OutputDataReceived({ param($sender, $e) if ($e.Data) { $lines.Add($e.Data) } })
  [void]$proc.Start()
  $proc.BeginErrorReadLine()
  $proc.BeginOutputReadLine()

  Start-Sleep -Seconds $Seconds
  if (-not $proc.HasExited) {
    $proc.StandardInput.WriteLine('quit')
    $proc.StandardInput.Flush()
  }
  if (-not $proc.WaitForExit(10000)) { $proc.Kill(); $proc.WaitForExit(5000) }
  Start-Sleep -Milliseconds 300
  $lines | Set-Content -LiteralPath $log -Encoding UTF8
  foreach ($line in $lines) { Say $line }
  Say ''
  Say "log: $log  (daemon exit=$($proc.ExitCode))"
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
