@echo off
rem Run from a Visual Studio Developer Command Prompt

setlocal
set "PACK_VERSION=1.8.2"
if not defined CODEQL_HOME set "CODEQL_HOME=D:\codeql-home"
for %%I in ("%~dp0..") do set "USBIP_HOME=%%~fI"
set "CURDIR=%CD%"

"%CODEQL_HOME%\codeql\codeql" pack download microsoft/windows-drivers@%PACK_VERSION%
if errorlevel 1 goto :done

call :analyze_driver "%USBIP_HOME%\drivers\ude" usbip2_ude.vcxproj usbip2_ude usbip2_ude
if errorlevel 1 goto :done

call :analyze_driver "%USBIP_HOME%\drivers\ude_filter" ude_filter.vcxproj usbip2_filter ude_filter
if errorlevel 1 goto :done

call :analyze_driver "%USBIP_HOME%\drivers\vhci_filter" vhci_filter.vcxproj usbip2_vhci_flt vhci_filter

:done
set "EXIT_CODE=%ERRORLEVEL%"
cd /d "%CURDIR%"
exit /b %EXIT_CODE%

:analyze_driver
set "DRV_HOME=%~1"
set "VCXPROJ=%~2"
set "PROJ_NAME=%~3"
set "SLNX_TARGET=%~4"

if exist "%DRV_HOME%\%PROJ_NAME%.sarif" del /Q /F "%DRV_HOME%\%PROJ_NAME%.sarif"
if exist "%DRV_HOME%\%PROJ_NAME%.DVL.XML" del /Q /F "%DRV_HOME%\%PROJ_NAME%.DVL.XML"
if exist "%CODEQL_HOME%\databases" rmdir /S /Q "%CODEQL_HOME%\databases"

"%CODEQL_HOME%\codeql\codeql" database create "%CODEQL_HOME%\databases" --language=cpp --source-root="%DRV_HOME%" --command="msbuild -target:%SLNX_TARGET%:rebuild -p:Configuration=Release -p:Platform=x64 -p:EnablePREfast=true -p:RunCodeAnalysis=false \"%USBIP_HOME%\usbip_win2.slnx\""
if errorlevel 1 exit /b %ERRORLEVEL%

"%CODEQL_HOME%\codeql\codeql" database analyze "%CODEQL_HOME%\databases" microsoft/windows-drivers@%PACK_VERSION%:windows-driver-suites/mustrun.qls --download --format=sarif-latest --output="%DRV_HOME%\%PROJ_NAME%.sarif"
if errorlevel 1 exit /b %ERRORLEVEL%

cd /d "%DRV_HOME%"
msbuild /t:dvl /p:Configuration="Release" /p:Platform="x64" /p:SarifTelemetryPath="%PROJ_NAME%.sarif" "%VCXPROJ%"
if errorlevel 1 exit /b %ERRORLEVEL%

powershell -NoProfile -ExecutionPolicy Bypass -Command "$path = (Resolve-Path '%PROJ_NAME%.sarif').Path; $sarif = [System.IO.File]::ReadAllText($path, [System.Text.Encoding]::UTF8) | ConvertFrom-Json; $sarif.runs | ForEach-Object { $_.results } | ForEach-Object { $loc = $_.locations | Select-Object -First 1; [PSCustomObject]@{ RuleId = $_.ruleId; File = if ($loc.physicalLocation.artifactLocation.uri) { $loc.physicalLocation.artifactLocation.uri } else { 'N/A' }; Line = if ($loc.physicalLocation.region.startLine) { $loc.physicalLocation.region.startLine } else { 'N/A' } } } | Format-Table -AutoSize"
if errorlevel 1 exit /b %ERRORLEVEL%

powershell -NoProfile -Command "$path = (Resolve-Path '%PROJ_NAME%.sarif').Path; $json = [System.IO.File]::ReadAllText($path, [System.Text.Encoding]::UTF8) | ConvertFrom-Json | ConvertTo-Json -Depth 100; [System.IO.File]::WriteAllText($path, $json, [System.Text.UTF8Encoding]::new($false))"
if errorlevel 1 exit /b %ERRORLEVEL%

exit /b 0
