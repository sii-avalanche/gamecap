[CmdletBinding()]
param(
    [Alias('ServerUrl')]
    [string]$BaseUrl,
    [string]$Token,
    [Alias('Nickname')]
    [string]$Contributor,
    [string]$Version = 'latest',
    [string]$PluginRoot = (Join-Path $env:ProgramData 'obs-studio\plugins'),
    [string]$ObsDir = '',
    [switch]$Uninstall
)

$prevErrorAction = $ErrorActionPreference
$prevProgress = $ProgressPreference
$ErrorActionPreference = 'Stop'
$repo = 'sii-avalanche/gamecap'
$defaultBaseUrl = 'http://117.135.59.65:10325'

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
        }
    }
}

function Normalize-BaseUrl([string]$Url) {
    $trimmed = $Url.Trim()
    if (-not $trimmed) { return '' }
    if ($trimmed -notmatch '^[a-zA-Z][a-zA-Z0-9+.-]*://') {
        Write-Warning "BaseUrl '$trimmed' had no scheme; prepending http://"
        $trimmed = "http://$trimmed"
    }
    $uri = $null
    if ($trimmed -match '\s' -or -not [Uri]::TryCreate($trimmed, [UriKind]::Absolute, [ref]$uri) -or ($uri.Scheme -ne 'http' -and $uri.Scheme -ne 'https') -or -not $uri.Host) {
        throw "Invalid -BaseUrl: '$Url'. Expected format: http://host:port"
    }
    return $trimmed.TrimEnd('/')
}

function Resolve-ConfigPath([string]$ObsDirPath) {
    if (-not [string]::IsNullOrWhiteSpace($ObsDirPath)) {
        if ((Test-Path (Join-Path $ObsDirPath 'portable_mode.txt')) -or (Test-Path (Join-Path $ObsDirPath 'obs_portable_mode.txt'))) {
            return Join-Path $ObsDirPath 'config\obs-studio\plugin_config\gamecap\config.json'
        }
    }
    return Join-Path $env:APPDATA 'obs-studio\plugin_config\gamecap\config.json'
}

function Update-GamecapConfig {
    param(
        [string]$ConfigPath,
        [string]$DefaultBaseUrl,
        [bool]$SetBaseUrl,
        [string]$BaseUrlValue,
        [bool]$SetToken,
        [string]$TokenValue,
        [bool]$SetContributor,
        [string]$ContributorValue
    )

    $obj = [ordered]@{}
    if (Test-Path $ConfigPath) {
        $raw = Get-Content -Path $ConfigPath -Raw -Encoding UTF8
        if ($raw -and $raw.Trim()) {
            $parsed = $raw | ConvertFrom-Json
            if ($parsed -isnot [PSCustomObject]) {
                throw "$ConfigPath does not contain a JSON object."
            }
            foreach ($prop in $parsed.PSObject.Properties) {
                $obj[$prop.Name] = $prop.Value
            }
        }
    }

    $changed = $false
    $configuredUrl = $false
    if ($SetBaseUrl) {
        $obj['server_url'] = $BaseUrlValue
        $changed = $true
        $configuredUrl = $true
    } elseif (-not $obj.Contains('server_url') -or [string]::IsNullOrWhiteSpace([string]$obj['server_url'])) {
        $obj['server_url'] = $DefaultBaseUrl
        $changed = $true
        $configuredUrl = $true
    }
    if ($SetToken) {
        $obj['token'] = $TokenValue.Trim()
        $changed = $true
    }
    if ($SetContributor) {
        $obj['nickname'] = $ContributorValue.Trim()
        $changed = $true
    }

    if (-not $changed) { return }

    $cfgDir = Split-Path -Path $ConfigPath -Parent
    New-Item -ItemType Directory -Path $cfgDir -Force | Out-Null

    $json = $obj | ConvertTo-Json -Depth 10
    $tmp = "$ConfigPath.tmp.$PID"
    $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($tmp, $json, $utf8NoBom)
    Move-Item -Path $tmp -Destination $ConfigPath -Force

    if ($configuredUrl) {
        Write-Host "Configured server_url = $($obj['server_url']) in $ConfigPath"
    }
    if ($SetToken) {
        Write-Host "Configured token in $ConfigPath"
    }
    if ($SetContributor) {
        Write-Host "Configured nickname = $($obj['nickname']) in $ConfigPath"
    }
}

function Resolve-ReleaseTag([string]$Repo, [string]$RequestedVersion) {
    if ([string]::IsNullOrWhiteSpace($RequestedVersion) -or $RequestedVersion -eq 'latest') {
        $latestUrl = "https://github.com/$Repo/releases/latest"
        $req = [System.Net.HttpWebRequest]::Create($latestUrl)
        $req.Method = 'GET'
        $req.AllowAutoRedirect = $false
        $req.UserAgent = 'gamecap-installer'
        $resp = $null
        try {
            $resp = $req.GetResponse()
        } catch [System.Net.WebException] {
            if ($_.Exception.Response) {
                $resp = $_.Exception.Response
            } else {
                throw
            }
        }
        try {
            $target = $resp.Headers['Location']
            if (-not $target -and $resp.ResponseUri) {
                $target = $resp.ResponseUri.AbsoluteUri
            }
        } finally {
            $resp.Close()
        }
        if ($target -match '/releases/tag/([^/?#]+)') {
            return $Matches[1]
        }
        throw "Failed to resolve latest release tag from $latestUrl (got '$target')."
    }

    $v = $RequestedVersion.Trim()
    if ($v -notmatch '^v') {
        $v = "v$v"
    }
    return $v
}

