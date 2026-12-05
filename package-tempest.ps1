# Packs tempest\ (the Lua mod for the official Tempest Scripting runtime) into
# dist\perftweaks.tempest: a zip with a CHECKSUMS file, the Tempest.CLI `mod pack`
# format. The CLI refuses unsigned packages that contain Lua, so pass -Key (or set
# TEMPEST_SIGNING_KEY) and -Cli (the Tempest.CLI project folder) to sign it.
param(
    [string]$Out = (Join-Path $PSScriptRoot 'dist'),
    [string]$Key = $env:TEMPEST_SIGNING_KEY,
    [string]$Cli = (Join-Path $PSScriptRoot '..\_upstream\Tempest\Tempest.CLI')
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

$src = Join-Path $PSScriptRoot 'tempest'
New-Item -ItemType Directory -Force $Out | Out-Null
$stage = Join-Path $Out 'perftweaks'
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
Copy-Item $src $stage -Recurse

$files = Get-ChildItem $stage -Recurse -File | Where-Object { $_.Name -notin 'CHECKSUMS', 'CHECKSUMS.asc' } |
    ForEach-Object { [IO.Path]::GetRelativePath($stage, $_.FullName).Replace('\', '/') } | Sort-Object -CaseSensitive
$lines = foreach ($rel in $files) {
    $hash = (Get-FileHash -Algorithm SHA256 (Join-Path $stage $rel)).Hash.ToLowerInvariant()
    "$hash $rel"
}
[IO.File]::WriteAllText((Join-Path $stage 'CHECKSUMS'), ($lines -join "`n"))

$zip = Join-Path $Out 'perftweaks.tempest'
if (Test-Path $zip) { Remove-Item -Force $zip }
$archive = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    foreach ($f in Get-ChildItem $stage -Recurse -File) {
        $rel = [IO.Path]::GetRelativePath($stage, $f.FullName).Replace('\', '/')
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $f.FullName, $rel, 'Optimal') | Out-Null
    }
} finally {
    $archive.Dispose()
}
Write-Host "packed $zip"

if ($Key) {
    if (-not (Test-Path $Key)) { throw "signing key $Key not found" }
    if (-not (Test-Path $Cli)) { throw "Tempest.CLI project not found at $Cli (pass -Cli)" }
    dotnet run --project $Cli -- mod sign $zip --key $Key
    if ($LASTEXITCODE -ne 0) { throw "signing failed ($LASTEXITCODE)" }
    Write-Host "signed $zip"
} else {
    Write-Warning 'unsigned: the Tempest CLI will not install it (pass -Key or set TEMPEST_SIGNING_KEY)'
}
