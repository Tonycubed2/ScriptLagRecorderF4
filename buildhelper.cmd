@echo off
rem Script and DLL Lag Recorder for Fallout 4: built with xmake (CommonLibF4 is an xmake project).
rem Run by C:\dllmaker\_buildhelper after vcvars64, in this folder. Output: build\windows\x64\releasedbg\ScriptLagRecorder.dll
set "XMAKE="
for %%X in (xmake.exe) do set "XMAKE=%%~$PATH:X"
if not defined XMAKE if exist "%ProgramFiles%\xmake\xmake.exe" set "XMAKE=%ProgramFiles%\xmake\xmake.exe"
if not defined XMAKE if exist "%LOCALAPPDATA%\.xmake\bin\xmake.exe" set "XMAKE=%LOCALAPPDATA%\.xmake\bin\xmake.exe"
if not defined XMAKE if exist "%USERPROFILE%\xmake\xmake.exe" set "XMAKE=%USERPROFILE%\xmake\xmake.exe"
if not defined XMAKE (
  echo xmake.exe not found on PATH or in Program Files
  exit /b 2
)
echo using %XMAKE%
set XMAKE_ROOT=y
"%XMAKE%" config -y -m releasedbg || exit /b 1
"%XMAKE%" build -y || exit /b 1
echo built:
dir build\windows\x64\releasedbg\ScriptLagRecorder.dll
