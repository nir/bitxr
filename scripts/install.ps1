# Installs the BitXR OpenXR layer for the whole PC. Run it as administrator.
#
# Copies build\bitxr.dll + bitxr.json to Program Files\BitXR\layer, seeds
# %LOCALAPPDATA%\BitXR\bitxr.ini from the example if it does not exist, and
# registers the manifest as an implicit API layer under HKLM.
# Run uninstall.ps1 to remove the registration.

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build'
$dest = Join-Path $env:ProgramFiles 'BitXR\layer'

foreach ($f in 'bitxr.dll', 'bitxr.json') {
    if (-not (Test-Path (Join-Path $build $f))) { throw "Missing $build\$f - run build.bat first." }
}

New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item (Join-Path $build 'bitxr.dll') $dest -Force
Copy-Item (Join-Path $build 'bitxr.json') $dest -Force

$ini = Join-Path $env:LOCALAPPDATA 'BitXR\bitxr.ini'
if (-not (Test-Path $ini)) {
    Copy-Item (Join-Path $root 'bitxr.ini.example') $ini
    Write-Host "Created $ini"
}

$manifest = Join-Path $dest 'bitxr.json'
$key = 'HKLM:\Software\Khronos\OpenXR\1\ApiLayers\Implicit'
New-Item -Path $key -Force | Out-Null
New-ItemProperty -Path $key -Name $manifest -PropertyType DWord -Value 0 -Force | Out-Null

Write-Host "Registered $manifest"
Write-Host "Log: $env:LOCALAPPDATA\BitXR\bitxr.log"
Write-Host "To compare without VRS: set vrs=0 in $ini (applies live). To turn the layer off: run uninstall.ps1."
