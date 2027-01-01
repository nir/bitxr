@echo off
rem Builds latency_top.dll, latency_bottom.dll, test.exe and its test_libovrrt64.dll here.
setlocal
cd /d "%~dp0"
for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist obj mkdir obj
set FLAGS=/nologo /std:c++20 /O2 /W3 /EHsc /MT /DNOMINMAX /DXR_USE_PLATFORM_WIN32 /DXR_USE_GRAPHICS_API_D3D11 /D_CRT_SECURE_NO_WARNINGS /Iinclude /Foobj\
cl %FLAGS% /LD /DXRLAT_TOP layer.cpp /Fe:latency_top.dll /link /IMPLIB:obj\top.lib || exit /b 1
cl %FLAGS% /LD layer.cpp counter.cpp head_quad.cpp gpu_done.cpp perf_stats.cpp /Fe:latency_bottom.dll gdi32.lib user32.lib /link /IMPLIB:obj\bottom.lib || exit /b 1
cl %FLAGS% /LD test_ovr.cpp /Fe:test_libovrrt64.dll /link /IMPLIB:obj\ovr.lib || exit /b 1
cl %FLAGS% test.cpp /Fe:test.exe winmm.lib d3d11.lib d3dcompiler.lib || exit /b 1
