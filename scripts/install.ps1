# Installs the oxring OpenXR layer for the current user.
#
# Copies build\oxring.dll + oxring.json to %LOCALAPPDATA%\oxring\layer, seeds
# %LOCALAPPDATA%\oxring\oxring.ini from the example if it does not exist, and
# registers the manifest as an implicit API layer under HKCU (no admin needed).
# Run uninstall.ps1 to remove the registration.

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build'
$dest = Join-Path $env:LOCALAPPDATA 'oxring\layer'

foreach ($f in 'oxring.dll', 'oxring.json') {
    if (-not (Test-Path (Join-Path $build $f))) { throw "Missing $build\$f - run build.bat first." }
}

New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item (Join-Path $build 'oxring.dll') $dest -Force
Copy-Item (Join-Path $build 'oxring.json') $dest -Force

$ini = Join-Path $env:LOCALAPPDATA 'oxring\oxring.ini'
if (-not (Test-Path $ini)) {
    Copy-Item (Join-Path $root 'oxring.ini.example') $ini
    Write-Host "Created $ini"
}

$manifest = Join-Path $dest 'oxring.json'
$key = 'HKCU:\Software\Khronos\OpenXR\1\ApiLayers\Implicit'
New-Item -Path $key -Force | Out-Null
New-ItemProperty -Path $key -Name $manifest -PropertyType DWord -Value 0 -Force | Out-Null

Write-Host "Registered $manifest"
Write-Host "Log: $env:LOCALAPPDATA\oxring\oxring.log"
Write-Host "To compare without VRS: set vrs=0 in $ini (applies live). To turn the layer off: run uninstall.ps1."
