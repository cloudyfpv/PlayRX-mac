@echo off
rem Sets the WinUSB driver on the RTL8812BU USB Wi-Fi adapters plugged in now, so Play RX can use
rem them as receivers (the adapter stops working as Wi-Fi). Uses libwdi's wdi-simple (the library behind Zadig).
rem   setup-adapters.cmd          from the Start menu: asks for admin rights, lists the adapters, asks, shows what it did
rem   setup-adapters.cmd /list    lists them only (setup shows this and asks); exit codes of find-adapters.ps1
rem   setup-adapters.cmd /quiet   from setup, after asking (already admin): exit code 0 if an adapter was set up.
rem                               Refuses (3) when one is built into the PC, unless /builtin follows
setlocal
set FIND=powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0find-adapters.ps1"
if /i "%~1"=="/list" (
  %FIND%
  goto :listed
)
set QUIET=
if /i "%~1"=="/quiet" set QUIET=1

net session >nul 2>&1
if errorlevel 1 (
  if defined QUIET exit /b 2
  echo Asking for administrator rights to install the driver...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b 0
)

set WDI="%~dp0wdi-simple.exe"
set DEST="%TEMP%\play-adapters-driver"
set OK=0
if defined QUIET (%FIND% >nul) else (
  echo RTL8812BU adapters plugged in:
  echo.
  %FIND%
)
set FOUND=%ERRORLEVEL%
if %FOUND%==1 goto :none
if defined QUIET (
  if %FOUND%==0 goto :go
  if %FOUND%==3 if /i "%~2"=="/builtin" goto :go
  exit /b %FOUND%
)
echo.
if %FOUND%==0 (
  echo They become video receivers and stop working as Wi-Fi adapters. Nothing else on this PC is changed.
  echo.
  choice /c YN /n /m "Set them up? [Y/N] "
  if errorlevel 2 goto :no
  goto :go
)
if %FOUND%==3 (
  echo STOP: one of these looks like this PC's own Wi-Fi. Setting it up would take that Wi-Fi away,
  echo and it cannot be told apart from a receiver with the same USB ID.
) else (
  echo Could not check which adapters are plugged in, or whether one is this PC's own Wi-Fi.
  echo Unplug your receivers: if this PC's Wi-Fi still works and is not an RTL8812BU, it is safe to go on.
)
echo.
set ANSWER=
set /p ANSWER=Type YES to set them up anyway, or just press Enter to leave everything as it is: 
if /i not "%ANSWER%"=="YES" goto :no

:go
set IDS="%TEMP%\play-adapters-ids.txt"
%FIND% -Ids >%IDS% 2>nul
rem (could not look, and told to go on: every ID the app knows. RTL8812BU: Realtek's own ID (Cudy AC1300 and most
rem  others), TP-Link Archer T4U v3, T3U and T3U Plus)
if "%FOUND%"=="9" (
  for %%D in ("0x0bda 0xb812" "0x2357 0x0115" "0x2357 0x0116" "0x2357 0x012d" "0x2357 0x0138") do call :one %%~D
) else (
  for /f "usebackq tokens=1,2" %%A in (%IDS%) do call :one %%A %%B
)
del %IDS% >nul 2>&1
if not defined QUIET (
  echo.
  if %OK%==1 (echo Done: the adapters above now use WinUSB. Unplug and replug them, then start Play RX.) else (echo No adapter was set up. Unplug them, plug them back in, then run this again.)
  echo.
  pause
)
if %OK%==1 exit /b 0
exit /b 1

:none
if not defined QUIET (
  echo   none. Plug the adapters in, then run this again.
  echo.
  pause
)
exit /b 1

:no
echo Nothing was changed.
echo.
pause
exit /b 1

:listed
exit /b %ERRORLEVEL%

:one
set VID=%1
set PID=%2
if not defined QUIET echo Setting up %VID%:%PID% ...
if defined QUIET (
  %WDI% --vid %VID% --pid %PID% --type 0 --name "RTL8812BU (Play RX receiver)" --manufacturer "Play RX" --inf rtl8812bu_winusb.inf --dest %DEST% --silent
) else (
  %WDI% --vid %VID% --pid %PID% --type 0 --name "RTL8812BU (Play RX receiver)" --manufacturer "Play RX" --inf rtl8812bu_winusb.inf --dest %DEST% --progressbar
)
if not errorlevel 1 if errorlevel 0 (
  set OK=1
  if not defined QUIET echo   %VID%:%PID%: WinUSB installed
)
exit /b 0
