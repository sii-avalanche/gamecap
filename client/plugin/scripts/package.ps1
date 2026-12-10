<#
.SYNOPSIS
  Packs the built plugin and uploader into a zip that can be installed on
  another machine without this repository or any build tools.

  Build first:  build.ps1, and the uploader (go build / wsl-go.sh build).
#>
$ErrorActionPreference = 'Stop'
$pluginDir = Split-Path $PSScriptRoot -Parent
$repoRoot = Split-Path (Split-Path $pluginDir -Parent) -Parent
$dist = Join-Path $pluginDir 'dist'
$dll = Join-Path $dist 'gamecap.dll'
$uploader = Join-Path $pluginDir '..\uploader\dist\gamecap-uploader.exe'
$readmeEn = Join-Path $repoRoot 'README.md'
$readmeZh = Join-Path $repoRoot 'README.zh-CN.md'
$installPs1 = Join-Path $pluginDir 'scripts\release\install.ps1'
$installBat = Join-Path $pluginDir 'scripts\release\install.bat'
foreach ($f in $dll, $uploader, $readmeEn, $readmeZh, $installPs1, $installBat) {
    if (-not (Test-Path $f)) { throw "$f not found; build it first" }
}

$versionLine = Select-String -Path (Join-Path $pluginDir 'src\obs\version.h') -Pattern 'GAMECAP_VERSION "(.+)"'
$version = $versionLine.Matches[0].Groups[1].Value

# Stage locally: Compress-Archive is unreliable on network (WSL) paths.
$stage = Join-Path $env:TEMP "gamecap-package-$version"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
$bin = Join-Path $stage 'gamecap\bin\64bit'
$data = Join-Path $stage 'gamecap\data'
New-Item -ItemType Directory -Path $bin, $data | Out-Null
Copy-Item $dll, $uploader $bin
Copy-Item (Join-Path $pluginDir 'data\*') $data -Recurse
Copy-Item (Join-Path $pluginDir 'scripts\INSTALL.txt') $stage
Copy-Item $readmeEn, $readmeZh, $installPs1, $installBat $stage

$zipName = "gamecap-$version-windows-x64.zip"
$zipLocal = Join-Path $env:TEMP $zipName
if (Test-Path $zipLocal) { Remove-Item $zipLocal -Force }
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zipLocal
Copy-Item $zipLocal (Join-Path $dist $zipName) -Force
Remove-Item $stage -Recurse -Force
Remove-Item $zipLocal -Force
Write-Host "Packaged $(Join-Path $dist $zipName)"
