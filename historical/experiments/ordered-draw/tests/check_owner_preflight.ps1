$ErrorActionPreference = 'Stop'
$lane = Split-Path -Parent $PSScriptRoot
$overlay = Join-Path $lane 'objects/overlay.json'
$includes = (Get-Content -Raw -LiteralPath $overlay | ConvertFrom-Json).roots
$registry = $includes | Where-Object { $_.name.EndsWith('/runtime/resource_core_registry.h') }
$runtime = Split-Path -Parent $registry.name
$clang = 'C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe'
$env:PATH = "$(Split-Path -Parent $clang);$env:PATH"
Add-Type -Namespace OrderedDraw -Name LoaderMode -MemberDefinition '[DllImport("kernel32.dll")] public static extern uint SetErrorMode(uint uMode);'
[void][OrderedDraw.LoaderMode]::SetErrorMode(0x8003)
$fixture = Join-Path $PSScriptRoot 'owner_preflight.c'
$test = Join-Path $lane 'compiled/owner_preflight.exe'
& $clang -std=gnu17 -O2 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-trap=undefined -ivfsoverlay $overlay -I $runtime $fixture -o $test
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $test
exit $LASTEXITCODE
