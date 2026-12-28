@echo off
rem ===================================================================
rem  One-click build script (Ninja)
rem
rem    build.bat            build Debug   -> out\debug\bin\
rem    build.bat release    build Release -> out\release\bin\
rem    build.bat clean      wipe out\ then rebuild (Debug default)
rem    build.bat clean release
rem
rem  Debug configure also writes out\debug\compile_commands.json and
rem  copies it to the repo root for clice / clangd.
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

set "BUILD_DIR=out\debug"
set "PRESET=debug"
set "DO_CLEAN=0"

rem Accepts "release" and "clean" in any order, everything else ignored
if not "%~1"=="" for %%a in (%*) do (
    if /i "%%~a"=="release" (
        set "BUILD_DIR=out\release"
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
    if exist out (
        echo [clean] removing out\
        rmdir /s /q out
    )
)

echo [config] cmake --preset %PRESET%
cmake --preset %PRESET%
set "RC=%errorlevel%"
if not "%RC%"=="0" goto :fail_config

echo [build] %PRESET%
rem The build output is captured into a log file and echoed back afterwards on purpose.
rem On one run `cmake --build --preset` returned exit code 0 even though ninja had just
rem failed the link step (LNK1104 on a locked .exe), so the exit code alone is not
rem trusted here; the log is scanned for the failure markers ninja and the host tools
rem print. Keeping the output in a file also means no `|` pipeline can swallow the code.
set "BUILD_LOG=%BUILD_DIR%\build-log.txt"
cmake --build --preset %PRESET% > "%BUILD_LOG%" 2>&1
set "RC=%errorlevel%"
type "%BUILD_LOG%"
if not "%RC%"=="0" goto :fail_build
findstr /C:"ninja: build stopped" /C:"FAILED:" /C:"fatal error LNK" /C:"error C" "%BUILD_LOG%" >nul 2>nul && goto :fail_build

echo.
echo Build OK. Run:
rem The list below is read from the output folder instead of being typed out by hand,
rem so a demo that gets added to CMakeLists.txt shows up here with no edit to this file.
for /f "delims=" %%F in ('dir /b /o:n "%BUILD_DIR%\bin\*.exe" 2^>nul') do echo   %BUILD_DIR%\bin\%%F
echo.
echo compile_commands.json: %BUILD_DIR%\compile_commands.json (+ copy at repo root)
popd
exit /b 0

:fail_config
echo.
echo [config] FAILED (exit=%RC%) - scroll up to the first CMake error.
popd
exit /b 1

:fail_build
echo.
echo [build] FAILED (exit=%RC%) - scroll up to the first "error" / "FAILED:" line.
popd
exit /b 1
