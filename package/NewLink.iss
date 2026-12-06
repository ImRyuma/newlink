; NewLink installer (Inno Setup 6), built by tools\package.ps1:
;   ISCC.exe /DAppVersion=<app.json version> /DVersionNumbers=<x.y.z.0> /DSourceDir=<build\NewLink> /DRepoDir=<repo>
;            /DOutputDir=<dist> [/DSignTool=<name>] package\NewLink.iss
; Installs for the current Windows user only, without administrator rights, in %LOCALAPPDATA%\Programs\NewLink (where
; the previous, home-made installer put it, so it updates such an install). Silent install for winget and for updates:
; NewLink-Setup.exe /VERYSILENT /SUPPRESSMSGBOXES.
; Uninstalling takes NewLink's driver out of SteamVR and puts back the SteamVR settings it replaced
; (src\service\remove-from-steamvr.js), then removes NewLink's data. SteamVR must be closed for that.

#ifndef AppVersion
  #error AppVersion is required (tools\package.ps1 passes it)
#endif

[Setup]
; Never change AppId: Windows recognises an installed NewLink by it.
AppId={{190893CA-DFD8-4D97-A5CC-D926D12B0ACA}
AppName=NewLink
AppVersion={#AppVersion}
AppVerName=NewLink {#AppVersion}
AppPublisher=NewLink (community project)
AppPublisherURL=https://github.com/ImRyuma/newlink
AppSupportURL=https://github.com/ImRyuma/newlink/issues
AppUpdatesURL=https://github.com/ImRyuma/newlink/releases
VersionInfoVersion={#VersionNumbers}
VersionInfoProductName=NewLink
VersionInfoDescription=NewLink setup
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=
DefaultDirName={localappdata}\Programs\NewLink
DisableDirPage=yes
DefaultGroupName=NewLink
DisableProgramGroupPage=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputDir={#OutputDir}
OutputBaseFilename=NewLink-Setup-{#AppVersion}
SetupIconFile={#RepoDir}\assets\newlink.ico
UninstallDisplayIcon={app}\NewLink.exe
UninstallDisplayName=NewLink
LicenseFile={#RepoDir}\LICENSE
WizardStyle=modern
; lzma2/ultra64 runs out of memory on the app's 270 MB; max in a separate process does not.
Compression=lzma2/max
SolidCompression=yes
LZMAUseSeparateProcess=yes
; NewLink and the VR Performance Logger it ships run from {app}: Windows' Restart Manager closes them before their
; files are replaced.
CloseApplications=force
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=no
#ifdef SignTool
SignTool={#SignTool}
SignedUninstaller=yes
#endif

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "fr"; MessagesFile: "compiler:Languages\French.isl"
Name: "ja"; MessagesFile: "compiler:Languages\Japanese.isl"

[CustomMessages]
en.CloseSteamVR=Close SteamVR first: NewLink puts back the SteamVR settings it changed, and SteamVR rewrites them when it exits.
fr.CloseSteamVR=Fermez d'abord SteamVR : NewLink remet les réglages de SteamVR qu'il a modifiés, et SteamVR les réécrit en se fermant.
ja.CloseSteamVR=先に SteamVR を終了してください。NewLink は変更した SteamVR の設定を元に戻しますが、SteamVR は終了時に設定を書き直します。
en.SteamVRNotRestored=NewLink could not put back SteamVR's settings. Start NewLink again and turn its add-on off in SteamVR, or remove "driver_newlink" from steamvr.vrsettings.
fr.SteamVRNotRestored=NewLink n'a pas pu remettre les réglages de SteamVR. Relancez NewLink et désactivez son module dans SteamVR, ou retirez « driver_newlink » de steamvr.vrsettings.
ja.SteamVRNotRestored=NewLink は SteamVR の設定を元に戻せませんでした。NewLink を再度起動して SteamVR でアドオンを無効にするか、steamvr.vrsettings から "driver_newlink" を削除してください。

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[InstallDelete]
; Files of the previous version that a new one may not have: the app's own folders are replaced as a whole.
Type: filesandordirs; Name: "{app}\resources"
Type: filesandordirs; Name: "{app}\locales"
; Left by the previous, home-made installer.
Type: files; Name: "{app}\Uninstall-NewLink.ps1"
Type: files; Name: "{app}\NewLink-Service.exe"
Type: files; Name: "{userprograms}\NewLink\NewLink - Uninstall.lnk"
Type: files; Name: "{userprograms}\NewLink\NewLink - Back to PICO Connect.lnk"

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#RepoDir}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\NewLink"; Filename: "{app}\NewLink.exe"; WorkingDir: "{app}"
Name: "{userdesktop}\NewLink"; Filename: "{app}\NewLink.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\NewLink.exe"; Description: "{cm:LaunchProgram,NewLink}"; Flags: nowait postinstall skipifsilent

[Registry]
; "Start with Windows" (Settings, General): NewLink writes these values itself (app.setLoginItemSettings in
; app\electron\main.js); the uninstaller only removes them.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "NewLink"; Flags: uninsdeletevalue
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"; ValueType: none; ValueName: "NewLink"; Flags: uninsdeletevalue

[UninstallDelete]
Type: filesandordirs; Name: "{app}"
; NewLink's data: settings, logs, and the driver copy SteamVR loads.
Type: filesandordirs; Name: "{localappdata}\NewLink"
Type: filesandordirs; Name: "{userappdata}\NewLink"
; NewLink's VRCFaceTracking module, if it was installed from Settings > Tracking (src\service\vrcft.js).
Type: filesandordirs; Name: "{userappdata}\VRCFaceTracking\CustomLibs\0516bf5e-d33d-4b00-bb27-bbd3a9ea56ef"
; Sessions recorded by the VR Performance Logger shipped with NewLink, unless a separately installed logger uses them.
Type: filesandordirs; Name: "{localappdata}\VRPerformanceLogger"; Check: not StandaloneLogger('VRPerformanceLogger')
Type: filesandordirs; Name: "{localappdata}\VRSessionLogger"; Check: not StandaloneLogger('VRSessionLogger')

[Code]
const
  OldUninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\NewLink';

function StandaloneLogger(Name: String): Boolean;
begin
  Result := FileExists(ExpandConstant('{localappdata}\Programs\') + Name + '\' + Name + '.exe');
end;

{ Ids of the processes with one of these executable names, separated by spaces; with Dir, only those running from
  inside it (a NewLink started from elsewhere, such as a development build, is left alone). }
function FindProcesses(const Names: array of String; const Dir: String): String;
var
  Locator, Service, Procs, Proc: Variant;
  I, J: Integer;
  Query, Path: String;
begin
  Result := '';
  try
    Query := '';
    for J := 0 to GetArrayLength(Names) - 1 do begin
      if Query <> '' then Query := Query + ' OR ';
      Query := Query + 'Name=''' + Names[J] + '''';
    end;
    Locator := CreateOleObject('WbemScripting.SWbemLocator');
    Service := Locator.ConnectServer('.', 'root\CIMV2');
    Procs := Service.ExecQuery('SELECT ProcessId, ExecutablePath FROM Win32_Process WHERE ' + Query);
    for I := 0 to Procs.Count - 1 do begin
      Proc := Procs.ItemIndex(I);
      Path := '';
      if not VarIsNull(Proc.ExecutablePath) then Path := Proc.ExecutablePath;
      if (Dir = '') or (CompareText(Copy(Path, 1, Length(Dir) + 1), AddBackslash(Dir)) = 0) then
        Result := Result + ' ' + IntToStr(Proc.ProcessId);
    end;
  except
    Log('process query failed: ' + GetExceptionMessage);
  end;
  Result := Trim(Result);
end;

{ taskkill for these process ids ("1 2 3"): their windows are asked to close, or with Force they are ended. }
procedure StopProcesses(Ids: String; Force: Boolean);
var
  Args: String;
  Code, P: Integer;
begin
  if Ids = '' then Exit;
  Args := '';
  if Force then Args := '/F';
  Ids := Ids + ' ';
  P := Pos(' ', Ids);
  while P > 0 do begin
    if P > 1 then Args := Args + ' /PID ' + Copy(Ids, 1, P - 1);
    Delete(Ids, 1, P);
    P := Pos(' ', Ids);
  end;
  Exec(ExpandConstant('{sys}\taskkill.exe'), Args, '', SW_HIDE, ewWaitUntilTerminated, Code);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  { The previous, home-made installer registered NewLink under its own key: one entry in Settings > Apps is enough. }
  if CurStep = ssPostInstall then RegDeleteKeyIncludingSubkeys(HKCU, OldUninstallKey);
end;

function InitializeUninstall(): Boolean;
var
  Ours: String;
begin
  Result := True;
  if FindProcesses(['vrserver.exe'], '') <> '' then begin
    SuppressibleMsgBox(CustomMessage('CloseSteamVR'), mbError, MB_OK, IDOK);
    Result := False;
    Exit;
  end;
  { NewLink and the logger it ships, from this install only: asked to close, then ended. }
  Ours := FindProcesses(['NewLink.exe', 'NewLink-Service.exe', 'VRPerformanceLogger.exe', 'VRSessionLogger.exe'],
    ExpandConstant('{app}'));
  if Ours <> '' then begin
    StopProcesses(Ours, False);
    Sleep(3000);
    StopProcesses(FindProcesses(['NewLink.exe', 'NewLink-Service.exe', 'VRPerformanceLogger.exe', 'VRSessionLogger.exe'],
      ExpandConstant('{app}')), True);
    Sleep(500);
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Code: Integer;
begin
  if CurUninstallStep <> usUninstall then Exit;
  { NewLink's runtime as plain Node.js takes the driver out of SteamVR (it must run before its files are deleted). }
  if not Exec(ExpandConstant('{cmd}'), '/c set "ELECTRON_RUN_AS_NODE=1" && "' + ExpandConstant('{app}\NewLink.exe') + '" "' +
      ExpandConstant('{app}\resources\app\src\service\remove-from-steamvr.js') + '"', ExpandConstant('{app}'), SW_HIDE,
      ewWaitUntilTerminated, Code) or (Code <> 0) then
    SuppressibleMsgBox(CustomMessage('SteamVRNotRestored'), mbInformation, MB_OK, IDOK);
end;
