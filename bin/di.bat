@echo off
setlocal

rem del /F "%SystemRoot%\INF\setupapi.*.log"
set "INSTALLER="
for %%F in ("%~dp0..\x64\Debug\USBip-*-x64-Debug.exe") do set "INSTALLER=%%~fF"
if not defined INSTALLER (
        echo Debug installer not found in "%~dp0..\x64\Debug\". >&2
        exit /b 1
)

"%INSTALLER%" /VERYSILENT /NORESTART
