@echo off
setlocal
set "ACTION=%~1"
if "%ACTION%"=="" (
    echo Usage: manage_driver.bat ^<adddriver^|removedriver^>
    exit /b 1
)

for %%D in ("%~dp0..") do set "REPO_DIR=%%~fD"
cd /d "%REPO_DIR%"

if /I NOT "%ACTION%"=="adddriver" goto :skip_build_check
if exist "bin\win64\driver_censor_display.dll" goto :skip_build_check
echo Built driver not found at bin\win64\driver_censor_display.dll
echo Run build.bat first.
if not defined NO_PAUSE pause
exit /b 1

:skip_build_check
set "VRPATHREG="
set "DEFAULT_VRPATHREG=C:\Program Files (x86)\Steam\steamapps\common\SteamVR\bin\win64\vrpathreg.exe"
if defined STEAMVR_DIR if exist "%STEAMVR_DIR%\bin\win64\vrpathreg.exe" set "VRPATHREG=%STEAMVR_DIR%\bin\win64\vrpathreg.exe"
if not defined VRPATHREG if exist "%DEFAULT_VRPATHREG%" set "VRPATHREG=%DEFAULT_VRPATHREG%"
if not defined VRPATHREG if exist "%LOCALAPPDATA%\openvr\openvrpaths.vrpath" call :find_from_vrpath
if defined VRPATHREG goto :found_vrpathreg
echo Could not find SteamVR vrpathreg.exe. Set STEAMVR_DIR or verify SteamVR installation.
if not defined NO_PAUSE pause
exit /b 1

:found_vrpathreg
if /I "%~2"=="--dry-run" (
    echo DRY-RUN VRPATHREG="%VRPATHREG%"
    echo DRY-RUN ACTION="%ACTION%" TARGET="%CD%"
    exit /b 0
)

"%VRPATHREG%" %ACTION% "%CD%"
"%VRPATHREG%" show
if not defined NO_PAUSE pause
exit /b %ERRORLEVEL%

:find_from_vrpath
for /f "usebackq delims=" %%P in (`powershell -NoProfile -Command "$p = $env:LOCALAPPDATA + '\openvr\openvrpaths.vrpath'; $r = Get-Content -LiteralPath $p -Raw; $j = ConvertFrom-Json $r; $j.runtime[0]"`) do (
    if exist "%%P\bin\win64\vrpathreg.exe" set "VRPATHREG=%%P\bin\win64\vrpathreg.exe"
)
exit /b 0