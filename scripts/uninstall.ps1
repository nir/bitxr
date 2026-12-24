# Removes the BitXR implicit layer registration for the whole PC. Run it as administrator.
# Leaves %LOCALAPPDATA%\BitXR (settings, log) and the copied DLL in place.

$key = 'HKLM:\Software\Khronos\OpenXR\1\ApiLayers\Implicit'
$manifest = Join-Path $env:ProgramFiles 'BitXR\layer\bitxr.json'
if (Get-ItemProperty -Path $key -Name $manifest -ErrorAction SilentlyContinue) {
    Remove-ItemProperty -Path $key -Name $manifest
    Write-Host "Unregistered $manifest"
} else {
    Write-Host "BitXR was not registered."
}
