@echo off
rem Script and DLL Lag Recorder for Fallout 4 (all versions): Visual Studio generator, x64
if not exist build cmake --preset vs2022-x64 || exit /b 1
cmake --build build --config Release -- /nodeReuse:false || exit /b 1
