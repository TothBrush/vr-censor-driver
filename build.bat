@echo off
setlocal
cd /d "%~dp0"

if not exist "third_party\openvr\headers\openvr_driver.h" (
    echo Missing OpenVR headers at third_party\openvr\headers\openvr_driver.h
    echo Run: git clone https://github.com/ValveSoftware/openvr.git third_party\openvr
    exit /b 1
)

where cl >nul 2>&1
if not errorlevel 1 goto :have_cl

set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
    )
)
if not defined VCVARS (
    for %%Y in (18 2022) do (
        for %%E in (Community Professional Enterprise BuildTools) do (
            if not defined VCVARS if exist "C:\Program Files\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat" (
                set "VCVARS=C:\Program Files\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat"
            )
            if not defined VCVARS if exist "C:\Program Files (x86)\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat" (
                set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\%%Y\%%E\VC\Auxiliary\Build\vcvars64.bat"
            )
        )
    )
)
if not defined VCVARS (
    echo Could not find vcvars64.bat. Install Visual Studio C++ Build Tools ^(x64^).
    exit /b 1
)
call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

:have_cl
if /I "%~1"=="--check-env" (
    where cl
    exit /b 0
)

if not exist "bin\win64" mkdir "bin\win64"
if not exist "build" mkdir "build"

echo Building driver_censor_display.dll...
cl /nologo /O2 /MT /EHsc /std:c++17 /LD ^
    /I"third_party\openvr\headers" /I"src" ^
    "src\driver_censor.cpp" ^
    /Fo"build\driver_censor.obj" ^
    /Fe"bin\win64\driver_censor_display.dll" ^
    /link /IMPLIB:"build\driver_censor_display.lib" user32.lib d3d11.lib dxgi.lib
if errorlevel 1 exit /b 1

echo Building censor_display.exe...
cl /nologo /O2 /MT /EHsc /std:c++17 /DUNICODE /D_UNICODE ^
    /I"src" ^
    "src\censor_display.cpp" ^
    /Fo"build\censor_display.obj" ^
    /Fe"bin\win64\censor_display.exe" ^
    /link /SUBSYSTEM:WINDOWS user32.lib d3d11.lib dxgi.lib d3dcompiler.lib
if errorlevel 1 exit /b 1

echo.
echo Build succeeded!
echo   bin\win64\driver_censor_display.dll
echo   bin\win64\censor_display.exe