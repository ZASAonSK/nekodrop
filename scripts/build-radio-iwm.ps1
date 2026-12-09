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
$buildLog = Join-Path $build 'iwm-build.log'
& $tools.CMake --build $build 2> $buildLog
$buildExit = $LASTEXITCODE
if (Test-Path $buildLog) {
  Get-Content -LiteralPath $buildLog | ForEach-Object {
    $line = [string]$_
    if ($line -match '(?i)error C\d+|fatal error|error:|FAILED:|undefined reference') {
      Write-Host "::error::$line"
    }
  }
}
if ($buildExit -ne 0) { throw "build failed ($buildExit)" }
& "$build\iwm_selftest.exe" 2> $buildLog
$testExit = $LASTEXITCODE
if (Test-Path $buildLog) {
  Get-Content -LiteralPath $buildLog | ForEach-Object {
    $line = [string]$_
    if ($line -match '(?i)^FAIL:|error:') { Write-Host "::error::$line" }
  }
}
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
