@echo off
rem ===========================================================================
rem  fastbt build script - compile the native BitTorrent engine to
rem  bt\dist\fastbt.dll (C ABI implementation is bt\c_api.cpp).
rem
rem  Usage:
rem    build_bt.bat            build bt\dist\fastbt.dll
rem    build_bt.bat --clean    delete dist\fastbt.dll + dist\build_tmp, then build
rem    build_bt.bat --help     show this help
rem
rem  Toolchain: MinGW-w64 g++ (Windows). The Nuitka cache toolchain in PATH works.
rem  Link libs ws2_32 (WinSock) and winhttp (tracker HTTP) are required.
rem
rem  Notes:
rem    * -lws2_32 -lwinhttp are placed AFTER the sources on purpose: GNU ld
rem      resolves import libraries left to right, so libs listed before the
rem      objects leave __imp_WSAStartup/__imp_WinHttp* undefined.
rem    * -static (full static runtime) is required: with the MinGW-w64 posix
rem      toolchain a plain -shared build depends on libwinpthread-1.dll, which
rem      Python ctypes does NOT resolve (it does not search PATH for DLL deps).
rem      A fully static fastbt.dll imports only Windows system DLLs.
rem    * --clean still builds after cleaning (fresh full rebuild).
rem    * build log: dist\build_tmp\build.log (also printed on failure).
rem ===========================================================================
setlocal EnableExtensions
cd /d "%~dp0"

set "BT_DIR=%~dp0"
set "DIST=%BT_DIR%dist"
set "BUILD_TMP=%DIST%\build_tmp"
set "DLL=%DIST%\fastbt.dll"
set "LOG=%BUILD_TMP%\build.log"
set "SOURCES=common.cpp sha1.cpp bencode.cpp torrent_meta.cpp storage.cpp tracker.cpp peer.cpp dht.cpp engine.cpp c_api.cpp"
set "HEADERS=fastbt_api.h bt_common.h bt_engine.h"
set "DO_CLEAN="
set "USAGE_FAIL="

rem ---- command line ----
:parse_args
if "%~1"=="" goto args_done
if /I "%~1"=="--clean" goto arg_clean
if /I "%~1"=="-h" goto usage
if /I "%~1"=="--help" goto usage
echo [fastbt] ERROR: unknown argument: %~1
set "USAGE_FAIL=1"
goto usage

:arg_clean
set "DO_CLEAN=1"
shift
goto parse_args

:args_done
echo [fastbt] build start: %BT_DIR%

rem ---- locate compiler ----
set "CXX="
for /f "delims=" %%G in ('where g++ 2^>nul') do (
    if not defined CXX set "CXX=%%G"
)
if not defined CXX (
    echo [fastbt] ERROR: g++ not found in PATH.
    echo [fastbt]        Install MinGW-w64 and add g++.exe to PATH, then retry.
    exit /b 1
)
for /f "delims=" %%V in ('"%CXX%" --version 2^>nul') do (
    echo [fastbt] compiler: %%V
    goto compiler_found
)
:compiler_found

rem ---- fail fast on incomplete source tree ----
set "MISSING="
for %%H in (%HEADERS%) do (
    if not exist "%%H" (
        echo [fastbt] ERROR: missing header: %%H
        set "MISSING=1"
    )
)
for %%S in (%SOURCES%) do (
    if not exist "%%S" (
        echo [fastbt] ERROR: missing source: %%S
        set "MISSING=1"
    )
)
if defined MISSING (
    echo [fastbt] ERROR: source tree is incomplete, cannot build fastbt.dll.
    echo [fastbt]        required sources in %BT_DIR%:
    echo [fastbt]        %SOURCES%
    exit /b 1
)

rem ---- optional clean ----
if not defined DO_CLEAN goto after_clean
echo [fastbt] clean: removing dist artifacts ...
if exist "%DLL%" (
    del /q "%DLL%" >nul 2>&1
    if exist "%DLL%" (
        echo [fastbt] ERROR: cannot delete %DLL% - is it still loaded by a process?
        exit /b 1
    )
)
if exist "%BUILD_TMP%" (
    rmdir /s /q "%BUILD_TMP%" >nul 2>&1
    if exist "%BUILD_TMP%" (
        echo [fastbt] ERROR: cannot remove %BUILD_TMP%
        exit /b 1
    )
)
:after_clean

rem ---- prepare output dirs ----
if not exist "%DIST%" mkdir "%DIST%" >nul 2>&1
if not exist "%DIST%" (
    echo [fastbt] ERROR: cannot create output directory: %DIST%
    exit /b 1
)
if not exist "%BUILD_TMP%" mkdir "%BUILD_TMP%" >nul 2>&1
if not exist "%BUILD_TMP%" (
    echo [fastbt] ERROR: cannot create build directory: %BUILD_TMP%
    exit /b 1
)

rem ---- compile + link (one-shot g++ command) ----
echo [fastbt] compiling: %SOURCES%
echo [fastbt] output:    %DLL%
"%CXX%" -std=c++17 -O2 -shared -static -static-libgcc -static-libstdc++ -DFASTBT_BUILD_DLL -I. -o "%DLL%" %SOURCES% -lws2_32 -lwinhttp > "%LOG%" 2>&1
if errorlevel 1 (
    echo [fastbt] BUILD FAILED
    echo [fastbt] ----- g++ output -----
    type "%LOG%"
    echo [fastbt] ----------------------
    echo [fastbt] full log: %LOG%
    exit /b 1
)
if not exist "%DLL%" (
    echo [fastbt] BUILD FAILED: g++ reported success but %DLL% is missing
    exit /b 1
)
for %%F in ("%DLL%") do echo [fastbt] OK: %%~fF size=%%~zF bytes
echo [fastbt] done. log: %LOG%
exit /b 0

rem ---- help ----
:usage
echo Usage: build_bt.bat [--clean]
echo.
echo   no args    build bt\dist\fastbt.dll
echo   --clean    delete dist\fastbt.dll and dist\build_tmp, then build
echo   --help     show this help
if defined USAGE_FAIL exit /b 1
exit /b 0
