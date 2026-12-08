# Removes the BitXR implicit layer registration for the current user.
# Leaves %LOCALAPPDATA%\BitXR (settings, log, copied DLL) in place.

$key = 'HKCU:\Software\Khronos\OpenXR\1\ApiLayers\Implicit'
$manifest = Join-Path $env:LOCALAPPDATA 'BitXR\layer\bitxr.json'
if (Get-ItemProperty -Path $key -Name $manifest -ErrorAction SilentlyContinue) {
    Remove-ItemProperty -Path $key -Name $manifest
    Write-Host "Unregistered $manifest"
} else {
    Write-Host "BitXR was not registered."
}
