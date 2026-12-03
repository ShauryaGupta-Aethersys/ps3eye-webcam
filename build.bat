@echo off
rem Builds bin\ps3eyecam.exe and bin\ps3eyecam_source.dll (x64). Usage: build.bat [tool|dll]
setlocal
cd /d "%~dp0"

where cl >nul 2>nul
if not errorlevel 1 goto :havecl
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:havecl

if not exist bin mkdir bin
if not exist obj mkdir obj
set CFLAGS=/nologo /O2 /EHsc /std:c++17 /W3 /MT /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /Fo:obj\ /Iobj

if /i not "%1"=="dll" (
    cl %CFLAGS% src\tool.cpp src\ps3eye_device.cpp src\convert.cpp src\config.cpp /Fe:bin\ps3eyecam.exe /link /SUBSYSTEM:CONSOLE || exit /b 1
)
if /i not "%1"=="tool" (
    cl %CFLAGS% /LD src\mediasource.cpp src\ps3eye_device.cpp src\convert.cpp src\config.cpp /Fe:bin\ps3eyecam_source.dll /link /DEF:src\ps3eyecam_source.def || exit /b 1
)
echo Build OK
