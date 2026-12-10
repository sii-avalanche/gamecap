<#
.SYNOPSIS
  Idempotent installer/uninstaller for Gamecap OBS Studio plugin (Windows).

.DESCRIPTION
  Installs Gamecap from the extracted release archive into OBS Studio's
  per-machine plugins folder (%ProgramData%\obs-studio\plugins\gamecap) or
  into a portable OBS installation (-ObsDir). Safe to run repeatedly.

.EXAMPLE
  .\install.ps1
  .\install.ps1 -ServerUrl http://192.168.1.10:8080
  .\install.ps1 -ObsDir "D:\Portable\OBS Studio"
  .\install.ps1 -Uninstall
#>
[CmdletBinding()]
param(
    [string]$PluginRoot = (Join-Path $env:ProgramData 'obs-studio\plugins'),
    [string]$ObsDir = '',
    [string]$ServerUrl = '',
    [switch]$Uninstall
)

$ErrorActionPreference = 'Stop'

function Assert-ObsClosed {
    $obs = Get-Process -Name 'obs64', 'obs32' -ErrorAction SilentlyContinue
    if ($obs) {
        throw 'OBS Studio is currently running. Please close OBS completely and run this script again.'
    }
}

function Stop-Uploader {
    $procs = @(Get-Process -Name 'gamecap-uploader' -ErrorAction SilentlyContinue)
    if ($procs.Count -eq 0) { return }
    Write-Host 'Stopping running gamecap-uploader process...'
    foreach ($p in $procs) {
        try {
            Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
            Wait-Process -Id $p.Id -Timeout 5 -ErrorAction SilentlyContinue
        } catch {
            # Ignore if process already exited.
        }
    }
}

function Normalize-ServerUrl([string]$Url) {
    $trimmed = $Url.Trim().TrimEnd('/')
    if (-not $trimmed) { return '' }
    if ($trimmed -notmatch '^https?://') {
        Write-Warning "ServerUrl '$trimmed' had no scheme; prepending http://"
        $trimmed = "http://$trimmed"
    }
    $uri = $null
    if (-not [Uri]::TryCreate($trimmed, [UriKind]::Absolute, [ref]$uri) -or ($uri.Scheme -ne 'http' -and $uri.Scheme -ne 'https') -or -not $uri.Host) {
        throw "Invalid -ServerUrl: '$Url'. Expected format: http://host:port"
    }
    return $trimmed
}

function Update-ServerUrlConfig([string]$Url) {
    $normalized = Normalize-ServerUrl $Url
    $cfgDir = Join-Path $env:APPDATA 'obs-studio\plugin_config\gamecap'
    $cfgPath = Join-Path $cfgDir 'config.json'
    New-Item -ItemType Directory -Path $cfgDir -Force | Out-Null

    $obj = [ordered]@{}
    if (Test-Path $cfgPath) {
        $raw = Get-Content -Path $cfgPath -Raw -Encoding UTF8
        if ($raw -and $raw.Trim()) {
            $parsed = $raw | ConvertFrom-Json
            foreach ($prop in $parsed.PSObject.Properties) {
                $obj[$prop.Name] = $prop.Value
            }
        }
    }
    $obj['server_url'] = $normalized

    $json = $obj | ConvertTo-Json -Depth 10
    $tmp = "$cfgPath.tmp.$PID"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($tmp, $json, $utf8NoBom)
    Move-Item -Path $tmp -Destination $cfgPath -Force
    Write-Host "Configured server_url = $normalized in $cfgPath"
}

function Unblock-Tree([string]$Path) {
    Get-ChildItem -Path $Path -Recurse -File -ErrorAction SilentlyContinue | ForEach-Object {
        try { Unblock-File -Path $_.FullName -ErrorAction SilentlyContinue } catch {}
    }
}

Assert-ObsClosed
Stop-Uploader

$portableMode = -not [string]::IsNullOrWhiteSpace($ObsDir)

