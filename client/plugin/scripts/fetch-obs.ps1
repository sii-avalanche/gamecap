<#
.SYNOPSIS
  Downloads and unpacks an official OBS Studio release, for machines that
  have no OBS installed (CI). The result can be passed to build.ps1 -ObsDir.

.EXAMPLE
  .\fetch-obs.ps1 -Version 33.0.3 -OutDir C:\obs
#>
param(
    [Parameter(Mandatory)][string]$Version,
    [Parameter(Mandatory)][string]$OutDir
)

$ErrorActionPreference = 'Stop'
if (Test-Path (Join-Path $OutDir 'bin\64bit\obs.dll')) {
    Write-Host "OBS already present at $OutDir"
    return
}
$zip = Join-Path $env:TEMP "obs-$Version.zip"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$ProgressPreference = 'SilentlyContinue'
# Releases before 31.1 were x64 only and did not carry the architecture in
# the file name.
$downloaded = $false
foreach ($name in "OBS-Studio-$Version-Windows-x64.zip", "OBS-Studio-$Version-Windows.zip") {
    $url = "https://github.com/obsproject/obs-studio/releases/download/$Version/$name"
    Write-Host "Downloading $url"
    try {
        Invoke-WebRequest -Uri $url -OutFile $zip -UseBasicParsing
        $downloaded = $true
        break
    } catch {
        Write-Host "  not available: $($_.Exception.Message)"
    }
}
if (-not $downloaded) { throw "no Windows x64 archive found for OBS $Version" }
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
& tar.exe -xf $zip -C $OutDir
if ($LASTEXITCODE -ne 0) { throw 'extraction failed' }
Remove-Item $zip
if (-not (Test-Path (Join-Path $OutDir 'bin\64bit\obs.dll'))) { throw "unexpected archive layout in $OutDir" }
Write-Host "OBS $Version unpacked to $OutDir"
