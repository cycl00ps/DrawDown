@echo off
setlocal
cd /d "%~dp0"

if "%SKETCHUP_SDK_ROOT%"=="" (
  echo Set SKETCHUP_SDK_ROOT to your SketchUp C API SDK root, e.g.:
  echo   set SKETCHUP_SDK_ROOT=C:\Path\To\SketchUpSDK
  echo Download the SDK from: https://developer.trimble.com/docs/sketchup/tools/sdk/
  exit /b 1
)

set CMAKE=
where cmake >nul 2>&1 && set CMAKE=cmake
if "%CMAKE%"=="" if exist "%ProgramFiles%\CMake\bin\cmake.exe" set "CMAKE=%ProgramFiles%\CMake\bin\cmake.exe"
if "%CMAKE%"=="" if exist "%ProgramFiles(x86)%\CMake\bin\cmake.exe" set "CMAKE=%ProgramFiles(x86)%\CMake\bin\cmake.exe"
if "%CMAKE%"=="" (
  echo CMake not found. Install from https://cmake.org/download/ or use Visual Studio Installer ^(Desktop C++^).
  exit /b 1
)

if not exist build mkdir build
cd build
"%CMAKE%" .. -DSKETCHUP_SDK_ROOT="%SKETCHUP_SDK_ROOT%" -G "Visual Studio 17 2022" -A x64
if errorlevel 1 exit /b 1
"%CMAKE%" --build . --config Release
if errorlevel 1 exit /b 1
cd ..
echo.
echo Build done. skp2glb.exe is in build\Release\
echo Copy SketchUpAPI.dll and SketchUpCommonPreferences.dll from the SDK bin\x64 folder into build\Release\ if needed.
exit /b 0
