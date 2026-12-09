# Dot-source this file to import the MSVC x64 build environment into the
# current PowerShell session:  . "$PSScriptRoot\vsenv.ps1"; Import-VsEnv

function Import-VsEnv {
    $env:VSLANG = '1033' # English compiler messages regardless of the UI language
    if (Get-Command cl.exe -ErrorAction SilentlyContinue) { return }

    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        throw 'vswhere.exe not found. Install Visual Studio or the Build Tools with the C++ workload.'
    }
    $vsPath = & $vswhere -latest -prerelease -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath |
        Select-Object -First 1
    if (-not $vsPath) { throw 'No Visual Studio installation with the C++ x64 toolset was found.' }

    $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found under $vsPath" }

    # cmd.exe cannot use a UNC working directory, so run it from a local one.
    Push-Location $env:SystemRoot
    try {
        $lines = & cmd.exe /d /c "`"$vcvars`" >nul 2>&1 && set"
    } finally {
        Pop-Location
    }
    foreach ($line in $lines) {
        $i = $line.IndexOf('=')
        if ($i -gt 0) {
            Set-Item -Path ("Env:" + $line.Substring(0, $i)) -Value $line.Substring($i + 1)
        }
    }
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
        throw 'Failed to import the MSVC environment (cl.exe still not on PATH).'
    }
}

# Finds the OBS Studio install directory: explicit argument, then the registry.
function Resolve-ObsDir([string]$ObsDir) {
    if ($ObsDir) {
        if (-not (Test-Path (Join-Path $ObsDir 'bin\64bit\obs.dll'))) {
            throw "bin\64bit\obs.dll not found under '$ObsDir'"
        }
        return (Resolve-Path $ObsDir).Path
    }
    foreach ($key in 'HKLM:\SOFTWARE\OBS Studio', 'HKLM:\SOFTWARE\WOW6432Node\OBS Studio') {
        $p = (Get-ItemProperty -Path $key -ErrorAction SilentlyContinue).'(default)'
        if ($p -and (Test-Path (Join-Path $p 'bin\64bit\obs.dll'))) { return $p }
    }
    throw 'OBS Studio not found. Pass -ObsDir "<path to OBS Studio>".'
}
