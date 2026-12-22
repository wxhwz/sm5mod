@echo off
setlocal EnableExtensions EnableDelayedExpansion
chcp 65001 >nul 2>&1

set "SCRIPT_DIR=%~dp0"
set "MOD_ROOT=%SCRIPT_DIR%.."
set "GAME_ROOT_DEFAULT=%MOD_ROOT%\.."
for %%I in ("%MOD_ROOT%") do set "MOD_ROOT=%%~fI"
for %%I in ("%GAME_ROOT_DEFAULT%") do set "GAME_ROOT_DEFAULT=%%~fI"
set "BUILDER=%MOD_ROOT%\tools\port_assets\build_all.py"
set "REQ_FILE=%MOD_ROOT%\tools\port_assets\requirements.txt"

if not exist "%BUILDER%" (
    echo [ERROR] build_all.py not found at: %BUILDER%
    goto :fail
)

REM Locate Python 3.9+ (SM5_PYTHON env override -> py -3 -> python on PATH)
set "PY_CMD="
if defined SM5_PYTHON (
    set "SM5_PY_CLEAN=!SM5_PYTHON:"=!"
    if exist "!SM5_PY_CLEAN!" (
        "!SM5_PY_CLEAN!" -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 9) else 1)" >nul 2>&1
        if !ERRORLEVEL! EQU 0 set PY_CMD="!SM5_PY_CLEAN!"
    )
)
if not defined PY_CMD (
    where py >nul 2>&1
    if !ERRORLEVEL! EQU 0 (
        py -3 -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 9) else 1)" >nul 2>&1
        if !ERRORLEVEL! EQU 0 set "PY_CMD=py -3"
    )
)
if not defined PY_CMD (
    where python >nul 2>&1
    if !ERRORLEVEL! EQU 0 (
        python -c "import sys; raise SystemExit(0 if sys.version_info >= (3, 9) else 1)" >nul 2>&1
        if !ERRORLEVEL! EQU 0 set "PY_CMD=python"
    )
)
if not defined PY_CMD (
    echo [ERROR] Python 3.9+ was not found on PATH.
    echo         Install Python 3.10+ from https://www.python.org/downloads/ (check "Add python.exe to PATH"^)
    echo         or set the SM5_PYTHON environment variable to your python.exe path.
    goto :fail
)

REM Direct CLI pass-through when arguments are supplied
if not "%~1"=="" (
    %PY_CMD% "%BUILDER%" %*
    exit /b !ERRORLEVEL!
)

echo ============================================================================
echo  SM5MOD PortMod Asset Builder (2-ISO Base / 3-ISO Full with Meng Huo)
echo  真·三国无双 5 / Dynasty Warriors 6 Special 资产包自助构建向导
echo ============================================================================
echo.
echo [INFO] Python: %PY_CMD%
echo [INFO] Mod root: %MOD_ROOT%
echo.

REM Quick Python dependency check
%PY_CMD% -c "import numpy, PIL, scipy, cv2" >nul 2>&1
if !ERRORLEVEL! NEQ 0 (
    echo [WARN] Missing required Python packages (numpy, Pillow, scipy, opencv-python-headless^).
    set /p "INSTALL_DEPS=Install them now via pip? [Y/n]: "
    if /I "!INSTALL_DEPS!"=="" set "INSTALL_DEPS=Y"
    if /I "!INSTALL_DEPS!"=="Y" (
        %PY_CMD% -m pip install -r "%REQ_FILE%"
        if !ERRORLEVEL! NEQ 0 (
            echo [ERROR] pip install failed. Run manually: %PY_CMD% -m pip install -r "%REQ_FILE%"
            goto :fail
        )
    ) else (
        echo [ERROR] Cannot continue without required Python packages.
        goto :fail
    )
)

echo Select target game language / 选择目标游戏版本:
echo   [1] English PC (DW6_WIN.exe)
echo   [2] Traditional Chinese PC (SM5_WIN.exe / 繁体中文版)
set "LANG_CHOICE="
set /p "LANG_CHOICE=Enter 1 or 2: "
if "!LANG_CHOICE!"=="1" (
    set "TARGET_LANG=en"
) else if "!LANG_CHOICE!"=="2" (
    set "TARGET_LANG=tw"
) else (
    echo [ERROR] Invalid selection: !LANG_CHOICE!
    goto :fail
)

