@echo off
setlocal
if not defined MSYS_ROOT set MSYS_ROOT=C:\msys64
set PATH=%MSYS_ROOT%\mingw32\bin;%MSYS_ROOT%\usr\bin;%PATH%

cd /d "%~dp0"

echo === Building _sm5mod (sm5mod.dll + sm5codecs.dll + dinput8.dll + sm5launch.exe) ===
make -j all
if errorlevel 1 goto fail

echo.
make check-iat
echo.
dir /b sm5mod.dll sm5codecs.dll dinput8.dll sm5launch.exe
echo BUILD OK
exit /b 0

:fail
echo BUILD FAILED
exit /b 1
