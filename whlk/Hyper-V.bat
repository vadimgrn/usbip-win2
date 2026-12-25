@echo off
setlocal

for /f "delims=" %%i in ('dir /b "%SystemRoot%\servicing\Packages\*Hyper-V*.mum" 2^>nul') do (
        dism /online /norestart /add-package:"%SystemRoot%\servicing\Packages\%%i"
)
dism /online /enable-feature /featurename:Microsoft-Hyper-V /All /LimitAccess
