# Builds the Intel 7000-series (iwm) radio scaffold and its offline self-test.
# Stage 3 also stages the parsed firmware container files, but the backend is
# still inactive: this does not make 3165 drive a card.
param([switch]$Clang)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\toolchain.ps1"
$repo = Split-Path $PSScriptRoot -Parent
$tools = Initialize-Toolchain
$compiler = $tools.Cl
if ($Clang) {
  if (-not (Test-Path $tools.ClangCl)) { throw "clang-cl not found at $($tools.ClangCl)" }
  $compiler = $tools.ClangCl
}
$build = "$repo\build\iwmradio"
& $tools.CMake -S "$repo\iwmradio" -B $build -G Ninja "-DCMAKE_MAKE_PROGRAM=$($tools.Ninja)" `
  "-DCMAKE_CXX_COMPILER=$compiler" -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed ($LASTEXITCODE)" }
# TEMP DIAGNOSTIC: emit the full build/test output as annotations so the
# failure is readable from the Checks API. Revert after diagnosis.
function Emit-Lines([string] $path) {
  if (-not (Test-Path -LiteralPath $path)) { return }
  $lines = @(Get-Content -LiteralPath $path)
  if ($lines.Count -gt 60) { $lines = $lines[($lines.Count - 60)..($lines.Count - 1)] }
  foreach ($line in $lines) {
    $s = ([string]$line).TrimEnd()
    if ($s.Length -eq 0) { continue }
    Write-Host "::error::$s"
  }
}
$outLog = Join-Path $build 'iwm-build.out.log'
$errLog = Join-Path $build 'iwm-build.err.log'
& $tools.CMake --build $build > $outLog 2> $errLog
$buildExit = $LASTEXITCODE
Write-Host "::error::BUILD_EXIT=$buildExit"
Emit-Lines $outLog
Emit-Lines $errLog
if ($buildExit -ne 0) { throw "build failed ($buildExit)" }
& "$build\iwm_selftest.exe" > $outLog 2> $errLog
$testExit = $LASTEXITCODE
Write-Host "::error::SELFTEST_EXIT=$testExit"
Emit-Lines $outLog
Emit-Lines $errLog
if ($testExit -ne 0) { throw 'iwm scaffold self-test failed' }

# Stage 3: place the firmware containers next to the daemon. fetch-deps.ps1
# downloads them into third_party\firmware-iwm with pinned SHA-256 hashes.
$fwSrc = Join-Path $repo 'third_party\firmware-iwm'
$fwDst = Join-Path $build 'firmware'
if (Test-Path $fwSrc) {
  New-Item -ItemType Directory -Force $fwDst | Out-Null
  Get-ChildItem $fwSrc -File | Copy-Item -Destination $fwDst -Force
  Get-ChildItem $fwDst -File | Select-Object Name, Length
} else {
  Write-Host 'firmware-iwm not fetched (run fetch-deps.ps1); building parser-only'
}

Get-ChildItem $build -Filter *.exe | Select-Object Name, Length
