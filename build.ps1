# Builds the plugin: pwsh -NoProfile -File build.ps1 [-Verify]. Paths come from local-env.cmake.
param([switch]$Verify)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/cmake/vs.ps1"
$dir = Join-Path $PSScriptRoot ($Verify ? 'build/verify' : 'build/release')
cmake --preset release -S $PSScriptRoot -B $dir "-DINDEXMAPPER_VERIFY=$($Verify ? 'ON' : 'OFF')"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cmake --build $dir
exit $LASTEXITCODE
