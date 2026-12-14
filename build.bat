@echo off
rem Builds Replay (Release, 64-bit). Output: bin\Release\Replay.exe
setlocal
set VSWHERE="%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq tokens=*" %%i in (`%VSWHERE% -latest -products * -find MSBuild\**\Bin\MSBuild.exe`) do if not defined MSBUILD set "MSBUILD=%%i"
if not defined MSBUILD if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" set "MSBUILD=%ProgramFiles%\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe"
if not defined MSBUILD (
  echo Could not find MSBuild. Install Visual Studio 2022 with "Desktop development with C++".
  exit /b 1
)
"%MSBUILD%" "%~dp0Replay.sln" /p:Configuration=Release /p:Platform=x64 /m /nologo /v:minimal
