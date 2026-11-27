param([Parameter(Mandatory)][string] $Clang)

$ErrorActionPreference = 'Stop'
$runtime = Join-Path $PSScriptRoot '../resource-path-source-f570764f/runtime'
$members = Get-Content -Raw (Join-Path $PSScriptRoot 'lane/runtime/texture_table_members.inc')
$members.Replace('#include "vk_texture_table.h"', '') | Set-Content -Encoding utf8 (Join-Path $PSScriptRoot 'texture_table_members_under_test.h')
$exe = Join-Path $PSScriptRoot 'check_authored_index.exe'
$env:PATH = (Split-Path $Clang) + ';' + $env:PATH
& $Clang -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -I $runtime (Join-Path $PSScriptRoot 'check_authored_index.c') -o $exe
if ($LASTEXITCODE) { throw "Authored index compiler returned $LASTEXITCODE" }
& $exe
if ($LASTEXITCODE) { throw "Authored index failed with $LASTEXITCODE" }
