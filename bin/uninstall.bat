@echo off
setlocal

set "HWID=ROOT\USBIP_WIN2\UDE"
set "APPDIR=%ProgramFiles%\USBip"

if exist "%APPDIR%\devnode.exe" "%APPDIR%\devnode.exe" remove %HWID% root
rem Alternative command since Windows 11, version 21H2:
rem pnputil.exe /remove-device /deviceid %HWID% /subtree

rem WARNING: use %%P and %%~nxP if you run this command in a .bat file
for /f "delims=" %%P in ('findstr /M /L /Q:u "usbip2_filter usbip2_ude" "%SystemRoot%\INF\oem*.inf"') do (
        pnputil.exe /delete-driver "%%~nxP" /uninstall /force
)

if exist "%APPDIR%" rd /S /Q "%APPDIR%"
