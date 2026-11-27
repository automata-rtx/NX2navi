$ErrorActionPreference = 'Stop'
$msvc = 'C:/Program Files/Microsoft Visual Studio/2022/Professional/VC/Tools/MSVC/14.44.35207'
$sdk = 'C:/Program Files (x86)/Windows Kits/10'
$sdkVersion = '10.0.26100.0'
$env:INCLUDE = "$msvc/include;$sdk/Include/$sdkVersion/ucrt;$sdk/Include/$sdkVersion/shared;$sdk/Include/$sdkVersion/um"
$env:LIB = "$msvc/lib/x64;$sdk/Lib/$sdkVersion/ucrt/x64;$sdk/Lib/$sdkVersion/um/x64"

function Slice-Source([string]$source, [string]$begin, [string]$end) {
    $start = $source.IndexOf($begin)
    if ($start -lt 0) { throw "Missing source boundary $begin" }
    $stop = $source.IndexOf($end, $start)
    if ($stop -lt 0) { throw "Missing source boundary $end" }
    return $source.Substring($start, $stop - $start)
}

Push-Location $PSScriptRoot
try {
    foreach ($candidate in 0, 1) {
        $source = if ($candidate) { 'lane/runtime' } else { '../resource-core-hybrid-field-replay/inputs/runtime' }
        $publication = Get-Content "$source/vk_texture_uses.h" -Raw
        $begin = if ($candidate) { 'static TextureUseBatch *texture_publication_use_locked(' } else { 'static void texture_publication_use_locked(' }
        Slice-Source $publication $begin 'static void texture_use_nodes_cancel(' |
            Set-Content publication-under-test.inc -Encoding utf8

        $history = Get-Content "$source/vk_native_effect_history.inc" -Raw
        $order = Get-Content "$source/vk_native_output_order.inc" -Raw
        @(
            Slice-Source $history 'enum { NATIVE_EFFECT_HISTORY' '#include "vk_native_output_order.inc"'
            Slice-Source $order 'enum { NATIVE_OUTPUT_WATCHES' 'int vk_native_output_watch('
            Slice-Source $order 'static void native_output_unbounded(' 'void vk_native_output_revoke('
            Slice-Source $history 'void vk_native_effect_publish(' 'void vk_native_effect_unordered('
        ) | Set-Content declares-under-test.inc -Encoding utf8

        & "$msvc/bin/Hostx64/x64/cl.exe" /nologo /std:c11 /O2 "/DCANDIDATE=$candidate" /Fe:check_binding.exe check_binding.c
        if ($LASTEXITCODE -ne 0) { throw "Fixture compilation failed (candidate=$candidate)" }
        & ./check_binding.exe
        if ($LASTEXITCODE -ne 0) { throw "Fixture failed (candidate=$candidate)" }
    }
} finally {
    Pop-Location
}
