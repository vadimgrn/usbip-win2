@echo off
setlocal

rem change to your WDK version
set "PATH=%PATH%;C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64"

set NAME=usbip
set TRACE_FORMAT_PREFIX=[%%9]%%3!04x! %%!LEVEL! %%!FUNC!:

tracelog.exe -stop %NAME%-flt
tracelog.exe -stop %NAME%-ude
tracelog.exe -stop %NAME%-vhci-flt

tracefmt.exe -nosummary -p "%TEMP%\%NAME%" -o %NAME%-flt.txt %NAME%-flt.etl
tracefmt.exe -nosummary -p "%TEMP%\%NAME%" -o %NAME%-ude.txt %NAME%-ude.etl
tracefmt.exe -nosummary -p "%TEMP%\%NAME%" -o %NAME%-vhci-flt.txt %NAME%-vhci-flt.etl

where /q sed.exe && (
        sed.exe -i "s/TRACE_LEVEL_CRITICAL/CRT/;s/TRACE_LEVEL_ERROR/ERR/;s/TRACE_LEVEL_WARNING/WRN/;s/TRACE_LEVEL_INFORMATION/INF/;s/TRACE_LEVEL_VERBOSE/VRB/" %NAME%-*.txt
        sed.exe -i "s/`anonymous namespace':://g" %NAME%-*.txt
        if exist sed* del /F /Q sed*
)
