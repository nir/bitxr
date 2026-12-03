# Removes the oxring implicit layer registration for the current user.
# Leaves %LOCALAPPDATA%\oxring (settings, log, copied DLL) in place.

$key = 'HKCU:\Software\Khronos\OpenXR\1\ApiLayers\Implicit'
$manifest = Join-Path $env:LOCALAPPDATA 'oxring\layer\oxring.json'
if (Get-ItemProperty -Path $key -Name $manifest -ErrorAction SilentlyContinue) {
    Remove-ItemProperty -Path $key -Name $manifest
    Write-Host "Unregistered $manifest"
} else {
    Write-Host "oxring was not registered."
}
