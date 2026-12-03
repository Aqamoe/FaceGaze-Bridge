@echo off
setlocal EnableExtensions
rem ---------------------------------------------------------------------------
rem One-click launcher for a *debuggable* control panel (CDP on --debug-port).
rem
rem Run it by DOUBLE-CLICKING it, not from an elevated automation shell: WebView2
rem cannot start its renderer process there, the page never loads and CDP only
rem shows an empty target. See AGENT.md 3.4 for the whole story.
rem
rem Usage (all optional): ui_debug.cmd [cdp_port] [panel_port] [ui_exe]
rem   defaults:      9222        8787      build\windows-vs2022\bin\Debug\FaceGaze Bridge.exe
rem ---------------------------------------------------------------------------

set "CDP_PORT=%~1"
if "%CDP_PORT%"=="" set "CDP_PORT=9222"
set "PANEL_PORT=%~2"
if "%PANEL_PORT%"=="" set "PANEL_PORT=8787"

set "UI_EXE=%~3"
rem An explicit path is taken as-is: silently falling back would send the probe to
rem a different binary than the one the caller asked about.
if defined UI_EXE goto :check_exe
set "UI_EXE=%~dp0..\build\windows-vs2022\bin\Debug\FaceGaze Bridge.exe"
if not exist "%UI_EXE%" set "UI_EXE=%~dp0..\dist\FaceGaze Bridge.exe"
:check_exe
if not exist "%UI_EXE%" goto :missing

set "UDF=%TEMP%\fgb-ui-debug-%CDP_PORT%"
set "PROBE_CAL=%TEMP%\fgb-probe-calibration.ini"
set "PROBE_OUT=%TEMP%\fgb-probe-outputs.ini"
set "PROBE_PROF=%TEMP%\fgb-probe-profiles"

rem One CDP port can only serve one page: a second launch on the same port would
rem share the first one's browser process and the probe would attach to the wrong
rem window. Refuse instead of guessing.
netstat -ano | findstr /c:"LISTENING" | findstr /c:":%CDP_PORT% " >nul 2>&1
if not errorlevel 1 goto :cdp_busy

netstat -ano | findstr /c:"LISTENING" | findstr /c:":%PANEL_PORT% " >nul 2>&1
if errorlevel 1 goto :spawn

:attach
rem An engine is already answering: the shell just connects. Whatever it writes
rem (calibration, outputs) lands in the user's real files, so say it out loud.
echo [ui_debug] engine already listening on %PANEL_PORT%, attaching to it.
echo [ui_debug] warning: that engine uses the REAL calibration/outputs files.
start "" "%UI_EXE%" --port %PANEL_PORT% --debug-port %CDP_PORT% --user-data "%UDF%"
goto :done

:spawn
rem No engine yet: the shell starts one itself and forwards the unknown args to it.
rem Point calibration/outputs at %TEMP% so running the UI probe never overwrites
rem the files a user actually plays with.
echo [ui_debug] no engine on %PANEL_PORT%, starting one with temporary configs.
start "" "%UI_EXE%" --port %PANEL_PORT% --debug-port %CDP_PORT% --user-data "%UDF%" ^
 --no-update-check ^
 --calibration "%PROBE_CAL%" ^
 --outputs-config "%PROBE_OUT%" ^
 --outputs-profiles "%PROBE_PROF%"
goto :done

:done
echo [ui_debug] panel  http://127.0.0.1:%PANEL_PORT%/
echo [ui_debug] cdp    ws://127.0.0.1:%CDP_PORT%   (user data: %UDF%)
echo [ui_debug] probe  python tools\probe_ui.py %CDP_PORT% %PANEL_PORT%
rem Only wait when someone double-clicked us; a terminal call should return.
echo %cmdcmdline% | findstr /i /c:"%~nx0" >nul && pause
exit /b 0

:cdp_busy
echo [ui_debug] debug port %CDP_PORT% is already in use by another window.
echo [ui_debug] close it, or pick another port:  ui_debug.cmd 9333 %PANEL_PORT%
echo %cmdcmdline% | findstr /i /c:"%~nx0" >nul && pause
exit /b 1

:missing
echo [ui_debug] UI binary not found. Build it first:
echo     cmake --preset windows-vs2022
echo     cmake --build --preset windows-vs2022 --parallel
pause
exit /b 1
