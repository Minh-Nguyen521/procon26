@echo off
REM ============================================================
REM run_engine.bat — run OUR engine (hexudon_rest.exe) on Windows
REM (2026-12-07 port session). Companion to run_proton37_win.bat.
REM
REM Usage:
REM   run_engine.bat <game_id>          ... play one practice board
REM   run_engine.bat                    ... use HEXUDON_GAME_ID from .env
REM
REM What it does:
REM   1. Locates the exe: dist-windows\hexudon_rest.exe (prebuilt,
REM      cross-compiled) or build-win\Release\hexudon_rest.exe
REM      (if you built natively). Builds via docker-cross as a last
REM      resort if neither exists and docker is available.
REM   2. Checks .env has HEXUDON_TOKEN (clear FATAL otherwise).
REM   3. Checks curl.exe is in PATH (the REST client shells out to it).
REM   4. Sets HEXUDON_GAME_ID for this window and runs the engine.
REM      Multiple boards in parallel: open another PowerShell, run with
REM      a different game_id — the engine is fully self-contained per
REM      process (no ports, no locks needed).
REM ============================================================
setlocal

set "ROOT=%~dp0.."
set "GAME_ID=%~1"

REM ---- locate exe ------------------------------------------------
set "EXE="
if exist "%ROOT%\dist-windows\hexudon_rest.exe" set "EXE=%ROOT%\dist-windows\hexudon_rest.exe"
if not defined EXE if exist "%ROOT%\build-win\Release\hexudon_rest.exe" set "EXE=%ROOT%\build-win\Release\hexudon_rest.exe"
if not defined EXE if exist "%ROOT%\build-win\hexudon_rest.exe" set "EXE=%ROOT%\build-win\hexudon_rest.exe"

if not defined EXE (
    echo [engine] no prebuilt exe found; trying docker cross-build ^(one-time^)...
    where docker >nul 2>&1
    if errorlevel 1 (
        echo FATAL: no hexudon_rest.exe ^(dist-windows/ or build-win/^) and no docker.
        echo Fix: git pull ^(repo ships dist-windows\hexudon_rest.exe^),
        echo   or build natively: cmake -B build-win -S . ^&^& cmake --build build-win
        exit /b 1
    )
    pushd "%ROOT%"
    bash scripts/build-engine-windows.sh >nul 2>&1
    popd
    if exist "%ROOT%\dist-windows\hexudon_rest.exe" (
        set "EXE=%ROOT%\dist-windows\hexudon_rest.exe"
        echo [engine] cross-built OK
    ) else (
        echo FATAL: docker cross-build failed. See scripts\build-engine-windows.sh
        exit /b 1
    )
)

REM ---- .env sanity --------------------------------------------------
if not exist "%ROOT%\.env" (
    echo FATAL: %ROOT%\.env not found ^(holds HEXUDON_TOKEN; gitignored^).
    echo Create it:
    echo   HEXUDON_API_BASE=https://hexudon.hairbui76.id.vn
    echo   HEXUDON_TOKEN=^<your-jwt^>
    echo   HEXUDON_GAME_ID=^<board-uuid^>
    exit /b 1
)

REM ---- curl sanity (REST client shells out to it) ------------------
where curl.exe >nul 2>&1
if errorlevel 1 (
    echo FATAL: curl.exe not in PATH ^(Windows 10 1803+ ships it^).
    exit /b 1
)

REM ---- game id -----------------------------------------------------
if defined GAME_ID set "HEXUDON_GAME_ID=%GAME_ID%"

echo [engine] exe:   %EXE%
if defined GAME_ID (echo [engine] board: %GAME_ID%) else (echo [engine] board: from .env HEXUDON_GAME_ID)

pushd "%ROOT%"
"%EXE%"
popd
