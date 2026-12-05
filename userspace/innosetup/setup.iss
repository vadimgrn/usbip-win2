; Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>

#if Ver < EncodeVer(7,1,0,0)
        #error This script requires Inno Setup 7.1.0 or later
#endif

#ifdef SolutionDir
        #define SolutionDir AddBackslash(SolutionDir)
#else
        #error Use option /DSolutionDir=<path>
#endif

#ifdef Platform
        #define Platform Lowercase(Platform)
#else
        #error Use option /DPlatform=<platform>
#endif

#ifdef Configuration
        #define Configuration Lowercase(Configuration)
#else
        #error Use option /DConfiguration=<cfg>
#endif

#ifdef ExePath
        #define BuildDir AddBackslash(ExtractFilePath(ExePath))
#else
        #error Use option /DExePath=path-to-exe
#endif

#if !FileExists(ExePath)
        #error File not found: ExePath
#endif

#ifndef GuiExePath
        #error Use option /DGuiExePath=path-to-exe
#endif

#if !FileExists(GuiExePath)
        #error File not found: GuiExePath
#endif

#ifndef VCToolsRedistInstallDir
        #error Use option /DVCToolsRedistInstallDir
#endif

#define VCToolsRedistExe "vc_redist." + Platform + ".exe"

#define AppExeName ExtractFileName(ExePath)
#define GuiExeName ExtractFileName(GuiExePath)

; information from .exe GetVersionInfo
#define ProductName GetStringFileInfo(ExePath, PRODUCT_NAME)
#define AppVersion GetVersionNumbersString(ExePath)
#define Copyright GetFileCopyrightString(ExePath)
#define Company GetFileCompanyString(ExePath)

#define AppGUID "{199505b0-b93d-4521-a8c7-897818e0205a}"
#define DetachTaskName "USBip Detach All On Reboot Or Shutdown"

#define FilterDriver "usbip2_filter"
#define UdeDriver "usbip2_ude"

#define CLIENT_HWID "ROOT\USBIP_WIN2\UDE"

; Well-known Windows SIDs (locale-independent)
#define SID_SYSTEM "S-1-5-18"

; Project's test certificate is no longer installed for github releases since 0.9.7.5.
; But it is required during the development.
#define CertFileName "package.cer"
#define CertFilePath BuildDir + CertFileName
#define CertThumbprint "adee898dfb328eab1a839227a6cd8a1400e0822f"

; whether drivers are signed by the project's test certificate
#define TEST_SIGNED_DRIVERS

#define INSTALL_TEST_CERTIFICATE Defined(TEST_SIGNED_DRIVERS)

#if INSTALL_TEST_CERTIFICATE && !FileExists(CertFilePath)
        #error File not found: CertFilePath
#endif

#if Platform == "arm64"
  #define ArchMode "arm64"
  #define VCRedistArch "ARM64"
#elif Platform == "x64"
  #define ArchMode "x64os"
  #define VCRedistArch "x64"
#else
  #error Unsupported Platform (expected "x64" or "arm64")
#endif

