@echo off
setlocal
cd /d "%~dp0"

if not defined PY set PY=python
where "%PY%" >nul 2>&1
if errorlevel 1 (
  if not exist "%PY%" (
    echo [ERR] Python not found: %PY%
    exit /b 1
  )
)

"%PY%" tools\package_release.py %*
exit /b %errorlevel%
