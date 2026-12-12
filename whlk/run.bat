@echo off
rem run from Visual Studio Developer Prompt

setlocal
set PACK_VERSION=1.8.2
set CODEQL_HOME=D:\codeql-home
set USBIP_HOME=D:\usbip-win2
set CURDIR=%CD%

"%CODEQL_HOME%\codeql\codeql" pack download microsoft/windows-drivers@%PACK_VERSION%

call :analyze_driver "%USBIP_HOME%\drivers\ude" usbip2_ude.vcxproj usbip2_ude usbip2_ude
if errorlevel 1 goto :done

call :analyze_driver "%USBIP_HOME%\drivers\vhci_filter" vhci_filter.vcxproj usbip2_vhci_flt vhci_filter

:done
cd /d "%CURDIR%"
exit /b %ERRORLEVEL%

:analyze_driver
set DRV_HOME=%~1
set VCXPROJ=%~2
set PROJ_NAME=%~3
set SLNX_TARGET=%~4

del /Q /F "%DRV_HOME%\%PROJ_NAME%.sarif" "%DRV_HOME%\%PROJ_NAME%.DVL.XML"
rmdir /S /Q "%CODEQL_HOME%\databases"

"%CODEQL_HOME%\codeql\codeql" database create "%CODEQL_HOME%\databases" --language=cpp --source-root="%DRV_HOME%" --command="msbuild -target:%SLNX_TARGET%:rebuild -p:Configuration=Release -p:Platform=x64 -p:EnablePREfast=true -p:RunCodeAnalysis=false \"%USBIP_HOME%\usbip_win2.slnx\""
if errorlevel 1 exit /b %ERRORLEVEL%

"%CODEQL_HOME%\codeql\codeql" database analyze "%CODEQL_HOME%\databases" microsoft/windows-drivers@%PACK_VERSION%:windows-driver-suites/mustrun.qls --download --format=sarif-latest --output="%DRV_HOME%\%PROJ_NAME%.sarif"
if errorlevel 1 exit /b %ERRORLEVEL%

cd /d "%DRV_HOME%"
msbuild /t:dvl /p:Configuration="Release" /p:Platform="x64" /p:SarifTelemetryPath="%PROJ_NAME%.sarif" "%VCXPROJ%"
if errorlevel 1 exit /b %ERRORLEVEL%

powershell -ExecutionPolicy Bypass -Command "$sarif = Get-Content -Raw '%PROJ_NAME%.sarif' | ConvertFrom-Json; $sarif.runs | ForEach-Object { $_.results } | ForEach-Object { $loc = $_.locations | Select-Object -First 1; [PSCustomObject]@{ RuleId = $_.ruleId; File = if ($loc.physicalLocation.artifactLocation.uri) { $loc.physicalLocation.artifactLocation.uri } else { 'N/A' }; Line = if ($loc.physicalLocation.region.startLine) { $loc.physicalLocation.region.startLine } else { 'N/A' } } } | Format-Table -AutoSize"
powershell -Command "Get-Content -Raw '%PROJ_NAME%.sarif' | ConvertFrom-Json | ConvertTo-Json -Depth 100 | Set-Content '%PROJ_NAME%.sarif'"
exit /b 0
