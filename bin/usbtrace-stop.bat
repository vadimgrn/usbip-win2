@echo off
setlocal

rem change to your WDK version
set "PATH=%PATH%;C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64"

set NAME=usbtrace

logman stop -n %NAME%
logman delete -n %NAME%
move /Y "%SystemRoot%\Tracing\%NAME%_000001.etl" ".\%NAME%.etl"

set TRACE_FORMAT_PREFIX=[%%9]%%3!04x! %%!LEVEL! %%!FUNC!:
tracefmt.exe -nosummary -o "%NAME%.txt" "%NAME%.etl"
