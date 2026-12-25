@echo off
setlocal

rem change to your WDK version
set "PATH=%PATH%;C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64"

set NAME=usbip

tracelog.exe -stop %NAME%-flt
tracelog.exe -stop %NAME%-ude
tracelog.exe -stop %NAME%-vhci-flt

if exist %NAME%-*.* del /F /Q %NAME%-*.*
tracepdb.exe -f "%~dp0..\x64\Debug\*.pdb" -s -p "%TEMP%\%NAME%"

tracelog.exe -start %NAME%-flt -guid #90c336ed-69fb-43d6-b800-1552d72d200b -f %NAME%-flt.etl -flag 0x3 -level 5
tracelog.exe -start %NAME%-ude -guid #ed18c9c5-8322-48ae-bf78-d01d898a1562 -f %NAME%-ude.etl -flag 0xF -level 5
tracelog.exe -start %NAME%-vhci-flt -guid #7c4a9b12-3e51-48d9-9f04-6a2b8c1d5e37 -f %NAME%-vhci-flt.etl -flag 0x3 -level 5
