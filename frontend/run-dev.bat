@echo off
setlocal
cd /d "%~dp0"

set NPM=
where npm >nul 2>&1 && set NPM=npm
if "%NPM%"=="" if exist "%ProgramFiles%\nodejs\npm.cmd" set NPM=%ProgramFiles%\nodejs\npm.cmd
if "%NPM%"=="" if exist "%ProgramFiles(x86)%\nodejs\npm.cmd" set NPM=%ProgramFiles(x86)%\nodejs\npm.cmd
if "%NPM%"=="" if exist "%LOCALAPPDATA%\Programs\node\npm.cmd" set NPM=%LOCALAPPDATA%\Programs\node\npm.cmd

if "%NPM%"=="" (
  echo Node.js/npm not found. Install from https://nodejs.org/ and ensure it is in PATH.
  exit /b 1
)

call "%NPM%" install
if errorlevel 1 exit /b 1
call "%NPM%" run dev