echo.
echo Step 1/4: PC game install folder (press Enter for default: %GAME_ROOT_DEFAULT%^)
set "PC_DIR="
set /p "PC_DIR=PC folder [default]: "
if "!PC_DIR!"=="" set "PC_DIR=%GAME_ROOT_DEFAULT%"
call :normalize_path PC_DIR

echo.
if "!TARGET_LANG!"=="en" (
    echo Step 2/4: Drag ^& drop PS2 Dynasty Warriors 6 USA ISO (or extracted folder^)
) else (
    echo Step 2/4: Drag ^& drop PS2 Special Taiwan ISO (or extracted folder^)
)
set "PS2_PATH="
set /p "PS2_PATH=PS2 ISO/folder: "
call :normalize_path PS2_PATH
if "!PS2_PATH!"=="" (
    echo [ERROR] PS2 source path is required.
    goto :fail
)

echo.
if "!TARGET_LANG!"=="en" (
    echo Step 3/4: Drag ^& drop DECRYPTED PS3 Dynasty Warriors 6: Empires EU ISO (or PS3_GAME/USRDIR folder^)
) else (
    echo Step 3/4: Drag ^& drop DECRYPTED PS3 Shin Sangoku Musou 5: Empires Asia ISO (or PS3_GAME/USRDIR folder^)
)
set "PS3_PATH="
set /p "PS3_PATH=PS3 ISO/folder: "
call :normalize_path PS3_PATH
if "!PS3_PATH!"=="" (
    echo [ERROR] PS3 source path is required.
    goto :fail
)

echo.
echo Step 4/4: [Optional] Drag ^& drop PSP Shin Sangoku Musou 5 Special Asia ISO for Meng Huo (42nd officer^)
echo           Press Enter to skip and build the 2-ISO base pack (41 officers, recommended if you don't have PSP ISO^).
set "PSP_PATH="
set /p "PSP_PATH=PSP ISO/folder [optional, Enter to skip]: "
call :normalize_path PSP_PATH

echo.
echo ============================================================================
echo Starting build...
echo ============================================================================
if "!PSP_PATH!"=="" (
    %PY_CMD% "%BUILDER%" --lang !TARGET_LANG! --pc-dir "!PC_DIR!" --ps2 "!PS2_PATH!" --ps3 "!PS3_PATH!"
) else (
    %PY_CMD% "%BUILDER%" --lang !TARGET_LANG! --pc-dir "!PC_DIR!" --ps2 "!PS2_PATH!" --ps3 "!PS3_PATH!" --psp "!PSP_PATH!"
)
set "BUILD_RC=!ERRORLEVEL!"

echo.
if !BUILD_RC! EQU 0 (
    echo ============================================================================
    echo [SUCCESS] PortMod asset build ^& verification completed!
    echo           Launch DW6_WIN.exe / SM5_WIN.exe directly to play.
    echo ============================================================================
    pause
    exit /b 0
) else (
    echo [ERROR] Build exited with code !BUILD_RC!. Review the log above.
    goto :fail
)

:normalize_path
set "NP_VAL=!%~1!"
if not defined NP_VAL exit /b 0
set "NP_VAL=!NP_VAL:"=!"
:np_strip_lead
if defined NP_VAL if "!NP_VAL:~0,1!"==" " (
    set "NP_VAL=!NP_VAL:~1!"
    goto :np_strip_lead
)
:np_strip_loop
if not defined NP_VAL goto :np_done
if "!NP_VAL:~-1!"==" " (
    set "NP_VAL=!NP_VAL:~0,-1!"
    goto :np_strip_loop
)
if "!NP_VAL:~-1!"=="\" (
    if "!NP_VAL:~-2!"==":\" (
        set "NP_VAL=!NP_VAL!."
        goto :np_done
    )
    set "NP_VAL=!NP_VAL:~0,-1!"
    goto :np_strip_loop
)
:np_done
set "%~1=!NP_VAL!"
exit /b 0

:fail
echo.
pause
exit /b 1
