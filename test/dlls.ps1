# Builds and runs the analysis over a folder of DLLs, or over dlls_cases.cpp: pwsh -NoProfile -File test/dlls.ps1 [folder] [name]. Needs a build of the plugin, for Zydis
param([string]$Folder, [string]$Name)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/../cmake/vs.ps1"
$root = Split-Path $PSScriptRoot; $out = "$root/build/test"; New-Item -ItemType Directory -Force $out | Out-Null
$kit = Get-ChildItem "$root/build/*/vcpkg_installed/x64-windows-static-md" | Where-Object { Test-Path "$_/lib/Zydis.lib" } | Select-Object -First 1
cl /nologo /std:c++latest /EHsc /O2 /W4 /MD /DZYDIS_STATIC_BUILD /DZYCORE_STATIC_BUILD /external:I "$kit/include" /external:W0 "/Fo$out/" "/Fe$out/dlls_test.exe" "$PSScriptRoot/dlls_test.cpp" "$root/src/Dlls.cpp" "$kit/lib/Zydis.lib" "$kit/lib/Zycore.lib"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
if (!$Folder) {  # the cases: every use that cannot be answered is to be found
    New-Item -ItemType Directory -Force "$out/cases" | Out-Null
    cl /nologo /std:c++latest /EHsc /O2 /MD /LD "/Fo$out/cases/" "/Fe$out/cases/cases.dll" "$PSScriptRoot/dlls_cases.cpp" | Out-Host
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    $all = & "$out/dlls_test.exe" "$out/cases" cases
    $all
    if (!($all -match 'original 9 .* list 1 shown 5 pair 2 .* UNKNOWN 29 .*missed 0')) { throw 'Not all cases are found.' }
    foreach ($vr in @(1, 'position 3 .* list 11 .* hand 1 UNKNOWN 2 '), @(2, 'list 0 .* UNKNOWN 1 ')) {  # Skyrim VR, and SkyrimVRESL's lists where they cannot be followed
        cl /nologo /std:c++latest /EHsc /O2 /MD /LD "/DCASES_VR=$($vr[0])" "/Fo$out/cases/" "/Fe$out/cases/vr$($vr[0]).dll" "$PSScriptRoot/dlls_cases.cpp" kernel32.lib | Out-Host
        if ($LASTEXITCODE) { exit $LASTEXITCODE }
        $env:VR = 1; $all = & "$out/dlls_test.exe" "$out/cases" "vr$($vr[0])"; $env:VR = $null
        $all
        if (!($all -match $vr[1])) { throw 'Not all cases of Skyrim VR are found.' }
    }
    exit 0
}
if ($Name) { & "$out/dlls_test.exe" $Folder $Name } else { & "$out/dlls_test.exe" $Folder }
exit $LASTEXITCODE
