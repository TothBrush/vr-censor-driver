@echo off
setlocal
cd /d "%~dp0"

set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    echo Could not find vcvars64.bat at "%VCVARS%"
    exit /b 1
)

call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

if not exist "bin\win64" mkdir "bin\win64"
if not exist "build" mkdir "build"

echo Building driver_censor_display.dll...
cl /nologo /O2 /EHsc /std:c++17 /LD ^
    /I"third_party\openvr\headers" /I"src" ^
    "src\driver_censor.cpp" ^
    /Fo"build\driver_censor.obj" ^
    /Fe"bin\win64\driver_censor_display.dll" ^
    /link /IMPLIB:"build\driver_censor_display.lib" user32.lib d3d11.lib dxgi.lib
if errorlevel 1 exit /b 1

echo Building censor_display.exe...
cl /nologo /O2 /EHsc /std:c++17 /DUNICODE /D_UNICODE ^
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
