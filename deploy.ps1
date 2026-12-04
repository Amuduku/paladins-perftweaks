# Installs mod\ into Paladins\mods\perftweaks. scale.ini and perf\ (profiles, autoload)
# left in mods\skinchanger by the skinchanger builds that carried this panel move over
# when perftweaks has none yet.
param([string]$Game = 'C:\Program Files (x86)\Steam\steamapps\common\Paladins')
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$mods = Join-Path $Game 'mods'
$dst = Join-Path $mods 'perftweaks'
if (-not (Test-Path 'mod\native\perftweaks.dll')) { throw 'mod\native\perftweaks.dll missing: run build.ps1 first' }
New-Item -ItemType Directory -Force $dst | Out-Null

foreach ($d in 'scripts', 'native') {
    New-Item -ItemType Directory -Force (Join-Path $dst $d) | Out-Null
    Copy-Item "mod\$d\*" (Join-Path $dst $d) -Recurse -Force
}
Copy-Item 'mod\manifest.toml' $dst -Force

$old = Join-Path $mods 'skinchanger'
foreach ($item in 'scale.ini', 'perf') {
    $src = Join-Path $old $item
    $to = Join-Path $dst $item
    if ((Test-Path $src) -and -not (Test-Path $to)) {
        Move-Item $src $to
        Write-Host "moved $src -> $to"
    }
}
Write-Host "installed $dst"
