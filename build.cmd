@echo off
rem Builds probe.exe (/EHsc, __try/__except) and probe_eha.exe (/EHa, _set_se_translator).
setlocal
if defined VCINSTALLDIR goto build
rem Set VSROOT to another Visual Studio installation, or run from a developer prompt.
if not defined VSROOT set "VSROOT=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:build
if not exist "%~dp0build" mkdir "%~dp0build"
cl /nologo /std:c++17 /O2 /W4 /EHsc /Fo"%~dp0build\probe.obj" /Fe"%~dp0build\probe.exe" "%~dp0probe.cpp" || exit /b 1
cl /nologo /std:c++17 /O2 /W4 /EHa /DPROBE_EHA /Fo"%~dp0build\probe_eha.obj" /Fe"%~dp0build\probe_eha.exe" "%~dp0probe.cpp" || exit /b 1
echo built %~dp0build\probe.exe and probe_eha.exe