function Unblock-Tree([string]$Path) {
    Get-ChildItem -Path $Path -Recurse -File -ErrorAction SilentlyContinue | ForEach-Object {
        try { Unblock-File -Path $_.FullName -ErrorAction SilentlyContinue } catch {}
    }
}

$hasBaseUrl = $PSBoundParameters.ContainsKey('BaseUrl')
$hasToken = $PSBoundParameters.ContainsKey('Token')
$hasContributor = $PSBoundParameters.ContainsKey('Contributor')
$portableMode = -not [string]::IsNullOrWhiteSpace($ObsDir)

$workDir = Join-Path ([System.IO.Path]::GetTempPath()) ("gamecap-install-" + [Guid]::NewGuid().ToString('N'))

try {
    Assert-ObsClosed
    Stop-Uploader

    if ($Uninstall) {
        try {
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
        } catch [System.UnauthorizedAccessException] {
            throw 'Permission denied removing Gamecap from OBS plugins directory. Re-run PowerShell as Administrator.'
        }
        return
    }

    $normalizedBaseUrl = ''
    if ($hasBaseUrl) {
        $normalizedBaseUrl = Normalize-BaseUrl $BaseUrl
    }

    if ($portableMode -and -not (Test-Path $ObsDir)) {
        throw "OBS directory not found: $ObsDir"
    }

    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $ProgressPreference = 'SilentlyContinue'

    $tag = Resolve-ReleaseTag -Repo $repo -RequestedVersion $Version
    $ver = $tag -replace '^v', ''
    $asset = "gamecap-$ver-windows-x64.zip"
    $downloadUrl = "https://github.com/$repo/releases/download/$tag/$asset"

    if ($portableMode) {
        $alreadyInstalled = Test-Path (Join-Path $ObsDir 'obs-plugins\64bit\gamecap.dll')
    } else {
        $alreadyInstalled = Test-Path (Join-Path $PluginRoot 'gamecap')
    }

    if ($alreadyInstalled) {
        Write-Host "Updating Gamecap to $tag..."
    } else {
        Write-Host "Installing Gamecap $tag..."
    }

    New-Item -ItemType Directory -Path $workDir -Force | Out-Null
    $zipPath = Join-Path $workDir $asset
    $extractDir = Join-Path $workDir 'extract'

    Write-Host "Downloading $downloadUrl..."
    Invoke-WebRequest -Uri $downloadUrl -OutFile $zipPath -UseBasicParsing
    Expand-Archive -Path $zipPath -DestinationPath $extractDir -Force

    $srcRoot = Join-Path $extractDir 'gamecap'
    $srcDll = Join-Path $srcRoot 'bin\64bit\gamecap.dll'
    $srcUploader = Join-Path $srcRoot 'bin\64bit\gamecap-uploader.exe'
    $srcData = Join-Path $srcRoot 'data'

    foreach ($required in $srcDll, $srcUploader, $srcData) {
        if (-not (Test-Path $required)) {
            throw "Downloaded archive is missing '$required'."
        }
    }

    try {
        if ($portableMode) {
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
            Write-Host "Installed Gamecap $tag into portable OBS: $ObsDir"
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
            # Allow non-elevated auto-updates even when installed as Administrator.
            try { & icacls $dest /grant '*S-1-5-32-545:(OI)(CI)M' /T /Q 2>$null | Out-Null } catch {}
            Write-Host "Installed Gamecap $tag to $dest"
        }
    } catch [System.UnauthorizedAccessException] {
        throw 'Permission denied writing to OBS plugins directory. Re-run PowerShell as Administrator.'
    }

    $cfgPath = Resolve-ConfigPath $ObsDir
    Update-GamecapConfig `
        -ConfigPath $cfgPath `
        -DefaultBaseUrl $defaultBaseUrl `
        -SetBaseUrl $hasBaseUrl `
        -BaseUrlValue $normalizedBaseUrl `
        -SetToken $hasToken `
        -TokenValue $Token `
        -SetContributor $hasContributor `
        -ContributorValue $Contributor

    Write-Host ''
    Write-Host 'Installation complete.'
    Write-Host 'Next steps:'
    Write-Host '  1. Launch your game, then start OBS Studio.'
    Write-Host '  2. Open Tools -> Gamecap Settings... to select the game and verify your upload settings.'
} finally {
    $ErrorActionPreference = $prevErrorAction
    $ProgressPreference = $prevProgress
    if (Test-Path $workDir) {
        Remove-Item -Path $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}
