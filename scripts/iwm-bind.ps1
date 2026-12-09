<#
.SYNOPSIS
  Binds / restores ONLY an Intel Wireless-AC 3165 (8086:3165) or AC 3168
  (8086:24FB) to/from the
  nekodrop register-proxy driver, for the iwm backend's --hw-probe calibration.

.DESCRIPTION
  A narrow, reversible diagnostic tool for one card. NOT the normal installer:
  the 3165 profile stays inactive and nothing binds it automatically. Use this
  by hand, then run:

      nekodrop-radio-iwm.exe 6 --hw-probe

  to dump real CSR values, then -Restore to hand the card back to Intel.

  Actions:
    Status   (default) show the 3165's current driver, no changes.
    Bind     save the current (vendor) driver, force-bind winawdl_regproxy.inf
             to the 3165 so --hw-probe can open its BAR0.
    Restore  read the saved driver and force-bind it back. Idempotent.

  WARNING: Bind takes Wi-Fi down on this PC (the card leaves the NDIS stack).
  Use a cable or USB tethering. Restore brings it back.

  State:  %ProgramData%\nekodrop\iwm-bind-state.json  (vendor driver + card ID)
  Log:    %ProgramData%\nekodrop\iwm-bind.log

  -SelfTest checks ID filtering, state-file round-trip, INF-path resolution and
  argument handling with fixtures. Needs NO administrator rights and touches
  NO hardware. Exit 0 = all pass, 1 = a check failed.
