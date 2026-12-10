<#
.SYNOPSIS
  Runs the headless OBS integration test on Windows, then checks the recorded
  session against the video files. Build first with: scripts\build.ps1 -Tests

.EXAMPLE
  .\run-obs-harness.ps1 -ObsDir "C:\Program Files\obs-studio"
  .\run-obs-harness.ps1 -ObsDir C:\obs -OutputId mp4_output -Ext mp4
#>
param(
    [Parameter(Mandatory)][string]$ObsDir,
    [string]$OutputId = 'ffmpeg_muxer',
    [string]$Ext = 'mkv',
    [int]$Seconds = 17,
    [int]$Segment = 5,
    [string]$Encoder = '',
    [string]$Media = '',
    [int]$MinSegments = 2
)

$ErrorActionPreference = 'Stop'
$pluginDir = Split-Path $PSScriptRoot -Parent
$serverDir = Join-Path (Split-Path (Split-Path $pluginDir -Parent) -Parent) 'server'
$ObsDir = (Resolve-Path $ObsDir).Path

# Run from a local directory; the helper programs OBS starts are looked up
# next to the running executable.
$run = Join-Path $env:LOCALAPPDATA 'gamecap-harness'
if (Test-Path $run) { Remove-Item $run -Recurse -Force }
New-Item -ItemType Directory -Path "$run\plugin\data", "$run\work" | Out-Null
Copy-Item (Join-Path $pluginDir 'dist\obs_harness.exe') $run
Copy-Item (Join-Path $pluginDir 'dist\gamecap.dll') "$run\plugin"
Copy-Item (Join-Path $pluginDir 'data\*') "$run\plugin\data" -Recurse
Copy-Item (Join-Path $ObsDir 'bin\64bit\obs-ffmpeg-mux.exe'), (Join-Path $ObsDir 'bin\64bit\obs-nvenc-test.exe') $run

function Fwd([string]$p) { $p -replace '\\', '/' }

Push-Location (Join-Path $ObsDir 'bin\64bit')
try {
    $ErrorActionPreference = 'Continue'   # the harness logs to stderr too
    & "$run\obs_harness.exe" (Fwd $ObsDir) (Fwd "$run\plugin\gamecap.dll") (Fwd "$run\plugin\data") (Fwd "$run\work") `
        $OutputId $Ext $Seconds $Segment $Encoder (Fwd $Media) 2>&1 |
        ForEach-Object { "$_" } | Where-Object { $_ -match '^\[harness\]|gamecap|rror|fail' }
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
} finally {
    Pop-Location
}
if ($code -ne 0) { throw "obs_harness exited with code $code" }

# The harness saved settings through the plugin's settings source.
$config = Get-ChildItem "$run\work\obs-config" -Recurse -Filter config.json | Select-Object -First 1
if (-not $config) { throw 'settings were not saved to config.json' }
$text = Get-Content $config.FullName -Raw
if ($text -notmatch '"segment_seconds":\s*30' -or $text -notmatch 'example\.test:8080' -or
    $text -notmatch '"token":\s*"gc_harness"' -or $text -notmatch '"nickname":\s*"harness"') {
    throw 'config.json does not contain the saved settings'
}
Write-Host 'settings: saved'

$session = Get-ChildItem "$run\work\data\sessions" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $session) { throw 'no session directory was produced' }
Write-Host "session: $($session.FullName)"
# A Windows-side environment of its own: the repository's .venv may belong
# to another platform when the checkout lives inside WSL.
$env:UV_PROJECT_ENVIRONMENT = Join-Path $env:LOCALAPPDATA 'gamecap-harness-venv'
& uv run --quiet --project $serverDir gamecap-verify $session.FullName --video-dir $session.FullName --expect-segments-min $MinSegments --strict-tail
if ($LASTEXITCODE -ne 0) { throw 'session verification failed' }
