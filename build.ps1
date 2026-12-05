# Builds mod/native/perftweaks.dll (Performance panel + scale command) with MSVC x64.
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { throw 'vswhere.exe not found (Visual Studio installer missing)' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'no Visual Studio with the x64 C++ tools found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
cmd /c "`"$vcvars`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { throw 'cl.exe not on PATH after vcvars64' }

$obj = Join-Path $PSScriptRoot 'build'
$out = Join-Path $PSScriptRoot 'mod\native'
if (Test-Path $obj) { Remove-Item -Recurse -Force $obj }
New-Item -ItemType Directory -Force $obj, $out | Out-Null

$common = @('/nologo', '/std:c++17', '/EHsc', '/MD', '/O2', '/utf-8', '/c', '/DIMGUI_USE_WCHAR32',
            '/Isdk\include', '/Ithird_party\imgui', "/Fo$obj\")

$own = @(Get-ChildItem src -Filter *.cpp | ForEach-Object { $_.FullName })
& cl.exe @common '/W4' '/WX' @own
if ($LASTEXITCODE -ne 0) { throw "compiling src failed ($LASTEXITCODE)" }

# Standalone host (self-hosting path): needs /EHa because its Present / detour /
# pump code mixes __try/__except with C++ objects in the same function.
$saCommon = @($common | ForEach-Object { if ($_ -eq '/EHsc') { '/EHa' } else { $_ } }) + '/D_CRT_SECURE_NO_WARNINGS'
$sa = @(Get-ChildItem src\standalone -Filter *.cpp | ForEach-Object { $_.FullName })
& cl.exe @saCommon '/W4' '/WX' @sa
if ($LASTEXITCODE -ne 0) { throw "compiling standalone failed ($LASTEXITCODE)" }

$im = @('imgui', 'imgui_draw', 'imgui_tables', 'imgui_widgets') | ForEach-Object { "third_party\imgui\$_.cpp" }
& cl.exe @common '/W0' @im
if ($LASTEXITCODE -ne 0) { throw "compiling imgui failed ($LASTEXITCODE)" }

$objs = @(Get-ChildItem $obj -Filter *.obj | ForEach-Object { $_.FullName })
& cl.exe /nologo /LD /MD @objs "/Fe:$out\perftweaks.dll" "/Fo$obj\" user32.lib d3d11.lib dxgi.lib gdi32.lib
if ($LASTEXITCODE -ne 0) { throw "linking failed ($LASTEXITCODE)" }
Remove-Item -Recurse -Force $obj
Remove-Item -Force "$out\perftweaks.lib", "$out\perftweaks.exp" -ErrorAction SilentlyContinue
Write-Host "built $out\perftweaks.dll"
