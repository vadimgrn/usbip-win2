@echo off
setlocal

call "%~dp0dr.bat"
if errorlevel 1 exit /b %ERRORLEVEL%

call "%~dp0va.bat"
if errorlevel 1 exit /b %ERRORLEVEL%

call "%~dp0di.bat"
