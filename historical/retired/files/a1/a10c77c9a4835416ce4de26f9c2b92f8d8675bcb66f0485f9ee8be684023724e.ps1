$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$baseline = (Resolve-Path "$here/../resource-core-hybrid-player-partial-prefix").Path
$manifest = Get-Content "$baseline/input-manifest.json" -Raw | ConvertFrom-Json
$overlay = Get-Content "$baseline/overlay.json" -Raw | ConvertFrom-Json
$runtime = Split-Path (@($overlay.roots | Where-Object name -Like '*/runtime/vk_exec.c')[0].name)
foreach ($file in (Get-ChildItem -File "$here/lane/runtime").Name) {
    $entry = @($overlay.roots | Where-Object name -Like "*/runtime/$file")
    $path = "$here/lane/runtime/$file" -replace '\\', '/'
    if ($entry) {
        if ($entry.Count -ne 1) { throw "Ambiguous archived source $file" }
        $entry[0].'external-contents' = $path
    } else {
        $overlay.roots += @{type='file'; name="$runtime/$file" -replace '\\','/'; 'external-contents'=$path}
    }
}
$fileOverlay = "$here/syntax-overlay.json"
$overlay | ConvertTo-Json -Depth 8 | Set-Content $fileOverlay
foreach ($file in 'nvn_api_cmd.c', 'vk_exec.c', 'vk_exec_draw.c') {
    $command = $manifest.compile.$file
    if (!$command) { $command = $manifest.compile.'vk_exec_draw.c' }
    $clang = $command[0]
    $env:Path = "$(Split-Path $clang);$env:Path"
    $arguments = @('-fsyntax-only', '-ivfsoverlay', $fileOverlay)
    for ($i = [Array]::IndexOf($command, '-std=gnu11'); $i -lt $command.Length; $i++) {
        if ($command[$i] -eq '-o') { $i++; continue }
        $arguments += ($command[$i] -replace 'vk_exec_draw\.c$', $file)
    }
    & $clang @arguments
    if ($LASTEXITCODE -ne 0) { throw "Pinned syntax check failed for $file" }
}
Write-Output 'Pinned diagnostic translation units passed.'
$command = $manifest.compile.'vk_exec_draw.c'
$include = @($command | Where-Object {$_ -cmatch '^-I.+' })
& $clang -std=gnu11 -Wall -Wextra @include -I"$here/lane/runtime" "$here/fixture.c" -o "$here/fixture.exe"
if ($LASTEXITCODE -ne 0) { throw 'Diagnostic fixture compilation failed' }
& "$here/fixture.exe"
if ($LASTEXITCODE -ne 0) { throw 'Diagnostic fixture failed' }
