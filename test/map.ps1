# Builds and runs the offline check: pwsh -NoProfile -File test/map.ps1
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../cmake/vs.ps1"
$root = Split-Path $PSScriptRoot; $out = "$root/build/test"; New-Item -ItemType Directory -Force $out | Out-Null
cl /nologo /std:c++latest /EHsc /O2 /W4 "/Fo$out/" "/Fe$out/map_test.exe" "$PSScriptRoot/map_test.cpp" "$root/src/Map.cpp"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$out/map_test.exe"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cl /nologo /std:c++latest /EHsc /O2 /W4 "/I$root/src" "/Fo$out/" "/Fe$out/named_test.exe" "$PSScriptRoot/named_test.cpp" "$root/src/Named.cpp" "$root/src/Map.cpp"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
& "$out/named_test.exe" "$out/named"
exit $LASTEXITCODE
