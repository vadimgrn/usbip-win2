@echo off
setlocal

rem del /F "%SystemRoot%\INF\setupapi.*.log"
set "UNINS=%ProgramFiles%\USBip\unins000.exe"
if exist "%UNINS%" "%UNINS%" /VERYSILENT /NORESTART
