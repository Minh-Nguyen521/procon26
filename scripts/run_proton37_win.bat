@echo off
REM ============================================================
REM run_proton37_win.bat — Windows wrapper for
REM scripts/run_proton37_win.sh (multi-instance proton37 runner)
REM
REM Usage (CMD/PowerShell/double-click):
REM   run_proton37_win.bat <game_id>
REM   run_proton37_win.bat <game_id> <proxy_port>
REM
REM Locates bash from Git for Windows (common paths then PATH);
REM rejects the System32 WSL shim (the exact cause of the
REM "execvpe(/bin/bash) failed: No such file or directory" error
REM when WSL has no distro); only falls back to WSL when a REAL
REM distro with /bin/bash exists. Prints install instructions
REM otherwise.
REM ============================================================
setlocal

if "%~1"=="" (
    echo Usage: run_proton37_win.bat ^<game_id^> [proxy_port]
    exit /b 1
)

set "SCRIPT=%~dp0run_proton37_win.sh"
if not exist "%SCRIPT%" (
    echo FATAL: %SCRIPT% not found
    exit /b 1
)

REM ---- locate a usable bash --------------------------------------
set "BASH_EXE="
if exist "C:\Program Files\Git\bin\bash.exe" set "BASH_EXE=C:\Program Files\Git\bin\bash.exe"
if not defined BASH_EXE if exist "C:\Program Files (x86)\Git\bin\bash.exe" set "BASH_EXE=C:\Program Files (x86)\Git\bin\bash.exe"

REM Search PATH but SKIP System32\bash.exe (WSL shim without distro)
if not defined BASH_EXE (
    for /f "delims=" %%i in ('where bash.exe 2^>nul') do (
        if not defined BASH_EXE (
            echo %%i | findstr /i /c:"System32" >nul
            if errorlevel 1 set "BASH_EXE=%%i"
        )
    )
)

if defined BASH_EXE (
    echo [wrapper] using bash: %BASH_EXE%
    "%BASH_EXE%" "%SCRIPT%" %*
    exit /b %errorlevel%
)

REM ---- no Git Bash: try WSL with a REAL distro ------------------
where wsl.exe >nul 2>&1
if %errorlevel%==0 (
    wsl -e /bin/test -x /bin/bash >nul 2>&1
    if not errorlevel 1 (
        echo [wrapper] using WSL bash
        wsl -e /bin/bash "%SCRIPT:\=/%" %*
        exit /b %errorlevel%
    )
)

echo ================================================================
echo FATAL: no usable bash found.
echo.
echo Fix options ^(pick one^):
echo   1. Install Git for Windows ^(includes Git Bash^):
echo      https://git-scm.com/download/win
echo      then reopen CMD/PowerShell and retry.
echo   2. Or install a WSL distro:
echo      wsl --install -d Ubuntu
echo      ^(restart machine if prompted, then retry^).
echo.
echo Note: the error "execvpe^(/bin/bash^) failed" means WSL is
echo enabled but NO Linux distribution is installed inside it.
echo ================================================================
exit /b 1
