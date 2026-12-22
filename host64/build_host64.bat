@echo off
setlocal
cd /d "%~dp0"

set VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat
if not exist "%VCVARS%" (
  echo [ERR] VS2022 vcvars64.bat not found: %VCVARS%
  exit /b 1
)

call "%VCVARS%" >nul
if errorlevel 1 (
  echo [ERR] vcvars64.bat failed
  exit /b 1
)

echo === building ..\sm5dlss_host64.exe (MSVC x64, NGX ABI matched) ===
cl /nologo /utf-8 /O2 /W3 /EHsc /std:c++17 /Fe:..\sm5dlss_host64.exe dlss_host64.cpp d3d11.lib dxgi.lib d3dcompiler.lib winmm.lib advapi32.lib /link /SUBSYSTEM:CONSOLE
if errorlevel 1 goto fail
del /q dlss_host64.obj 2>nul
dir /b ..\sm5dlss_host64.exe
exit /b 0

:fail
echo BUILD FAILED
exit /b 1
