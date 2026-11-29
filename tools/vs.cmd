@echo off
rem vs.cmd - run any command inside the Visual Studio 2022 x64 developer environment.
rem
rem   tools\vs.cmd cmake --preset win-amd64-release
rem   tools\vs.cmd cmake --build --preset win-amd64-release --parallel 12
rem
rem The VS root is discovered with vswhere so this file survives a VS update or a
rem different install edition. Keep scripts one-liners by calling everything here.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo vs.cmd: vswhere not found at %VSWHERE% 1>&2
    exit /b 2
)
set "VSROOT="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT (
    echo vs.cmd: no Visual Studio installation with the x64 C++ toolchain found 1>&2
    exit /b 2
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 2 (
    echo vs.cmd: vcvars64.bat failed 1>&2
    exit /b 2
)
rem vcvars64 does not put the bundled CMake/Ninja on PATH.
set "PATH=%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSROOT%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
if "%~1"=="" exit /b 0
%*
