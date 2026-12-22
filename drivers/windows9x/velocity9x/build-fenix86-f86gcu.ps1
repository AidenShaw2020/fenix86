[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [string]$BuildId = 'fenix86-f86gcu-dev'
)

$ErrorActionPreference = 'Stop'
if (Test-Path -LiteralPath $WorkDir) {
    throw 'Choose a new work directory for the unpacked Windows 98 driver sources.'
}
if (-not $env:WATCOM) {
    throw 'Set WATCOM to the Open Watcom v2 snapshot directory.'
}

$archive = Join-Path $PSScriptRoot 'velocity9x-wysedos-g5k-src.zip'
$patch = Join-Path $PSScriptRoot 'fenix86-f86gcu.patch'
$wireHeaders = 'wgpu_triangle.h', 'wgpu_rect.h'
Expand-Archive -LiteralPath $archive -DestinationPath $WorkDir
$source = (Resolve-Path -LiteralPath (Join-Path $WorkDir 'velocity9x')).Path

Push-Location -LiteralPath $source
try {
    & git apply --check $patch
    if ($LASTEXITCODE -ne 0) { throw 'The Fenix86 patch does not match the source archive.' }
    & git apply $patch
    if ($LASTEXITCODE -ne 0) { throw 'Could not apply the Fenix86 patch.' }
    foreach ($header in $wireHeaders) {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot "../../../pc/$header") -Destination "include/$header"
    }
    & './scripts/build-ddraw-hal-dll.ps1' -BuildId $BuildId
    & './scripts/build-glide3.ps1' -BuildId $BuildId
} finally {
    Pop-Location
}
