@echo off
rem Installs RoadCraft VR. Close RoadCraft first.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
echo.
pause
