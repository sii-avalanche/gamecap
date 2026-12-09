<#
.SYNOPSIS
  Installs (or removes) the plugin for the current machine. Close OBS first.

  Files go to %ProgramData%\obs-studio\plugins\gamecap, the per-machine
  plugin location that OBS scans; the OBS install directory is not touched.

.EXAMPLE
  .\install.ps1
  .\install.ps1 -Uninstall
#>
param(
    [string]$PluginRoot = (Join-Path $env:ProgramData 'obs-studio\plugins'),
    [switch]$Uninstall
)

$ErrorActionPreference = 'Stop'
$pluginDir = Split-Path $PSScriptRoot -Parent
$dest = Join-Path $PluginRoot 'gamecap'

if (Get-Process obs64 -ErrorAction SilentlyContinue) {
    throw 'OBS is running. Close it and run this script again.'
}
Get-Process gamecap-uploader -ErrorAction SilentlyContinue | Stop-Process -Force

if ($Uninstall) {
    if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
    Write-Host "Removed $dest (recorded sessions and settings are kept)"
    return
}

$dll = Join-Path $pluginDir 'dist\gamecap.dll'
if (-not (Test-Path $dll)) { throw "Build the plugin first: $dll not found" }
$uploader = Join-Path $pluginDir '..\uploader\dist\gamecap-uploader.exe'

$bin = Join-Path $dest 'bin\64bit'
$data = Join-Path $dest 'data'
New-Item -ItemType Directory -Path $bin, $data -Force | Out-Null
Copy-Item $dll $bin -Force
$pdb = [IO.Path]::ChangeExtension($dll, '.pdb')
if (Test-Path $pdb) { Copy-Item $pdb $bin -Force }
if (Test-Path $uploader) {
    Copy-Item $uploader $bin -Force
} else {
    Write-Warning 'gamecap-uploader.exe not built; sessions will only be stored locally.'
}
Copy-Item (Join-Path $pluginDir 'data\*') $data -Recurse -Force

Write-Host "Installed to $dest"
Write-Host 'Start OBS, then open Tools > "Gamecap Settings" to set the server address.'
