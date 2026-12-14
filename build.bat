@echo off
rem ===================================================================
rem  One-click build script (Ninja)
rem
rem    build.bat            build Debug   -> build\bin\
rem    build.bat release    build Release -> build-release\bin\
rem    build.bat clean      wipe build dirs then rebuild (Debug default)
rem    build.bat clean release
rem
rem  Debug configure also writes build\compile_commands.json for
rem  clice / clangd.
rem
rem  NOTE: keep this file ASCII-only. cmd.exe parses .bat with the active
rem  code page (936 on this machine); non-ASCII bytes can swallow the
rem  CR/LF and split commands in half.
rem ===================================================================
setlocal

rem Pin the console code page. CMake records the compiler "deps prefix"
rem ("Note: including file:") using the encoding of the console; Ninja then
rem matches cl's output byte-for-byte for header dependency tracking.
rem Keep configure and build on the same code page (936).
chcp 936 >nul

set "BUILD_DIR=build"
set "PRESET=debug"
set "DO_CLEAN=0"

rem Accepts "release" and "clean" in any order, everything else ignored
if not "%~1"=="" for %%a in (%*) do (
    if /i "%%~a"=="release" (
        set "BUILD_DIR=build-release"
        set "PRESET=release"
    )
    if /i "%%~a"=="clean" set "DO_CLEAN=1"
)

rem Locate Visual Studio: Ninja needs cl.exe on PATH, so vcvars64 is required
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH (
    echo Error: Visual Studio with the x64 C++ build tools was not found.
    echo Install the "Desktop development with C++" workload.
    exit /b 1
)
if exist "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo Error: failed to run vcvars64.bat
    exit /b 1
)

rem Ninja: use whatever is on PATH, otherwise the copy shipped with VS
where ninja >nul 2>nul
if errorlevel 1 (
    set "NINJA_DIR=%VSPATH%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
    if exist "%NINJA_DIR%\ninja.exe" set "PATH=%NINJA_DIR%;%PATH%"
    where ninja >nul 2>nul
    if errorlevel 1 (
        echo Error: ninja not found. Install ninja or add it to PATH.
        exit /b 1
    )
)

pushd "%~dp0"

if "%DO_CLEAN%"=="1" (
    if exist build (
        echo [clean] removing build\
        rmdir /s /q build
    )
    if exist build-release (
        echo [clean] removing build-release\
        rmdir /s /q build-release
    )
)

echo [config] cmake --preset %PRESET%
cmake --preset %PRESET%
if errorlevel 1 goto :fail

echo [build] %PRESET%
cmake --build --preset %PRESET%
if errorlevel 1 goto :fail

echo.
echo Build OK. Run:
echo   %BUILD_DIR%\bin\d3d12_demo.exe
echo   %BUILD_DIR%\bin\vulkan_demo.exe
echo.
echo compile_commands.json: %BUILD_DIR%\compile_commands.json
popd
exit /b 0

:fail
echo.
echo Build FAILED - scroll up to the first "error".
popd
exit /b 1
