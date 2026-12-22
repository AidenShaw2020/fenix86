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
    if ($IsLinux) {
        # Only adapt host tools in the freshly extracted HAL and Glide recipes.
        foreach ($file in 'common.ps1','build-ddraw-hal-dll.ps1','build-glide3.ps1') {
            $path = Join-Path $source "scripts/$file"
            $body = [IO.File]::ReadAllText($path)
            $body = $body -replace 'binnt(64)?[\\/](w\w+)\.exe','binl64/$2'
            $body = $body -replace '(?im)^\$env:Path = .*',''
            $body = $body -replace '(?im)^\$env:INCLUDE = .*',''
            $body = $body.Replace("= 'Legacy'", "= 'Standard'")
            $body = $body.Replace('GetFileNameWithoutExtension($relative)', 'GetFileNameWithoutExtension($relative.Replace("\","/"))')
            $body = $body.Replace('$info = [Diagnostics.FileVersionInfo]::GetVersionInfo($Image)', '& python3 -c "import pefile,sys; p=pefile.PE(sys.argv[1]); sys.exit(0 if any(t.entries.get(b''FileVersion'') for g in p.FileInfo for b in g for t in getattr(b,''StringTable'',[])) else 1)" $Image')
            $body = $body.Replace('if ([string]::IsNullOrEmpty($info.FileVersion)) {','if ($LASTEXITCODE) {')
            [IO.File]::WriteAllText($path, $body)
        }
        $env:INCLUDE = "$env:WATCOM/h/nt/directx:$env:WATCOM/h:$env:WATCOM/h/nt"
    }
    & './scripts/build-ddraw-hal-dll.ps1' -BuildId $BuildId
    & './scripts/build-glide3.ps1' -BuildId $BuildId
} finally {
    Pop-Location
}
