@echo off
rem Configures and builds BitXR (Release) with the VS 2026 Build Tools toolchain.
rem   build.bat        the self-installing BitXR.exe, in build\
rem   build.bat msi    the MSI variant and BitXR-<version>.msi, in build-msi\ (needs WiX Toolset 3)
rem   build.bat all    both
rem BITXR_MSVC=14.51 builds with that version of the C++ tools instead of the newest installed.
setlocal
set MODE=%~1
if "%MODE%"=="" set MODE=exe
if /i not "%MODE%"=="exe" if /i not "%MODE%"=="msi" if /i not "%MODE%"=="all" (
  echo Usage: build.bat [msi^|all]
  exit /b 1
)
set VSWHERE="%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`%VSWHERE% -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
if not defined VSDIR (
  echo Visual Studio C++ build tools not found.
  exit /b 1
)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
set VCVER=
if defined BITXR_MSVC set VCVER=-vcvars_ver=%BITXR_MSVC%
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" %VCVER% >nul || exit /b 1
echo C++ tools %VCToolsVersion%
cd /d "%~dp0"
if /i not "%MODE%"=="msi" (
  cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
  cmake --build build || exit /b 1
)
if /i not "%MODE%"=="exe" (
  cmake -S . -B build-msi -G Ninja -DCMAKE_BUILD_TYPE=Release -DBITXR_MSI=ON || exit /b 1
  cmake --build build-msi || exit /b 1
)
echo.
if /i not "%MODE%"=="msi" echo Built: %~dp0build\bitxr.dll, bitxr.json and BitXR.exe
if /i not "%MODE%"=="exe" for %%m in ("%~dp0build-msi\BitXR-*.msi") do echo Built: %%~fm
