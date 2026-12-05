@echo off
rem Removes RoadCraft VR and puts the game back to normal. Close RoadCraft first.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uninstall.ps1" %*
echo.
pause