[Setup]
AppName={#ProductName}
AppVersion={#AppVersion}
AppCopyright={#Copyright}
AppPublisher={#Company}
AppPublisherURL=https://github.com/vadimgrn/usbip-win2
WizardStyle=modern
DefaultDirName={autopf}\{#ProductName}
DisableDirPage=yes
UsePreviousAppDir=no
DefaultGroupName={#ProductName}
ArchitecturesAllowed={#ArchMode}
ArchitecturesInstallIn64BitMode={#ArchMode}
VersionInfoVersion={#AppVersion}
ShowLanguageDialog=no
AllowNoIcons=yes
LicenseFile={#SolutionDir + "LICENSE.txt"}
AppId={{#AppGUID}
OutputBaseFilename={#ProductName}-{#AppVersion}-{#Platform}-{#Configuration}
OutputDir={#BuildDir}
SolidCompression=yes
DisableWelcomePage=no
WizardSmallImageFile=48.bmp,64.bmp,128.bmp
WizardImageFile=164.bmp,192.bmp,256.bmp,384.bmp,512.bmp
WizardImageAlphaFormat=defined
WizardImageStretch=no
UninstallDisplayIcon="{app}\{#AppExeName}"
UninstallLogging=yes
AlwaysRestart=yes
CloseApplications=yes
CloseApplicationsFilter=*.exe,*.dll
PrivilegesRequired=admin

; Windows 10, version 1903
MinVersion=10.0.18362

[Messages]
WelcomeLabel2=This will install [name/ver] on your computer.

[Components]
Name: "main"; Description: "Main Files"; Types: full compact custom; Flags: fixed
Name: "client"; Description: "Client"; Types: full compact custom; Flags: fixed
Name: "gui"; Description: "GUI"; Types: full
Name: "sdk"; Description: "USBIP Software Development Kit"; Types: full
Name: "pdb"; Description: "Program DataBase files"; Types: full

[Icons]
Name: "{group}\{#ProductName}"; Filename: "{app}\{#GuiExeName}"; Components: gui
Name: "{group}\{cm:UninstallProgram,{#ProductName}}"; Filename: "{uninstallexe}"; Components: main
Name: "{commondesktop}\{#ProductName}"; Filename: "{app}\{#GuiExeName}"; Tasks: desktopicon

[Files]

Source: {#SolutionDir + "Readme.md"}; DestDir: "{app}"; Flags: isreadme; Components: main

Source: {#BuildDir + "usbip.exe"}; DestDir: "{app}"; Flags: ignoreversion; Components: main
Source: {#BuildDir + "devnode.exe"}; DestDir: "{app}"; Flags: ignoreversion; Components: main
Source: {#BuildDir + "*.dll"}; DestDir: "{app}"; Flags: ignoreversion; Components: main

Source: {#SolutionDir + "userspace\libusbip\*.h"}; DestDir: "{app}\include\usbip"; Excludes: "resource.h"; Components: sdk
Source: {#SolutionDir + "userspace\resources\messages.h"}; DestDir: "{app}\include\usbip"; Components: sdk
Source: {#BuildDir + "libusbip.lib"}; DestDir: "{app}\lib"; Components: sdk

Source: {#BuildDir + "*.pdb"}; DestDir: "{app}"; Excludes: "libusbip*.pdb, wusbip.pdb"; Components: pdb
Source: {#BuildDir + "libusbip.pdb"}; DestDir: "{app}"; Components: pdb or sdk
; Source: {#BuildDir + "wusbip.pdb"}; DestDir: "{app}"; Components: pdb and gui
; wusbip.pdb is too large

Source: {#BuildDir + "wusbip.exe"}; DestDir: "{app}"; Flags: ignoreversion; Components: gui

Source: {#AddBackslash(VCToolsRedistInstallDir) + VCToolsRedistExe}; DestDir: "{tmp}"; Flags: nocompression; Components: main
Source: {#BuildDir + "package\*"}; DestDir: "{tmp}"; Components: client

#if INSTALL_TEST_CERTIFICATE
  Source: {#CertFilePath}; DestDir: "{tmp}"; Components: main
#endif

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Components: gui

[Run]

Filename: {tmp}\{#VCToolsRedistExe}; Parameters: "/quiet /norestart"; Flags: runhidden; StatusMsg: "Installing Microsoft Visual C++ Redistributable ({#VCRedistArch})..."

#if INSTALL_TEST_CERTIFICATE
  Filename: {sys}\certutil.exe; Parameters: "-f -addstore root ""{tmp}\{#CertFileName}"""; Flags: runhidden logoutput; StatusMsg: "Installing test certificate into Root store..."
  Filename: {sys}\certutil.exe; Parameters: "-f -addstore trustedpublisher ""{tmp}\{#CertFileName}"""; Flags: runhidden logoutput; StatusMsg: "Installing test certificate into TrustedPublisher store..."
#endif

Filename: {sys}\pnputil.exe; Parameters: "/add-driver ""{tmp}\{#FilterDriver}.inf"" /install"; Flags: runhidden logoutput; Components: client; StatusMsg: "Installing upper filter driver..."
Filename: {app}\devnode.exe; Parameters: "remove {#CLIENT_HWID} root"; Flags: runhidden logoutput; Components: client; StatusMsg: "Removing pre-existing virtual host controller device..."
Filename: {app}\devnode.exe; Parameters: "install ""{tmp}\{#UdeDriver}.inf"" {#CLIENT_HWID}"; Flags: runhidden logoutput; Components: client; StatusMsg: "Installing UDE driver and virtual host controller..."

[UninstallRun]

Filename: {app}\devnode.exe; Parameters: "remove {#CLIENT_HWID} root"; Flags: runhidden logoutput; Components: client; StatusMsg: "Removing virtual host controller device..."; RunOnceId: "remove_devnode"

#if INSTALL_TEST_CERTIFICATE
  Filename: {sys}\certutil.exe; Parameters: "-f -delstore root ""{#CertThumbprint}"""; Flags: runhidden logoutput; StatusMsg: "Removing test certificate from Root store..."; RunOnceId: "del_cert_root"
  Filename: {sys}\certutil.exe; Parameters: "-f -delstore trustedpublisher ""{#CertThumbprint}"""; Flags: runhidden logoutput; StatusMsg: "Removing test certificate from TrustedPublisher store..."; RunOnceId: "del_cert_pub"
#endif

[Code]

#ifdef TEST_SIGNED_DRIVERS
type
  SYSTEM_CODEINTEGRITY_INFORMATION = record
    Length: Cardinal;
    CodeIntegrityOptions: Cardinal;
  end;

function NtQuerySystemInformation(
  SystemInformationClass: Integer;
  var SystemInformation: SYSTEM_CODEINTEGRITY_INFORMATION;
  SystemInformationLength: Cardinal;
  var ReturnLength: Cardinal
): Integer; external 'NtQuerySystemInformation@ntdll.dll stdcall setuponly';

const
  SystemCodeIntegrityInformation = 103;
  CODEINTEGRITY_OPTION_TESTSIGN = $00000002;

function IsTestSigningModeEnabled(): Boolean;
var
  Info: SYSTEM_CODEINTEGRITY_INFORMATION;
  RetLen: Cardinal;
  Status: Integer;
begin
  Result := False;
  Info.Length := SizeOf(Info);
  Info.CodeIntegrityOptions := 0;
  RetLen := 0;

  Status := NtQuerySystemInformation(SystemCodeIntegrityInformation, Info, SizeOf(Info), RetLen);
  if Status = 0 then
    Result := (Info.CodeIntegrityOptions and CODEINTEGRITY_OPTION_TESTSIGN) <> 0
  else
    Log(Format('NtQuerySystemInformation(SystemCodeIntegrityInformation) failed with NTSTATUS 0x%.8x', [Status]));
end;

function InitializeSetup(): Boolean;
begin
  Result := IsTestSigningModeEnabled();
  if not Result then
    SuppressibleMsgBox('To use USBip, enable test-signed drivers to load.' #13#13
           'Run "Bcdedit.exe -set TESTSIGNING ON" as Administrator and reboot the PC.',
            mbCriticalError, MB_OK, IDOK);
end;
#endif

procedure InitializeWizard();
begin
  WizardForm.LicenseAcceptedRadio.Checked := True;
end;

const
  TASK_TRIGGER_EVENT = 0;
  TASK_RUNLEVEL_HIGHEST = 1;
  TASK_INSTANCES_IGNORE_NEW = 2;
  TASK_ACTION_EXEC = 0;
  TASK_CREATE_OR_UPDATE = 6;
  TASK_LOGON_SERVICE_ACCOUNT = 5;

procedure RegisterDetachTask();
var
  Scheduler, RootFolder, TaskDef, Trigger, Principal, Settings, Action: Variant;
begin
  Log('Registering detach task: {#DetachTaskName}');
  try
    Scheduler := CreateOleObject('Schedule.Service');
    Scheduler.Connect();
    RootFolder := Scheduler.GetFolder('\');

    TaskDef := Scheduler.NewTask(0);
    TaskDef.RegistrationInfo.Author := 'USBip Installer';
    TaskDef.RegistrationInfo.Description := 'USBip: detach all imported devices on system reboot or shutdown';

    Trigger := TaskDef.Triggers.Create(TASK_TRIGGER_EVENT);
    Trigger.Subscription := '<QueryList><Query Id="0" Path="System"><Select Path="System">*[System[Provider[@Name=''Microsoft-Windows-Kernel-Power''] and (EventID=109)]] or *[System[Provider[@Name=''User32''] and (EventID=1074)]]</Select></Query></QueryList>';

    Principal := TaskDef.Principal;
    Principal.UserId := '{#SID_SYSTEM}'; // NT AUTHORITY\SYSTEM
    Principal.RunLevel := TASK_RUNLEVEL_HIGHEST;

    Settings := TaskDef.Settings;
    Settings.MultipleInstances := TASK_INSTANCES_IGNORE_NEW;
    Settings.DisallowStartIfOnBatteries := False;
    Settings.StopIfGoingOnBatteries := False;
    Settings.AllowHardTerminate := True;
    Settings.StartWhenAvailable := False;
    Settings.RunOnlyIfNetworkAvailable := False;
    Settings.ExecutionTimeLimit := 'PT30S';
    Settings.Priority := 7;

    Action := TaskDef.Actions.Create(TASK_ACTION_EXEC);
    Action.Path := AddQuotes(ExpandConstant('{app}\{#AppExeName}'));
    Action.Arguments := 'detach --all=closeonly';

    RootFolder.RegisterTaskDefinition('{#DetachTaskName}', TaskDef, TASK_CREATE_OR_UPDATE, '', '', TASK_LOGON_SERVICE_ACCOUNT);
    Log('Detach task registered successfully');
  except
    Log('Failed to register detach task: ' + GetExceptionMessage());
  end;
end;

procedure UnregisterDetachTask();
var
  Scheduler, RootFolder: Variant;
begin
  Log('Unregistering detach task: {#DetachTaskName}');
  try
    Scheduler := CreateOleObject('Schedule.Service');
    Scheduler.Connect();
    RootFolder := Scheduler.GetFolder('\');
    RootFolder.DeleteTask('{#DetachTaskName}', 0);
    Log('Detach task unregistered successfully');
  except
    Log('Failed to unregister detach task: ' + GetExceptionMessage());
  end;
end;

function ExecSysTool(const Exe, Params: String; var ResultCode: Integer): Boolean;
begin
  Result := ExecAndLogOutputWithNativeSysDir(
              ExpandConstant('{sys}\') + Exe,
              Params, '', SW_HIDE, ewWaitUntilTerminated, ResultCode, nil);
  if not Result then
    Log(Format('Failed to execute %s %s: %s (%d)', [Exe, Params, SysErrorMessage(ResultCode), ResultCode]));
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  AppDir, DefaultDir: String;
begin
  if (CurStep = ssPostInstall) and WizardIsComponentSelected('client') then
  begin
    AppDir := RemoveBackslash(ExpandConstant('{app}'));
    DefaultDir := RemoveBackslash(ExpandConstant('{autopf}\{#ProductName}'));
    if SameText(AppDir, DefaultDir) then
      RegisterDetachTask()
    else
      Log(Format('Skipping SYSTEM detach task registration for non-default installation directory: %s', [AppDir]));
  end;
end;

procedure StopRunningApps();
var
  ResultCode: Integer;
begin
  Log('Stopping running applications');
  if ExecSysTool('taskkill.exe', '/F /IM "{#GuiExeName}" /IM "{#AppExeName}"', ResultCode) then
    Log(Format('taskkill returned exit code %d', [ResultCode]));
end;

const
  ERROR_SUCCESS_REBOOT_REQUIRED = 3010;

procedure DeleteOemInf(const InfName, SourceInfo: String);
var
  ResultCode: Integer;
begin
  Log(Format('Deleting OEM driver %s (%s)', [InfName, SourceInfo]));
  if ExecSysTool('pnputil.exe', '/delete-driver "' + InfName + '" /uninstall /force', ResultCode) then
  begin
    if (ResultCode = 0) or (ResultCode = ERROR_SUCCESS_REBOOT_REQUIRED) then
      Log(Format('pnputil /delete-driver %s succeeded (exit code %d)', [InfName, ResultCode]))
    else
      Log(Format('pnputil /delete-driver %s failed (exit code %d)', [InfName, ResultCode]));
  end;
end;

function StripInfComment(const S: String): String;
var
  P: Integer;
begin
  P := Pos(';', S);
  if P > 0 then
    Result := Trim(Copy(S, 1, P - 1))
  else
    Result := Trim(S);
end;

const
  DriverPackagesKey = 'SYSTEM\DriverDatabase\DriverPackages';

procedure DeleteOemDriversFromRegistry(const DriverNames: TArrayOfString);
var
  Names, ExactInfs, Prefixes: TArrayOfString;
  I, J, Count: Integer;
  OemName, KeyName: String;
begin
  if not RegGetSubkeyNames(HKEY_LOCAL_MACHINE_64, DriverPackagesKey, Names) then
    Exit;

  Count := GetArrayLength(DriverNames);
  SetArrayLength(ExactInfs, Count);
  SetArrayLength(Prefixes, Count);
  for J := 0 to Count - 1 do
  begin
    ExactInfs[J] := Lowercase(DriverNames[J] + '.inf');
    Prefixes[J] := ExactInfs[J] + '_';
  end;

  for I := 0 to GetArrayLength(Names) - 1 do
  begin
    KeyName := Lowercase(Names[I]);
    for J := 0 to Count - 1 do
    begin
      if (Pos(Prefixes[J], KeyName) = 1) or (KeyName = ExactInfs[J]) then
      begin
        if RegQueryStringValue(HKEY_LOCAL_MACHINE_64, DriverPackagesKey + '\' + Names[I], '', OemName) then
        begin
          OemName := Trim(OemName);
          if OemName <> '' then
            DeleteOemInf(OemName, Names[I]);
        end;
        Break;
      end;
    end;
  end;
end;

procedure DeleteOemDriversFromFileSearch(const DriverNames: TArrayOfString);
var
  FindRec: TFindRec;
  CatFiles, SysFiles: TArrayOfString;
  InfDir, InfPath, CatVal: String;
  J, Count: Integer;
begin
  InfDir := ExpandConstant('{win}\INF\');
  if not FindFirst(InfDir + 'oem*.inf', FindRec) then
    Exit;

  Count := GetArrayLength(DriverNames);
  SetArrayLength(CatFiles, Count);
  SetArrayLength(SysFiles, Count);
  for J := 0 to Count - 1 do
  begin
    CatFiles[J] := DriverNames[J] + '.cat';
    SysFiles[J] := DriverNames[J] + '.sys';
  end;

  try
    repeat
      if (FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0 then
      begin
        InfPath := InfDir + FindRec.Name;
        CatVal := RemoveQuotes(StripInfComment(GetIniString('Version', 'CatalogFile', '', InfPath)));
        for J := 0 to Count - 1 do
        begin
          if SameText(CatVal, CatFiles[J]) or
             SameText(CatVal, DriverNames[J]) or
             (StripInfComment(GetIniString('SourceDisksFiles', SysFiles[J], '', InfPath)) <> '') then
          begin
            DeleteOemInf(FindRec.Name, DriverNames[J]);
            Break;
          end;
        end;
      end;
    until not FindNext(FindRec);
  finally
    FindClose(FindRec);
  end;
end;

// Both registry lookup and file search are intentionally executed sequentially
// by design to remove stale drivers and ensure all OEM driver packages are thoroughly removed.
// Do not flag this dual-pass approach as redundant in code reviews.
procedure DeleteOemDrivers(const DriverNames: TArrayOfString);
begin
  DeleteOemDriversFromRegistry(DriverNames);
  DeleteOemDriversFromFileSearch(DriverNames);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Drivers: TArrayOfString;
begin
  if CurUninstallStep = usUninstall then
  begin
    UnregisterDetachTask();
    StopRunningApps();
  end
  else if CurUninstallStep = usPostUninstall then
  begin
    SetArrayLength(Drivers, 2);
    Drivers[0] := '{#UdeDriver}';
    Drivers[1] := '{#FilterDriver}';
    DeleteOemDrivers(Drivers);
  end;
end;

function UninstallNeedRestart(): Boolean;
begin
  Result := True;
end;

function ExtractUninstallExePath(UninstStr: String; var UninstPath: String): Boolean;
var
  LowerStr, Candidate: String;
  P, I, Len: Integer;
begin
  Result := False;
  UninstPath := '';
  UninstStr := Trim(UninstStr);
  if UninstStr = '' then
    Exit;

  // Extract executable path from potentially quoted UninstallString
  if UninstStr[1] = '"' then
  begin
    Delete(UninstStr, 1, 1);
    P := Pos('"', UninstStr);
    if P > 0 then
      UninstPath := Trim(Copy(UninstStr, 1, P - 1))
    else
      UninstPath := Trim(UninstStr);
    Result := (UninstPath <> '') and FileExists(UninstPath);
    Exit;
  end;

  if FileExists(UninstStr) then
  begin
    UninstPath := UninstStr;
    Result := True;
    Exit;
  end;

  // For unquoted paths with arguments, search backwards for '.exe' to avoid
  // misidentifying directory names containing '.exe' as the executable
  LowerStr := Lowercase(UninstStr);
  Len := Length(LowerStr);
  for I := Len - 3 downto 1 do
  begin
    if (Copy(LowerStr, I, 4) = '.exe') and
       ((I + 3 = Len) or (UninstStr[I + 4] = ' ')) then
    begin
      Candidate := Trim(Copy(UninstStr, 1, I + 3));
      if FileExists(Candidate) then
      begin
        UninstPath := Candidate;
        Result := True;
        Exit;
      end;
    end;
  end;

  P := Pos(' ', UninstStr);
  if P > 0 then
  begin
    UninstPath := Trim(Copy(UninstStr, 1, P - 1));
    Result := (UninstPath <> '') and FileExists(UninstPath);
  end;
end;

function QueryInstalledUninstaller(RootKey: Integer; var UninstPath: String): Boolean;
var
  UninstStr: String;
begin
  Result :=
    RegQueryStringValue(RootKey, 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{#AppGUID}_is1', 'UninstallString', UninstStr) and
    ExtractUninstallExePath(UninstStr, UninstPath);
end;

// Check if an existing version of USBip is installed and locate its uninstaller
function GetInstalledUninstallerPath(var UninstPath: String): Boolean;
begin
  Result := QueryInstalledUninstaller(HKEY_LOCAL_MACHINE_64, UninstPath) or
            QueryInstalledUninstaller(HKEY_LOCAL_MACHINE_32, UninstPath);
end;

const
  UninstParams = '/VERYSILENT /NORESTART /SUPPRESSMSGBOXES';

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  UninstPath: String;
  ExitCode, I: Integer;
begin
  Result := '';
  if not GetInstalledUninstallerPath(UninstPath) then
    Exit;

  StopRunningApps();
  Log('Uninstalling previous package: ' + UninstPath + ' ' + UninstParams);
  if not Exec(UninstPath, UninstParams, '', SW_HIDE, ewWaitUntilTerminated, ExitCode) then
  begin
    Result := Format('Failed to execute uninstaller for the previous version of USBip: %s. ' +
                     'Please uninstall it manually before continuing.', [SysErrorMessage(ExitCode)]);
    Exit;
  end;

  if ExitCode <> 0 then
  begin
    Result := Format('Failed to automatically uninstall the previous version of USBip (exit code %d). ' +
                     'Please uninstall it manually before continuing.', [ExitCode]);
    Exit;
  end;

  Log('Installed package uninstall completed successfully');
  I := 0;
  while FileExists(UninstPath) and (I < 20) do
  begin
    Sleep(100);
    Inc(I);
  end;
  if FileExists(UninstPath) then
    Log('Warning: previous uninstaller still exists after waiting: ' + UninstPath);
end;