#>
param(
  [ValidateSet('Status', 'Bind', 'Restore')]
  [string]$Action = 'Status',
  [switch]$SelfTest
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Off

# ----------------------------------------------------------------- constants
$state = Join-Path $env:ProgramData 'nekodrop'
$stateFile = Join-Path $state 'iwm-bind-state.json'
$logFile = Join-Path $state 'iwm-bind.log'
$infName = 'winawdl_regproxy.inf'
# Only this card. Full VEN+DEV match; SUBSYS/REV are accepted but not required
# (OEMs ship the 3165 under several subsystem IDs).
# The AC 3168 enumerates as DEV_24FB (same 7000-series iwm family).
$cardIdRegex = '^PCI\\VEN_8086&DEV_(3165|24FB)(&|\\|$)'

# ------------------------------------------------------------- pure helpers
# Kept free of PnP/driver-store calls so -SelfTest can exercise them offline.
function Test-IwmInstanceId([string]$id) {
  [bool]($id -match $cardIdRegex)
}
function Get-HardwareId([string]$instanceId) {
  # The generic ID the INF matches, e.g. PCI\VEN_8086&DEV_3165.
  ($instanceId -split '&SUBSYS')[0]
}
function Resolve-InfPath([string]$inf) {
  # DEVPKEY_Device_DriverInfPath is usually a bare oemNN.inf leaf, sometimes a
  # full path. Resolve either to a path UpdateDriverForPlugAndPlayDevices accepts.
  if (-not $inf) { return $null }
  if ([IO.Path]::IsPathRooted($inf)) { return $inf }
  return (Join-Path (Join-Path $env:windir 'INF') $inf)
}
function Test-VendorInfFresh([string]$inf) {
  # A vendor INF we saved must not have been replaced by our own proxy.
  if (-not $inf) { return $false }
  return ($inf -notmatch '(?i)winawdl_regproxy|nekodrop')
}

# ----------------------------------------------------------------- SelfTest
if ($SelfTest) {
  $failed = $false
  function Check([bool]$cond, [string]$name) {
    if ($cond) { "  ok   $name" } else { "  FAIL $name"; $script:failed = $true }
  }
  'iwm-bind self-test:'
  Check (Test-IwmInstanceId 'PCI\VEN_8086&DEV_3165&SUBSYS_40108086&REV_81\4&3E9B490&0&00E2') 'full 3165 instance id accepted'
  Check (Test-IwmInstanceId 'PCI\VEN_8086&DEV_3165\5&1234') 'short 3165 instance id accepted'
  Check (-not (Test-IwmInstanceId 'PCI\VEN_8086&DEV_43F0&SUBSYS_00008086')) 'AX201 (43F0) rejected'
  Check (Test-IwmInstanceId 'PCI\VEN_8086&DEV_24FB&SUBSYS_21108086&REV_10\4&1A2B3C4D&0&00E4') 'AC 3168 (24FB) instance id accepted'
  Check (-not (Test-IwmInstanceId 'PCI\VEN_8086&DEV_24FD&SUBSYS_00108086')) '8265 (24FD) rejected'
  Check (-not (Test-IwmInstanceId 'PCI\VEN_8086&DEV_3168&SUBSYS_40108086')) 'bogus DEV_3168 rejected'
  Check (-not (Test-IwmInstanceId 'PCI\VEN_8086&DEV_31651&SUBSYS_40108086')) '5-digit lookalike rejected'
  Check ((Get-HardwareId 'PCI\VEN_8086&DEV_24FB&SUBSYS_21108086&REV_10\4&1A2B') -eq 'PCI\VEN_8086&DEV_24FB') '3168 hardware id strips SUBSYS'
  Check (-not (Test-IwmInstanceId 'USB\VID_8086&PID_3165')) 'USB lookalike rejected'
  Check (-not (Test-IwmInstanceId '')) 'empty id rejected'
  Check ((Get-HardwareId 'PCI\VEN_8086&DEV_3165&SUBSYS_40108086&REV_81\4&3E9B490') -eq 'PCI\VEN_8086&DEV_3165') 'hardware id strips SUBSYS'
  Check ((Resolve-InfPath 'oem12.inf') -eq (Join-Path (Join-Path $env:windir 'INF') 'oem12.inf')) 'bare INF leaf resolved'
  $abs = Join-Path $env:TEMP 'x.inf'
  Check ((Resolve-InfPath $abs) -eq $abs) 'absolute INF path kept'
  Check (Test-VendorInfFresh 'oem12.inf') 'vendor INF accepted'
  Check (-not (Test-VendorInfFresh 'winawdl_regproxy.inf')) 'proxy INF not saved as vendor'
  # State-file round trip with exact-instance-id binding.
  $tmp = Join-Path $env:TEMP "iwm-bind-selftest-$PID.json"
  try {
    $fixture = [pscustomobject]@{
      InstanceId = 'PCI\VEN_8086&DEV_3165&SUBSYS_40108086&REV_81\4&3E9B490&0&00E2'
      HardwareId = 'PCI\VEN_8086&DEV_3165'
      VendorInf  = 'oem12.inf'
      VendorSvc  = 'Netwtw10'
      SavedAt    = (Get-Date).ToString('o')
    }
    $fixture | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath $tmp -Encoding utf8
    $back = Get-Content -LiteralPath $tmp -Raw | ConvertFrom-Json
    Check ($back.InstanceId -eq $fixture.InstanceId) 'state json round-trip'
    Check ($back.HardwareId -eq 'PCI\VEN_8086&DEV_3165') 'state keeps hardware id'
    Check (-not ($back.InstanceId -eq 'PCI\VEN_8086&DEV_3165&SUBSYS_OTHER')) 'foreign instance id does not match saved'
  } finally {
    Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
  }
  "iwm-bind self-test: $(if ($failed) { 'FAILED' } else { 'ok' })"
  if ($failed) { exit 1 }
  exit 0
}

# --------------------------------------------------------------- runtime fns
function Write-Log([string]$line) {
  $stamp = Get-Date -Format 'yyyy-MM-dd HH:mm:ss'
  "$stamp $line"
  "$stamp $line" | Out-File -FilePath $logFile -Append -Encoding utf8 -ErrorAction SilentlyContinue
}
function Test-Admin {
  ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
    ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}
function Get-IwmCard {
  Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
    Where-Object { Test-IwmInstanceId $_.InstanceId } | Select-Object -First 1
}
function Get-DeviceInf([string]$instanceId) {
  (Get-PnpDeviceProperty -InstanceId $instanceId -KeyName DEVPKEY_Device_DriverInfPath -ErrorAction SilentlyContinue).Data
}
function Get-DeviceService([string]$instanceId) {
  (Get-PnpDeviceProperty -InstanceId $instanceId -KeyName DEVPKEY_Device_Service -ErrorAction SilentlyContinue).Data
}
function Test-ProxyByContent([string]$inf) {
  if (-not $inf) { return $false }
  $full = Resolve-InfPath $inf
  if (-not (Test-Path -LiteralPath $full)) { return $false }
  $text = Get-Content -LiteralPath $full -Raw -ErrorAction SilentlyContinue
  [bool]($text -match '(?i)winawdl_regproxy')
}
function Get-PublishedProxyInf {
  $found = $null
  try {
    $xml = [xml](pnputil /enum-drivers /format xml 2>$null | Out-String)
    $found = $xml.PnpUtil.Driver |
      Where-Object { $_.OriginalName -eq $infName -and $_.ProviderName -eq 'winairdrop project' } |
      Select-Object -First 1 -ExpandProperty DriverName
  } catch { }
  if ($found) { return (Resolve-InfPath $found) }
  Get-ChildItem (Join-Path $env:windir 'INF') -Filter 'oem*.inf' -File -ErrorAction SilentlyContinue |
    ForEach-Object {
      $t = Get-Content -LiteralPath $_.FullName -Raw -ErrorAction SilentlyContinue
      if ($t -match '(?i)winawdl_regproxy') { $_.FullName }
    } | Select-Object -First 1
}
# newdev.dll's UpdateDriverForPlugAndPlayDevices + INSTALLFLAG_FORCE is what
# devcon "update" does: the vendor INF ranks higher, so add-driver alone is not
# enough. Returns $true on success; throws with the Win32 message on failure.
function Invoke-ForceBind([string]$hid, [string]$infFullPath) {
  $full = Resolve-InfPath $infFullPath
  if (-not (Test-Path -LiteralPath $full)) { throw "INF not found: $full" }
  Add-Type -Namespace IwmBind -Name NewDev -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("newdev.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
public static extern bool UpdateDriverForPlugAndPlayDevicesW(System.IntPtr hwnd, string hardwareId, string infPath, uint flags, out bool reboot);
'@ -ErrorAction SilentlyContinue
  $reboot = $false
  $ok = [IwmBind.NewDev]::UpdateDriverForPlugAndPlayDevicesW(
    [IntPtr]::Zero, $hid, $full, 1, [ref]$reboot)
  if (-not $ok) {
    $err = [ComponentModel.Win32Exception]::new(
      [Runtime.InteropServices.Marshal]::GetLastWin32Error()).Message
    throw "force-bind $hid -> $([IO.Path]::GetFileName($full)) failed: $err"
  }
  return $reboot
}
function Show-Card {
  param($Card)
  if (-not $Card) { Write-Log 'No present Intel AC 3165 / AC 3168 (PCI\VEN_8086&DEV_3165 / DEV_24FB) found.'; return }
  $inf = Get-DeviceInf $Card.InstanceId
  $svc = Get-DeviceService $Card.InstanceId
  $problem = (Get-PnpDeviceProperty -InstanceId $Card.InstanceId -KeyName DEVPKEY_Device_ProblemCode -ErrorAction SilentlyContinue).Data
  Write-Log "card:      $($Card.FriendlyName)"
  Write-Log "instance:  $($Card.InstanceId)"
  Write-Log "status:    $($Card.Status) (problem $problem)"
  Write-Log "service:   $svc"
  Write-Log "driver:    $inf"
  if ((Test-ProxyByContent $inf) -or $svc -eq 'WUDFRd') {
    Write-Log 'bound to:  register proxy (--hw-probe can use it)'
  } else {
    Write-Log 'bound to:  vendor driver (not ready for --hw-probe)'
  }
}

# ------------------------------------------------------------------- runtime
if (-not (Test-Admin)) {
  throw "Administrator rights required for -$Action. Right-click PowerShell -> Run as administrator."
}
New-Item -ItemType Directory -Force $state | Out-Null
Write-Log "=== iwm-bind $Action ==="
$card = Get-IwmCard

switch ($Action) {
  'Status' {
    Show-Card $card
    if (Test-Path -LiteralPath $stateFile) {
      $s = Get-Content -LiteralPath $stateFile -Raw | ConvertFrom-Json
      Write-Log "saved vendor driver: $($s.VendorInf) (saved $($s.SavedAt))"
    } else {
      Write-Log 'no saved vendor driver (-Bind has not been run).'
    }
  }

  'Bind' {
    if (-not $card) { throw 'No present Intel AC 3165 / AC 3168 found; nothing to bind.' }
    $hardwareId = Get-HardwareId $card.InstanceId
    $inf = Get-DeviceInf $card.InstanceId
    $svc = Get-DeviceService $card.InstanceId
    if ((Test-ProxyByContent $inf) -or $svc -eq 'WUDFRd') {
      Write-Log 'card is already on the register proxy; nothing to do.'
      Show-Card $card
      return
    }
    if (-not (Test-VendorInfFresh $inf)) {
      throw "current driver '$inf' does not look like a vendor driver; refusing to overwrite the restore point."
    }

    $saved = [pscustomobject]@{
      InstanceId = $card.InstanceId
      HardwareId = (Get-HardwareId $card.InstanceId)
      VendorInf  = $inf
      VendorSvc  = $svc
      SavedAt    = (Get-Date).ToString('o')
    }
    $saved | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath $stateFile -Encoding utf8
    Write-Log "saved vendor driver '$inf' for $($card.InstanceId)"

    $proxyInf = Get-PublishedProxyInf
    if (-not $proxyInf) {
      throw 'Register-proxy INF not in the driver store. Run the nekodrop installer once first (it signs and adds winawdl_regproxy.inf).'
    }
    $text = Get-Content -LiteralPath $proxyInf -Raw -ErrorAction SilentlyContinue
    if ($text -notmatch ('(?i)' + [regex]::Escape($hardwareId) + '(?![0-9A-F])')) {
      throw "$proxyInf does not list $hardwareId; rebuild the driver package from this branch first."
    }
    Write-Log 'WARNING: binding drops Wi-Fi on this PC (card leaves the NDIS stack). Use cable/USB tethering.'
    $reboot = Invoke-ForceBind $hardwareId $proxyInf
    Start-Sleep -Seconds 3
    Show-Card (Get-IwmCard)
    if ($reboot) { Write-Log 'a reboot was requested by Windows.' }
    Write-Log 'Next: nekodrop-radio-iwm.exe 6 --hw-probe   (then -Restore).'
  }

  'Restore' {
    if (-not (Test-Path -LiteralPath $stateFile)) {
      throw 'No saved vendor driver; nothing to restore. (Was -Bind ever run?)'
    }
    $s = Get-Content -LiteralPath $stateFile -Raw | ConvertFrom-Json
    if (-not $card) { throw 'No present Intel AC 3165 / AC 3168 found; cannot restore.' }
    if ($card.InstanceId -ne $s.InstanceId) {
      throw "card mismatch: saved $($s.InstanceId), present $($card.InstanceId). Refusing to bind a foreign driver."
    }
    if (-not (Test-VendorInfFresh $s.VendorInf)) {
      throw "saved driver '$($s.VendorInf)' is not a vendor INF; state file is unusable. Reinstall the Intel driver manually."
    }
    $vendorFull = Resolve-InfPath $s.VendorInf
    if (-not (Test-Path -LiteralPath $vendorFull)) {
      throw "saved vendor driver '$($s.VendorInf)' not found at $vendorFull; reinstall the Intel driver manually."
    }
    Write-Log "restoring vendor driver $($s.VendorInf)"
    $reboot = Invoke-ForceBind $s.HardwareId $vendorFull
    Start-Sleep -Seconds 3
    Show-Card (Get-IwmCard)
    if ($reboot) { Write-Log 'a reboot was requested by Windows.' }
    Remove-Item -LiteralPath $stateFile -Force -ErrorAction SilentlyContinue
    Write-Log 'restore point cleared.'
  }
}
