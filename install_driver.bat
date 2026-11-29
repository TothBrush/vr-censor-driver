@echo off
cd /d "%~dp0"
set "VRPATHREG=C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe"
"%VRPATHREG%" adddriver "%CD%"
"%VRPATHREG%" show
pause
