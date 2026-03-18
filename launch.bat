@echo off
cd /d "%~dp0"

tasklist /fi "imagename eq sysmon.exe" 2>nul | find /i "sysmon.exe" >nul
if errorlevel 1 (
    echo Starting WallpaperMon server...
    start "" "%~dp0sysmon.exe"
    timeout /t 2 /nobreak >nul
) else (
    echo Server already running.
)

start "" "%~dp0wallpapermon.html"
