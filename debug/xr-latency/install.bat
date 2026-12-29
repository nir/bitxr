@echo off
rem Registers the two latency monitor layers for every OpenXR app on this PC.
set "KEY=HKLM\SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit"
net session >nul 2>&1 || (
  echo Right-click this file and choose "Run as administrator".
  pause
  exit /b 1
)
reg add "%KEY%" /v "%~dp0latency_top.json" /t REG_DWORD /d 0 /f || goto :failed
reg add "%KEY%" /v "%~dp0latency_bottom.json" /t REG_DWORD /d 0 /f || goto :failed
echo.
echo Done. Put latency_top nearest the game and latency_bottom nearest the headset, before starting DCS.
echo The results go to %~dp0logs
pause
exit /b 0
:failed
echo Could not write to the registry.
pause
exit /b 1
