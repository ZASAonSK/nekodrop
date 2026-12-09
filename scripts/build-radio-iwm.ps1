# Builds the Intel 7000-series (iwm) radio scaffold and its offline self-test.
# No firmware is copied: the 3165 backend cannot drive a card yet.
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
& $tools.CMake --build $build
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
& "$build\iwm_selftest.exe"
if ($LASTEXITCODE -ne 0) { throw 'iwm scaffold self-test failed' }
Get-ChildItem $build -Filter *.exe | Select-Object Name, Length