if ($Uninstall) {
    if ($portableMode) {
        $binDir = Join-Path $ObsDir 'obs-plugins\64bit'
        $dataDir = Join-Path $ObsDir 'data\obs-plugins\gamecap'
        foreach ($f in 'gamecap.dll', 'gamecap.pdb', 'gamecap-uploader.exe') {
            $p = Join-Path $binDir $f
            if (Test-Path $p) { Remove-Item -Path $p -Force }
        }
        if (Test-Path $dataDir) { Remove-Item -Path $dataDir -Recurse -Force }
        Write-Host "Removed Gamecap from portable OBS at $ObsDir (settings and recordings kept)."
    } else {
        $dest = Join-Path $PluginRoot 'gamecap'
        if (Test-Path $dest) {
            Remove-Item -Path $dest -Recurse -Force
            Write-Host "Removed $dest (settings and recordings kept)."
        } else {
            Write-Host "Gamecap is not installed at $dest (nothing to remove)."
        }
    }
    exit 0
}

$srcRoot = Join-Path $PSScriptRoot 'gamecap'
$srcDll = Join-Path $srcRoot 'bin\64bit\gamecap.dll'
$srcUploader = Join-Path $srcRoot 'bin\64bit\gamecap-uploader.exe'
$srcData = Join-Path $srcRoot 'data'

foreach ($required in $srcDll, $srcUploader, $srcData) {
    if (-not (Test-Path $required)) {
        throw "Missing '$required'. Please extract the entire release zip archive before running this script."
    }
}

if ($portableMode) {
    if (-not (Test-Path $ObsDir)) {
        throw "OBS directory not found: $ObsDir"
    }
    $binDest = Join-Path $ObsDir 'obs-plugins\64bit'
    $dataDest = Join-Path $ObsDir 'data\obs-plugins\gamecap'
    New-Item -ItemType Directory -Path $binDest -Force | Out-Null
    Copy-Item -Path (Join-Path $srcRoot 'bin\64bit\*') -Destination $binDest -Force

    $dataTmp = "$dataDest.tmp.$PID"
    if (Test-Path $dataTmp) { Remove-Item -Path $dataTmp -Recurse -Force }
    try {
        Copy-Item -Path $srcData -Destination $dataTmp -Recurse -Force
        if (Test-Path $dataDest) { Remove-Item -Path $dataDest -Recurse -Force }
        Move-Item -Path $dataTmp -Destination $dataDest -Force
    } finally {
        if (Test-Path $dataTmp) { Remove-Item -Path $dataTmp -Recurse -Force }
    }
    foreach ($f in 'gamecap.dll', 'gamecap-uploader.exe') {
        $p = Join-Path $binDest $f
        if (Test-Path $p) {
            try { Unblock-File -Path $p -ErrorAction SilentlyContinue } catch {}
        }
    }
    Unblock-Tree $dataDest
    Write-Host "Installed Gamecap into portable OBS: $ObsDir"
} else {
    New-Item -ItemType Directory -Path $PluginRoot -Force | Out-Null
    $dest = Join-Path $PluginRoot 'gamecap'
    $tmp = "$dest.tmp.$PID"
    if (Test-Path $tmp) { Remove-Item -Path $tmp -Recurse -Force }
    try {
        Copy-Item -Path $srcRoot -Destination $tmp -Recurse -Force
        Unblock-Tree $tmp
        if (Test-Path $dest) { Remove-Item -Path $dest -Recurse -Force }
        Move-Item -Path $tmp -Destination $dest -Force
    } finally {
        if (Test-Path $tmp) { Remove-Item -Path $tmp -Recurse -Force }
    }
    try { & icacls $dest /grant '*S-1-5-32-545:(OI)(CI)M' /T /Q 2>$null | Out-Null } catch {}
    Write-Host "Installed Gamecap to $dest"
}

if (-not [string]::IsNullOrWhiteSpace($ServerUrl)) {
    Update-ServerUrlConfig $ServerUrl
}

Write-Host ''
Write-Host 'Installation complete.'
Write-Host 'Next steps:'
Write-Host '  1. Launch your game, then start OBS Studio.'
Write-Host '  2. Open Tools -> Gamecap Settings... to select the game and verify the Server address.'
