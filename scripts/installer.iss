; OBS Music Player - Simple 1-Click Installer for OBS Studio 30-33 (Windows 64-bit)
; Installs directly to C:\ProgramData\obs-studio\plugins\obs_music_player\

#ifndef MyAppVersion
  #define MyAppVersion "0.8.1"
#endif

#define MyAppName "OBS Music Player"
#define MyAppShortName "OBSMusicPlayer"
#define MyAppPublisher "sergioregar"
#define MyAppURL "https://github.com/sergioregar/OBSMusicPlayer"

[Setup]
AppId={{C4D7E912-3A61-4F8B-9C42-7B2E8A105D29}
AppMutex=OBSMusicPlayerSetupSingleInstanceMutex
AppName={#MyAppName}
AppVersion={#MyAppVersion}
VersionInfoVersion={#MyAppVersion}.0
AppVerName={#MyAppName} {#MyAppVersion} (OBS Studio 30-33)
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}/issues
AppUpdatesURL={#MyAppURL}/releases
DefaultDirName={commonappdata}\obs-studio\plugins\obs_music_player
UsePreviousAppDir=no
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
DisableWelcomePage=no
WizardStyle=modern
PrivilegesRequired=admin
UsedUserAreasWarning=no
#if VER >= EncodeVer(7, 0, 0)
SetupArchitecture=x64
#endif
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
Compression=lzma2/max
SolidCompression=yes
CloseApplications=yes
RestartApplications=no
OutputDir=..\dist
OutputBaseFilename={#MyAppShortName}-{#MyAppVersion}-OBS30-33-Setup
UninstallDisplayName={#MyAppName}
UninstallFilesDir={app}\uninstall

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Messages]
WelcomeLabel1=Install OBS Music Player for OBS Studio 30-33
WelcomeLabel2=This will automatically install the OBS Music Player plugin into OBS Studio.%n%nPlease close OBS Studio before continuing.
FinishedHeadingLabel=OBS Music Player Installed!
FinishedLabel=OBS Music Player has been installed into OBS Studio.%n%nHow to use:%n1. Open OBS Studio (30, 31, 32, or 33)%n2. Look for the "Music Player" dock on the right (or open Docks -> Music Player)%n3. A dedicated "Music Player" track automatically appears in OBS Audio Mixer for your stream%n4. Pick your headphones/speakers in the dock's Output dropdown for your own listening, search a song, and click Play!

[InstallDelete]
; Remove any per-user duplicate copy so OBS Studio never loads the plugin twice
Type: filesandordirs; Name: "{userappdata}\obs-studio\plugins\obs_music_player"

[Files]
Source: "..\dist\obs_music_player\bin\64bit\obs_music_player.dll"; DestDir: "{app}\bin\64bit"; Flags: ignoreversion
Source: "..\dist\obs_music_player\data\locale\en-US.ini"; DestDir: "{app}\data\locale"; Flags: ignoreversion

[Code]
function IsObsRunning(): Boolean;
var
  WbemLocator, WMIService, Processes: Variant;
  ResultCode: Integer;
begin
  Result := False;
  try
    WbemLocator := CreateOleObject('WbemScripting.SWbemLocator');
    WMIService := WbemLocator.ConnectServer('.', 'root\cimv2');
    Processes := WMIService.ExecQuery('SELECT ProcessId FROM Win32_Process WHERE Name = ''obs64.exe''');
    Result := (Processes.Count > 0);
  except
    if Exec(ExpandConstant('{cmd}'), '/C tasklist /NH /FI "IMAGENAME eq obs64.exe" | find /I "obs64.exe" >nul', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then
    begin
      Result := (ResultCode = 0);
    end;
  end;
end;

function FindInstalledObsExe(): String;
var
  ObsDir, Candidate: String;
begin
  Result := '';
  if RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', ObsDir) or
     RegQueryStringValue(HKLM32, 'SOFTWARE\OBS Studio', '', ObsDir) then
  begin
    Candidate := AddBackslash(ObsDir) + 'bin\64bit\obs64.exe';
    if FileExists(Candidate) then
    begin
      Result := Candidate;
      Exit;
    end;
  end;
  Candidate := ExpandConstant('{autopf64}\obs-studio\bin\64bit\obs64.exe');
  if FileExists(Candidate) then
  begin
    Result := Candidate;
  end;
end;

function HasVcRuntimeX64(ObsExe: String): Boolean;
var
  InstalledVal: Cardinal;
begin
  Result := False;

#if VER >= EncodeVer(7, 0, 0)
  if FileExists(ExpandConstant('{sys}\vcruntime140_1.dll')) then
  begin
    Result := True;
    Exit;
  end;
#else
  if FileExists(ExpandConstant('{win}\Sysnative\vcruntime140_1.dll')) then
  begin
    Result := True;
    Exit;
  end;
#endif

  if (RegQueryDWordValue(HKLM64, 'SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64', 'Installed', InstalledVal) and (InstalledVal = 1)) or
     (RegQueryDWordValue(HKLM32, 'SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64', 'Installed', InstalledVal) and (InstalledVal = 1)) then
  begin
    Result := True;
    Exit;
  end;

  if (ObsExe <> '') and FileExists(AddBackslash(ExtractFileDir(ObsExe)) + 'vcruntime140_1.dll') then
  begin
    Result := True;
  end;
end;

function InitializeSetup(): Boolean;
var
  Resp: Integer;
  ObsExe: String;
  MS, LS, Major, Minor: Cardinal;
begin
  Result := True;

  while IsObsRunning() do
  begin
    Resp := MsgBox(
      'OBS Studio is currently running.' + #13#10 + #13#10 +
      'Please close OBS Studio first, then click Retry to continue installing OBS Music Player.',
      mbInformation, MB_RETRYCANCEL);
    if Resp = IDCANCEL then
    begin
      Result := False;
      Exit;
    end;
  end;

  ObsExe := FindInstalledObsExe();
  if (ObsExe <> '') and GetVersionNumbers(ObsExe, MS, LS) then
  begin
    Major := MS shr 16;
    Minor := MS and $FFFF;
    if Major < 30 then
    begin
      Resp := MsgBox(
        'OBS Studio ' + IntToStr(Major) + '.' + IntToStr(Minor) + ' was detected, ' +
        'but this build of OBS Music Player requires OBS Studio 30.0 or newer.' + #13#10 + #13#10 +
        'The plugin may fail to load on older OBS versions. Continue installing anyway?',
        mbInformation, MB_YESNO);
      if Resp = IDNO then
      begin
        Result := False;
        Exit;
      end;
    end;
  end;

  if not HasVcRuntimeX64(ObsExe) then
  begin
    Resp := MsgBox(
      'Microsoft Visual C++ 2015-2022 Redistributable (x64) (vcruntime140_1.dll) was not found.' + #13#10 + #13#10 +
      'OBS Music Player requires this runtime to load in OBS Studio. Continue installing anyway?',
      mbInformation, MB_YESNO);
    if Resp = IDNO then
    begin
      Result := False;
      Exit;
    end;
  end;
end;

function InitializeUninstall(): Boolean;
var
  Resp: Integer;
begin
  Result := True;
  while IsObsRunning() do
  begin
    Resp := MsgBox(
      'OBS Studio is currently running.' + #13#10 + #13#10 +
      'Please close OBS Studio first, then click Retry to uninstall OBS Music Player.',
      mbInformation, MB_RETRYCANCEL);
    if Resp = IDCANCEL then
    begin
      Result := False;
      Exit;
    end;
  end;
end;
