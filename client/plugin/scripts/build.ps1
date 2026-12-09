<#
.SYNOPSIS
  Builds gamecap.dll (and optionally the test programs) with MSVC.

.EXAMPLE
  .\build.ps1                 # plugin only
  .\build.ps1 -Tests          # plugin + core tests + headless OBS harness
#>
param(
    [string]$ObsDir,
    [switch]$Tests,
    [switch]$DebugBuild
)

$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\vsenv.ps1"

$pluginDir = Split-Path $PSScriptRoot -Parent
$sdk = Join-Path $pluginDir '.deps\obs-sdk'
if (-not (Test-Path (Join-Path $sdk 'lib\obs.lib'))) {
    & "$PSScriptRoot\setup-sdk.ps1" -ObsDir $ObsDir
}
Import-VsEnv

# Compile in a local directory: the MSVC tools are slow and occasionally
# unreliable when writing to network paths (the repo may live inside WSL).
$obj = Join-Path $env:LOCALAPPDATA 'gamecap-build'
New-Item -ItemType Directory -Path $obj -Force | Out-Null
$dist = Join-Path $pluginDir 'dist'
New-Item -ItemType Directory -Path $dist -Force | Out-Null

$common = @(
    # /MT: link the C++ runtime statically so the plugin does not depend on
    # which Visual C++ redistributable the target machine happens to have.
    '/nologo', '/std:c++17', '/EHsc', '/W3', '/utf-8', '/MT', '/Zi',
    '/DUNICODE', '/D_UNICODE', '/D_CRT_SECURE_NO_WARNINGS',
    "/I$(Join-Path $sdk 'include')"
)
if ($DebugBuild) { $common += '/Od' } else { $common += '/O2', '/DNDEBUG' }

function Invoke-Cl([string[]]$Sources, [string]$Out, [string[]]$Extra, [string[]]$LinkArgs) {
    $name = [IO.Path]::GetFileNameWithoutExtension($Out)
    $objDir = Join-Path $obj $name
    New-Item -ItemType Directory -Path $objDir -Force | Out-Null
    $outLocal = Join-Path $obj ([IO.Path]::GetFileName($Out))
    $clArgs = $common + $Extra + @("/Fo$objDir\", "/Fd$objDir\$name.pdb") + $Sources +
        @('/link', '/DEBUG', "/OUT:$outLocal", "/IMPLIB:$objDir\$name.lib") + $LinkArgs
    & cl.exe @clArgs
    if ($LASTEXITCODE -ne 0) { throw "build of $name failed" }
    Copy-Item $outLocal $Out -Force
    $pdb = [IO.Path]::ChangeExtension($outLocal, '.pdb')
    if (Test-Path $pdb) { Copy-Item $pdb ([IO.Path]::ChangeExtension($Out, '.pdb')) -Force }
}

$src = Join-Path $pluginDir 'src'
$coreSources = Get-ChildItem (Join-Path $src 'core') -Filter *.cpp | ForEach-Object FullName
$winSources = Get-ChildItem (Join-Path $src 'win') -Filter *.cpp | ForEach-Object FullName
$obsSources = Get-ChildItem (Join-Path $src 'obs') -Filter *.cpp | ForEach-Object FullName
$obsLibs = @(
    (Join-Path $sdk 'lib\obs.lib'), (Join-Path $sdk 'lib\obs-frontend-api.lib'),
    'user32.lib', 'shell32.lib', 'kernel32.lib', 'dwmapi.lib'
)

Invoke-Cl -Sources ($coreSources + $winSources + $obsSources) -Out (Join-Path $dist 'gamecap.dll') `
    -Extra @('/LD') -LinkArgs $obsLibs
Write-Host "Built $(Join-Path $dist 'gamecap.dll')"

if ($Tests) {
    $testDir = Join-Path $pluginDir 'tests'
    Invoke-Cl -Sources (@((Join-Path $testDir 'core_tests.cpp')) + $coreSources) `
        -Out (Join-Path $dist 'core_tests.exe') -Extra @() -LinkArgs @()
    Invoke-Cl -Sources @((Join-Path $testDir 'obs_harness.cpp')) `
        -Out (Join-Path $dist 'obs_harness.exe') -Extra @() -LinkArgs @((Join-Path $sdk 'lib\obs.lib'))
    Write-Host 'Built tests'
}
