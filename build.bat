@echo off
setlocal
set "GAME_TITLE=MotoGP 08 - PS2 ELF Recomp"
set "GAME_ELF=SLUS_218.11"
set "GAME_EXE=MotoGP08"
title %GAME_TITLE% - Build
cd /d "%~dp0"
echo.
echo   %GAME_TITLE%
echo   ==================
echo.

set "PF86=%ProgramFiles(x86)%"
set "VSINST=%PF86%\Microsoft Visual Studio\Installer"
set "VSWHERE=%VSINST%\vswhere.exe"
set "PRESET=release"
if /i "%~1"=="debug" set "PRESET=debug"
set "OUT=%CD%\out\build\%PRESET%"

if not exist assets\%GAME_ELF% goto :nogame

echo [1/3] Toolchain
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto :fail
call :setuptools
if not defined TOOLS_OK goto :fail
for /f "tokens=*" %%v in ('clang++ --version ^| findstr /i version') do echo       %%v

echo [2/3] PS2 ELF symbols
cmake --preset %PRESET% || goto :fail
findstr /b /l /c:"[symbols]" config\game.toml >nul 2>nul && echo       config\game.toml already written && goto :game
cmake --build "%OUT%" --target ps2_symbols || goto :fail
if not exist config mkdir config
"%OUT%\ps2_symbols.exe" assets\%GAME_ELF% --library %GAME_EXE%.dll --out config\game.toml || goto :fail
cmake --preset %PRESET% || goto :fail

:game
echo [3/3] Game code
cmake --build "%OUT%" || goto :fail

echo.
echo   %GAME_TITLE% built.
echo   out\build\%PRESET%\%GAME_EXE%.exe
echo.
if defined CI exit /b 0
choice /c YN /n /m "  Play now? [Y/N] "
if not errorlevel 2 (start "" /d "%OUT%" "%OUT%\%GAME_EXE%.exe") else (pause)
exit /b 0

:setuptools
set TOOLS_OK=
set MISSING=
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
set "VSCMAKE=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake"
set "PATH=%VSCMAKE%\CMake\bin;%VSCMAKE%\Ninja;%VSDIR%\VC\Tools\Llvm\x64\bin;%PATH%"
if exist "%ProgramFiles%\LLVM\bin\clang++.exe" set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
where clang++ >nul 2>nul || set MISSING=%MISSING% clang++
where cmake   >nul 2>nul || set MISSING=%MISSING% cmake
where ninja   >nul 2>nul || set MISSING=%MISSING% ninja
if defined MISSING exit /b 0
set TOOLS_OK=1
exit /b 0

:nogame
echo   Put %GAME_ELF% (and the game .iso) in the assets folder first.
goto :fail

:fail
echo   Build failed.
if not defined CI pause
exit /b 1
