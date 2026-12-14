@echo off
rem ===================================================================
rem  One-click build script
rem
rem    build.bat            build Debug
rem    build.bat release    build Release
rem    build.bat clean      wipe build\ then rebuild (Debug by default)
rem    build.bat clean release
rem
rem  Output: build\bin\<Debug|Release>\d3d12_demo.exe / vulkan_demo.exe
rem
rem  NOTE: keep this file ASCII-only. cmd.exe parses .bat with the active
rem  code page (936 on this machine); non-ASCII bytes can swallow the
rem  CR/LF and split commands in half.
rem ===================================================================
setlocal

rem Pin the console code page so MSBuild output stays readable
chcp 936 >nul

set "CONFIG=Debug"
set "PRESET=debug"
set "DO_CLEAN=0"

rem Accepts "release" and "clean" in any order, everything else ignored
if not "%~1"=="" for %%a in (%*) do (
    if /i "%%~a"=="release" (
        set "CONFIG=Release"
        set "PRESET=release"
    )
    if /i "%%~a"=="clean" set "DO_CLEAN=1"
)

rem Locate Visual Studio. The VS generator of CMake finds it by itself;
rem calling vcvars64 here just puts cl.exe on PATH for convenience.
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if defined VSPATH if exist "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" >nul

pushd "%~dp0"

if "%DO_CLEAN%"=="1" if exist build (
    echo [clean] removing build\
    rmdir /s /q build
)

echo [config] cmake --preset vs2026
cmake --preset vs2026
if errorlevel 1 goto :fail

echo [build] %CONFIG%
cmake --build --preset %PRESET%
if errorlevel 1 goto :fail

echo.
echo Build OK. Run:
echo   build\bin\%CONFIG%\d3d12_demo.exe
echo   build\bin\%CONFIG%\vulkan_demo.exe
popd
exit /b 0

:fail
echo.
echo Build FAILED - scroll up to the first "error".
popd
exit /b 1
