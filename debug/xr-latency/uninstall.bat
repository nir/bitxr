@echo off
rem Takes the two latency monitor layers out again.
set "KEY=HKLM\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"
net session >nul 2>&1 || (
  echo Right-click this file and choose "Run as administrator".
  pause
  exit /b 1
)
reg delete "%KEY%" /v "%~dp0latency_top.json" /f
reg delete "%KEY%" /v "%~dp0latency_bottom.json" /f
echo.
echo Done. The files and logs stay here.
pause
