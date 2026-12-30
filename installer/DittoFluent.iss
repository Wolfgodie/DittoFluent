; DittoFluent v2.0.2 — Windows x64 Installer & Uninstaller
#define MyAppName "DittoFluent"
#define MyAppVersion "2.0.2"
#define MyAppPublisher "Wolfgodie"
#define MyAppURL "https://github.com/Wolfgodie/DittoFluent"
#define MyAppExeName "DittoFluent.exe"
#define MyUninstallSubkey "Software\Microsoft\Windows\CurrentVersion\Uninstall\{8E9E4E4B-5C12-4A42-9A56-D1770F10E972}_is1"
#ifndef VCRedistDir
  #error "Pass /DVCRedistDir=<Visual Studio x64 Microsoft.VC143.CRT redistributable directory>."
#endif

[Setup]
AppId={{8E9E4E4B-5C12-4A42-9A56-D1770F10E972}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName}
UninstallDisplayName={#MyAppName}
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}/issues
AppUpdatesURL={#MyAppURL}/releases
DefaultDirName={code:GetDefaultInstallDir}
DefaultGroupName={#MyAppName}
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=dialog
DisableProgramGroupPage=yes
UsePreviousAppDir=yes
UsePreviousTasks=yes
LicenseFile=..\LICENSE
OutputDir=..\releases
OutputBaseFilename=DittoFluent-Setup-v{#MyAppVersion}-win-x64
SetupIconFile=..\Assets\installer.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
WizardStyle=modern dynamic
WizardImageFile=..\Assets\installer_banner_light.bmp
WizardSmallImageFile=..\Assets\installer_small_light.bmp
WizardImageFileDynamicDark=..\Assets\installer_banner_dark.bmp
WizardSmallImageFileDynamicDark=..\Assets\installer_small_dark.bmp
Compression=lzma2/ultra64
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=yes
CloseApplicationsFilter=DittoFluent.exe,DittoFluentAI.exe
RestartApplications=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "startup"; Description: "Launch DittoFluent automatically at Windows sign-in"; GroupDescription: "Startup:"

[Files]
; Bundled Microsoft MSVC app-local runtime is required on clean Windows.
; AI runtime & models remain opt-in downloads.
Source: "{#VCRedistDir}\*.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\target\release\DittoFluent.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\target\release\DittoFluentAI.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\target\release\DittoFluentUpdater.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\Assets\app.ico"; DestDir: "{app}\Assets"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; IconFilename: "{app}\Assets\app.ico"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; IconFilename: "{app}\Assets\app.ico"; Tasks: desktopicon

[Registry]
; Only create standard HKCU\Run entry if an elevated task owned by this install does not exist.
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "DittoFluent"; ValueData: """{app}\{#MyAppExeName}"" --minimized"; Flags: uninsdeletevalue; Tasks: startup; Check: ShouldCreateStandardRunEntry

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "Launch {#MyAppName}"; Flags: nowait postinstall skipifsilent

[Code]
const
  INVALID_FILE_ATTRIBUTES = $FFFFFFFF;

var
  HasHKCUInstall: Boolean;
  HasHKLMInstall: Boolean;
  HKCUInstallDir: String;
  HKLMInstallDir: String;
  ExistingFound: Boolean;
  ExistingRootKey: Integer;
  ExistingInstallDir: String;
  UninstallRemoveSettings: Boolean;
  UninstallRemoveClips: Boolean;
  UninstallRemoveAi: Boolean;
  UninstallUserCancelled: Boolean;
  UninstallForm: TSetupForm;
  ChkSettings: TNewCheckBox;
  ChkClips: TNewCheckBox;
  ChkAi: TNewCheckBox;

function GetFileAttributesW(lpFileName: String): LongWord;
  external 'GetFileAttributesW@kernel32.dll stdcall';

function StripTrailingSlash(Path: String): String;
begin
  Result := Path;
  while (Length(Result) > 3) and ((Result[Length(Result)] = '\') or (Result[Length(Result)] = '/')) do
    Delete(Result, Length(Result), 1);
end;

function IsReparsePoint(Path: String): Boolean;
var
  Attrs: LongWord;
begin
  Attrs := GetFileAttributesW(Path);
  Result := (Attrs <> INVALID_FILE_ATTRIBUTES) and ((Attrs and FILE_ATTRIBUTE_REPARSE_POINT) <> 0);
end;

function NoReparseAncestors(Path: String): Boolean;
var
  Cur, Parent: String;
begin
  Result := False;
  Cur := StripTrailingSlash(Path);
  if Cur = '' then
    Exit;
  while True do
  begin
    if (FileExists(Cur) or DirExists(Cur)) and IsReparsePoint(Cur) then
      Exit;
    Parent := StripTrailingSlash(ExtractFileDir(Cur));
    if (Parent = '') or (CompareText(Parent, Cur) = 0) then
      Break;
    Cur := Parent;
  end;
  Result := True;
end;

function IsSafeRegularFile(Path: String): Boolean;
begin
  Result := FileExists(Path) and NoReparseAncestors(Path) and (not IsReparsePoint(Path));
end;

function IsSafeDefaultDataChild(BaseDir, TargetPath: String): Boolean;
var
  NormBase, NormTarget: String;
begin
  Result := False;
  NormBase := Lowercase(StripTrailingSlash(BaseDir));
  NormTarget := Lowercase(StripTrailingSlash(TargetPath));
  if (NormBase = '') or (NormTarget = '') then
    Exit;
  if not NoReparseAncestors(TargetPath) then
    Exit;
  if not NoReparseAncestors(BaseDir) then
    Exit;
  Result := (Pos(NormBase + '\', NormTarget + '\') = 1);
end;

procedure InspectExistingInstalls();
var
  Loc: String;
begin
  HasHKCUInstall := False;
  HasHKLMInstall := False;
  HKCUInstallDir := '';
  HKLMInstallDir := '';
  ExistingFound := False;
  ExistingRootKey := 0;
  ExistingInstallDir := '';

  if RegQueryStringValue(HKEY_CURRENT_USER, '{#MyUninstallSubkey}', 'InstallLocation', Loc) and (Trim(Loc) <> '') then
  begin
    HasHKCUInstall := True;
    HKCUInstallDir := StripTrailingSlash(Trim(Loc));
  end;

  if RegQueryStringValue(HKEY_LOCAL_MACHINE_64, '{#MyUninstallSubkey}', 'InstallLocation', Loc) and (Trim(Loc) <> '') then
  begin
    HasHKLMInstall := True;
    HKLMInstallDir := StripTrailingSlash(Trim(Loc));
  end;

  if HasHKCUInstall and (not HasHKLMInstall) then
  begin
    ExistingFound := True;
    ExistingRootKey := HKEY_CURRENT_USER;
    ExistingInstallDir := HKCUInstallDir;
  end
  else if HasHKLMInstall and (not HasHKCUInstall) then
  begin
    ExistingFound := True;
    ExistingRootKey := HKEY_LOCAL_MACHINE_64;
    ExistingInstallDir := HKLMInstallDir;
  end;
end;

function GetDefaultInstallDir(Param: String): String;
begin
  if ExistingFound and (ExistingInstallDir <> '') then
    Result := ExistingInstallDir
  else if IsAdminInstallMode then
    Result := ExpandConstant('{autopf}\{#MyAppName}')
  else
    Result := ExpandConstant('{localappdata}\Programs\{#MyAppName}');
end;

function RegisterWindowMessageW(lpString: String): LongWord;
  external 'RegisterWindowMessageW@user32.dll stdcall';

function ExtractXmlTagValue(Xml, TagName: String): String;
var
  OpenTag, CloseTag: String;
  P1, P2: Integer;
begin
  Result := '';
  OpenTag := '<' + TagName + '>';
  CloseTag := '</' + TagName + '>';
  P1 := Pos(Lowercase(OpenTag), Lowercase(Xml));
  if P1 <= 0 then
    Exit;
  P1 := P1 + Length(OpenTag);
  P2 := Pos(Lowercase(CloseTag), Lowercase(Copy(Xml, P1, Length(Xml))));
  if P2 <= 0 then
    Exit;
  Result := Trim(Copy(Xml, P1, P2 - 1));
end;

function NormalizeExeCommand(Cmd: String): String;
begin
  Result := Trim(Cmd);
  if (Length(Result) >= 2) and (Result[1] = '"') and (Result[Length(Result)] = '"') then
    Result := Copy(Result, 2, Length(Result) - 2);
  Result := Lowercase(Trim(Result));
end;

function ElevatedTaskMatchesExe(ExpectedExe: String): Boolean;
var
  TmpFile: String;
  ResultCode: Integer;
  Output: AnsiString;
  XmlStr, CmdVal, UserVal, CurUser: String;
begin
  Result := False;
  if ExpectedExe = '' then
    Exit;
  TmpFile := ExpandConstant('{tmp}\df_task_check.xml');
  DeleteFile(TmpFile);
  if not Exec(
    ExpandConstant('{sys}\cmd.exe'),
    '/d /c ""' + ExpandConstant('{sys}\schtasks.exe') + '" /Query /TN "DittoFluentElevatedStartup" /XML > "' + TmpFile + '" 2>nul"',
    '',
    SW_HIDE,
    ewWaitUntilTerminated,
    ResultCode
  ) then
    Exit;
  if (ResultCode = 0) and LoadStringFromFile(TmpFile, Output) then
  begin
    XmlStr := String(Output);
    CmdVal := NormalizeExeCommand(ExtractXmlTagValue(XmlStr, 'Command'));
    UserVal := Lowercase(Trim(ExtractXmlTagValue(XmlStr, 'UserId')));
    CurUser := Lowercase(Trim(GetUserNameString()));
    // Require exact normalized executable path AND matching user identity (fail closed if empty).
    if (CmdVal = Lowercase(Trim(ExpectedExe))) and (UserVal <> '') and (CurUser <> '') then
    begin
      Result := (UserVal = CurUser) or (Copy(UserVal, Length(UserVal) - Length(CurUser), Length(CurUser) + 1) = '\' + CurUser);
    end;
  end;
  DeleteFile(TmpFile);
end;

function ShouldCreateStandardRunEntry(): Boolean;
begin
  Result := not ElevatedTaskMatchesExe(ExpandConstant('{app}\{#MyAppExeName}'));
end;

function InitializeSetup(): Boolean;
var
  CurrentIsAdmin: Boolean;
  Msg: String;
begin
  Result := True;
  InspectExistingInstalls();

  // Fail closed when duplicate HKCU + HKLM registrations exist so we never guess or worsen ambiguity.
  if HasHKCUInstall and HasHKLMInstall then
  begin
    Msg := 'Duplicate DittoFluent installations were detected:' + #13#10 +
           '  Per-user: ' + HKCUInstallDir + #13#10 +
           '  All-users: ' + HKLMInstallDir + #13#10#13#10 +
           'Please resolve the duplicate registration before upgrading (no files or settings were changed).';
    if not WizardSilent then
      MsgBox(Msg, mbError, MB_OK);
    Result := False;
    Exit;
  end;

  if not ExistingFound then
    Exit;

  CurrentIsAdmin := IsAdminInstallMode;
  // Never silently create a duplicate registration across HKCU/HKLM hives or run an HKCU path elevated.
  if (ExistingRootKey = HKEY_CURRENT_USER) and CurrentIsAdmin then
  begin
    Msg := 'DittoFluent is currently installed for the current user at:' + #13#10 +
           ExistingInstallDir + #13#10#13#10 +
           'To upgrade in place without duplicates, run setup in per-user mode (/CURRENTUSER).' + #13#10 +
           'To migrate to C:\Program Files\DittoFluent, follow the safe migration steps in ACCEPTANCE-v2.0.2.md (backup, exit app, remove old program-only install as the original user, then install as Administrator).';
    if not WizardSilent then
      MsgBox(Msg, mbError, MB_OK);
    Result := False;
    Exit;
  end;

  if (ExistingRootKey = HKEY_LOCAL_MACHINE_64) and (not CurrentIsAdmin) then
  begin
    Msg := 'DittoFluent is currently installed for all users at:' + #13#10 +
           ExistingInstallDir + #13#10#13#10 +
           'To upgrade in place without duplicates, run setup as Administrator (/ALLUSERS).';
    if not WizardSilent then
      MsgBox(Msg, mbError, MB_OK);
    Result := False;
    Exit;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  HostHwnd: HWND;
  UpdMsg: LongWord;
  I: Integer;
begin
  Result := '';
  if not CheckForMutexes('Local\DittoFluent_SingleInstance_Mutex') then
    Exit;

  // Request cooperative clean shutdown from our exact DittoFluentTrayHost instance
  // (never blanket taskkill /IM and never force-kill).
  HostHwnd := FindWindowByClassName('DittoFluentTrayHost');
  if HostHwnd <> 0 then
  begin
    UpdMsg := RegisterWindowMessageW('DittoFluent_PrepareUpdate_Msg');
    if UpdMsg <> 0 then
    begin
      PostMessage(HostHwnd, UpdMsg, 0, 0);
      for I := 1 to 16 do
      begin
        Sleep(500);
        if not CheckForMutexes('Local\DittoFluent_SingleInstance_Mutex') then
          Exit;
      end;
    end;
  end;

  if CheckForMutexes('Local\DittoFluent_SingleInstance_Mutex') then
  begin
    Result := 'DittoFluent is still running. Please exit DittoFluent from the system tray and retry setup (no processes were force-closed).';
    if WizardSilent then
      MsgBox(Result, mbError, MB_OK);
  end;
end;

function ReadCustomAiPathFromIni(IniPath: String): String;
var
  Lines: TArrayOfString;
  I: Integer;
  Line, Key, Val: String;
  EqPos: Integer;
begin
  Result := '';
  if not IsSafeRegularFile(IniPath) then
    Exit;
  if not LoadStringsFromFile(IniPath, Lines) then
    Exit;
  for I := 0 to GetArrayLength(Lines) - 1 do
  begin
    Line := Trim(Lines[I]);
    EqPos := Pos('=', Line);
    if EqPos > 1 then
    begin
      Key := Trim(Copy(Line, 1, EqPos - 1));
      if CompareText(Key, 'aiStoragePath') = 0 then
      begin
        Val := Trim(Copy(Line, EqPos + 1, Length(Line)));
        StringChangeEx(Val, '\\', '\', True);
        Result := Val;
        Exit;
      end;
    end;
  end;
end;

function IsDigitChar(C: Char): Boolean;
begin
  Result := (C >= '0') and (C <= '9');
end;

function IsRollingBackupFileName(Name: String): Boolean;
var
  L: String;
begin
  L := Lowercase(Name);
  // Exact pattern generated by Database::create_rolling_backup: clips_backup_YYYY-MM-DD.db
  Result := (Length(L) = 26)
    and (Copy(L, 1, 13) = 'clips_backup_')
    and IsDigitChar(L[14]) and IsDigitChar(L[15]) and IsDigitChar(L[16]) and IsDigitChar(L[17])
    and (L[18] = '-')
    and IsDigitChar(L[19]) and IsDigitChar(L[20])
    and (L[21] = '-')
    and IsDigitChar(L[22]) and IsDigitChar(L[23])
    and (Copy(L, 24, 3) = '.db');
end;

procedure SafeDeleteExactFile(BaseDir, FullPath: String);
begin
  if IsSafeDefaultDataChild(BaseDir, FullPath) and IsSafeRegularFile(FullPath) then
    DeleteFile(FullPath);
end;

procedure SafeDeleteRollingBackups(BaseDir, BackupsDir: String);
var
  FindRec: TFindRec;
begin
  if (not DirExists(BackupsDir)) or (not IsSafeDefaultDataChild(BaseDir, BackupsDir)) then
    Exit;
  if FindFirst(AddBackslash(BackupsDir) + 'clips_backup_*.db', FindRec) then
  begin
    try
      repeat
        if ((FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY) = 0) and IsRollingBackupFileName(FindRec.Name) then
          SafeDeleteExactFile(BaseDir, AddBackslash(BackupsDir) + FindRec.Name);
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;
end;

procedure SafeDeleteKnownRuntimeFiles(BaseDir, RtDir: String);
var
  Names: TArrayOfString;
  I: Integer;
begin
  if (not DirExists(RtDir)) or (not IsSafeDefaultDataChild(BaseDir, RtDir)) then
    Exit;
  // Concrete app-owned b13751 runtime manifest + worker binary only (no wildcards).
  SetArrayLength(Names, 32);
  Names[0] := 'DittoFluentAI.exe';
  Names[1] := 'llama-cli.exe';
  Names[2] := 'llama.dll';
  Names[3] := 'llama-common.dll';
  Names[4] := 'llama-fit-params-impl.dll';
  Names[5] := 'llama-bench-impl.dll';
  Names[6] := 'llama-quantize-impl.dll';
  Names[7] := 'llama-batched-bench-impl.dll';
  Names[8] := 'llama-server-impl.dll';
  Names[9] := 'llama-completion-impl.dll';
  Names[10] := 'llama-cli-impl.dll';
  Names[11] := 'llama-perplexity-impl.dll';
  Names[12] := 'mtmd.dll';
  Names[13] := 'libomp.dll';
  Names[14] := 'ggml.dll';
  Names[15] := 'ggml-base.dll';
  Names[16] := 'ggml-rpc.dll';
  Names[17] := 'ggml-vulkan.dll';
  Names[18] := 'ggml-cpu-x64.dll';
  Names[19] := 'ggml-cpu-sse42.dll';
  Names[20] := 'ggml-cpu-sandybridge.dll';
  Names[21] := 'ggml-cpu-ivybridge.dll';
  Names[22] := 'ggml-cpu-haswell.dll';
  Names[23] := 'ggml-cpu-piledriver.dll';
  Names[24] := 'ggml-cpu-skylakex.dll';
  Names[25] := 'ggml-cpu-cannonlake.dll';
  Names[26] := 'ggml-cpu-cascadelake.dll';
  Names[27] := 'ggml-cpu-icelake.dll';
  Names[28] := 'ggml-cpu-cooperlake.dll';
  Names[29] := 'ggml-cpu-alderlake.dll';
  Names[30] := 'ggml-cpu-sapphirerapids.dll';
  Names[31] := 'ggml-cpu-zen4.dll';
  for I := 0 to GetArrayLength(Names) - 1 do
    SafeDeleteExactFile(BaseDir, AddBackslash(RtDir) + Names[I]);
end;

function HasUninstallSwitch(SwitchName: String): Boolean;
var
  I: Integer;
  P: String;
begin
  Result := False;
  for I := 1 to ParamCount do
  begin
    P := ParamStr(I);
    if CompareText(P, '/' + SwitchName + '=1') = 0 then
    begin
      Result := True;
      Exit;
    end;
  end;
end;

function InitializeUninstall(): Boolean;
var
  DataDir: String;
  IniPath: String;
  CustomAi: String;
  LblIntro: TNewStaticText;
  LblWarn: TNewStaticText;
  BtnOk, BtnCancel: TNewButton;
  Summary: String;
begin
  Result := True;
  UninstallRemoveSettings := False;
  UninstallRemoveClips := False;
  UninstallRemoveAi := False;
  UninstallUserCancelled := False;

  if UninstallSilent then
  begin
    // Silent uninstall ALWAYS keeps all user data unless explicit safe opt-in flags are passed.
    UninstallRemoveSettings := HasUninstallSwitch('REMOVE_SETTINGS');
    UninstallRemoveClips := HasUninstallSwitch('REMOVE_CLIPS');
    UninstallRemoveAi := HasUninstallSwitch('REMOVE_AI');
    Exit;
  end;

  DataDir := ExpandConstant('{localappdata}\DittoFluent');
  IniPath := DataDir + '\settings.ini';
  CustomAi := ReadCustomAiPathFromIni(IniPath);

  UninstallForm := CreateCustomForm(ScaleX(440), ScaleY(300), False, False);
  try
    UninstallForm.Caption := 'DittoFluent Uninstall Options';
    UninstallForm.Position := poScreenCenter;

    LblIntro := TNewStaticText.Create(UninstallForm);
    LblIntro.Parent := UninstallForm;
    LblIntro.Left := ScaleX(20);
    LblIntro.Top := ScaleY(16);
    LblIntro.Width := ScaleX(400);
    LblIntro.AutoSize := True;
    LblIntro.WordWrap := True;
    LblIntro.Caption := 'By default, DittoFluent keeps all your data so reinstalling restores everything. Optionally select categories to remove:';

    ChkSettings := TNewCheckBox.Create(UninstallForm);
    ChkSettings.Parent := UninstallForm;
    ChkSettings.Left := ScaleX(24);
    ChkSettings.Top := ScaleY(66);
    ChkSettings.Width := ScaleX(390);
    ChkSettings.Caption := 'Remove preferences and settings (settings.ini)';
    ChkSettings.Checked := False;

    ChkClips := TNewCheckBox.Create(UninstallForm);
    ChkClips.Parent := UninstallForm;
    ChkClips.Left := ScaleX(24);
    ChkClips.Top := ScaleY(96);
    ChkClips.Width := ScaleX(390);
    ChkClips.Caption := 'Remove clipboard database and history (clips.db & *.db backups)';
    ChkClips.Checked := False;

    ChkAi := TNewCheckBox.Create(UninstallForm);
    ChkAi.Parent := UninstallForm;
    ChkAi.Left := ScaleX(24);
    ChkAi.Top := ScaleY(126);
    ChkAi.Width := ScaleX(390);
    ChkAi.Caption := 'Remove default app-owned AI models and runtime files';
    ChkAi.Checked := False;

    LblWarn := TNewStaticText.Create(UninstallForm);
    LblWarn.Parent := UninstallForm;
    LblWarn.Left := ScaleX(24);
    LblWarn.Top := ScaleY(160);
    LblWarn.Width := ScaleX(390);
    LblWarn.AutoSize := True;
    LblWarn.WordWrap := True;
    if (CustomAi <> '') and (not IsSafeDefaultDataChild(DataDir, CustomAi)) then
      LblWarn.Caption := 'Note: Custom AI folder (' + CustomAi + ') will NOT be deleted, and its location pointer will be kept if AI is kept.'
    else
      LblWarn.Caption := 'Note: Only known app-owned files inside %LOCALAPPDATA%\DittoFluent are ever removed. Custom or unrelated files are never deleted.';

    BtnOk := TNewButton.Create(UninstallForm);
    BtnOk.Parent := UninstallForm;
    BtnOk.Left := ScaleX(230);
    BtnOk.Top := ScaleY(246);
    BtnOk.Width := ScaleX(92);
    BtnOk.Height := ScaleY(28);
    BtnOk.Caption := 'Continue';
    BtnOk.Default := True;
    BtnOk.ModalResult := mrOk;

    BtnCancel := TNewButton.Create(UninstallForm);
    BtnCancel.Parent := UninstallForm;
    BtnCancel.Left := ScaleX(330);
    BtnCancel.Top := ScaleY(246);
    BtnCancel.Width := ScaleX(92);
    BtnCancel.Height := ScaleY(28);
    BtnCancel.Caption := 'Cancel';
    BtnCancel.Cancel := True;
    BtnCancel.ModalResult := mrCancel;

    if UninstallForm.ShowModal <> mrOk then
    begin
      UninstallUserCancelled := True;
      Result := False;
      Exit;
    end;

    UninstallRemoveSettings := ChkSettings.Checked;
    UninstallRemoveClips := ChkClips.Checked;
    UninstallRemoveAi := ChkAi.Checked;

    if UninstallRemoveSettings or UninstallRemoveClips or UninstallRemoveAi then
    begin
      Summary := 'The following app-owned data will be permanently removed:' + #13#10;
      if UninstallRemoveSettings then Summary := Summary + '  - Preferences and settings (settings.ini)' + #13#10;
      if UninstallRemoveClips then Summary := Summary + '  - Clipboard database (clips.db*) and *.db files in Backups' + #13#10;
      if UninstallRemoveAi then Summary := Summary + '  - Default app-owned AI model/runtime files only' + #13#10;
      Summary := Summary + #13#10 + 'All unrelated files and custom AI folders will be kept. Proceed?';
      if MsgBox(Summary, mbConfirmation, MB_YESNO or MB_DEFBUTTON2) <> IDYES then
      begin
        UninstallUserCancelled := True;
        Result := False;
        Exit;
      end;
    end;
  finally
    UninstallForm.Free;
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  DataDir, IniPath, AiPtrPath, CustomAi, AiDir, BackupsDir: String;
  ResultCode: Integer;
begin
  if CurUninstallStep <> usPostUninstall then
    Exit;

  // Delete elevated startup task ONLY if it actually points to this exact uninstalled binary.
  if ElevatedTaskMatchesExe(ExpandConstant('{app}\{#MyAppExeName}')) then
  begin
    Exec(ExpandConstant('{sys}\schtasks.exe'), '/Delete /TN "DittoFluentElevatedStartup" /F', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  end;

  DataDir := ExpandConstant('{localappdata}\DittoFluent');
  if (not DirExists(DataDir)) or (not NoReparseAncestors(DataDir)) then
    Exit;

  IniPath := DataDir + '\settings.ini';
  AiPtrPath := DataDir + '\ai-location.txt';
  CustomAi := ReadCustomAiPathFromIni(IniPath);

  if UninstallRemoveClips then
  begin
    if IsSafeDefaultDataChild(DataDir, DataDir + '\clips.db') and IsSafeRegularFile(DataDir + '\clips.db') then
      DeleteFile(DataDir + '\clips.db');
    if IsSafeDefaultDataChild(DataDir, DataDir + '\clips.db-wal') and IsSafeRegularFile(DataDir + '\clips.db-wal') then
      DeleteFile(DataDir + '\clips.db-wal');
    if IsSafeDefaultDataChild(DataDir, DataDir + '\clips.db-shm') and IsSafeRegularFile(DataDir + '\clips.db-shm') then
      DeleteFile(DataDir + '\clips.db-shm');
    BackupsDir := DataDir + '\Backups';
    SafeDeleteRollingBackups(DataDir, BackupsDir);
    if DirExists(BackupsDir) and IsSafeDefaultDataChild(DataDir, BackupsDir) then
      RemoveDir(BackupsDir);
  end;

  if UninstallRemoveAi then
  begin
    // Concrete app-owned manifest deletion ONLY inside default app-owned AI folder;
    // never wildcards, never DelTree, never custom AI path.
    AiDir := DataDir + '\AI';
    if ((CustomAi = '') or (CompareText(StripTrailingSlash(CustomAi), StripTrailingSlash(AiDir)) = 0))
       and IsSafeDefaultDataChild(DataDir, AiDir) then
    begin
      SafeDeleteExactFile(DataDir, AiDir + '\models\qwen2.5-1.5b-instruct-q4_k_m.gguf');
      SafeDeleteExactFile(DataDir, AiDir + '\models\qwen2.5-3b-instruct-q4_k_m.gguf');
      SafeDeleteExactFile(DataDir, AiDir + '\models\nomic-embed-text-v1.5.Q4_K_M.gguf');
      SafeDeleteKnownRuntimeFiles(DataDir, AiDir + '\runtime');
      SafeDeleteKnownRuntimeFiles(DataDir, AiDir + '\runtime\b13751');
      if DirExists(AiDir + '\runtime\b13751') and IsSafeDefaultDataChild(DataDir, AiDir + '\runtime\b13751') then
        RemoveDir(AiDir + '\runtime\b13751');
      if DirExists(AiDir + '\runtime') and IsSafeDefaultDataChild(DataDir, AiDir + '\runtime') then
        RemoveDir(AiDir + '\runtime');
      if DirExists(AiDir + '\models') and IsSafeDefaultDataChild(DataDir, AiDir + '\models') then
        RemoveDir(AiDir + '\models');
      RemoveDir(AiDir);
      if IsSafeDefaultDataChild(DataDir, AiPtrPath) and IsSafeRegularFile(AiPtrPath) then
        DeleteFile(AiPtrPath);
    end;
  end;

  if UninstallRemoveSettings then
  begin
    // Keep ai-location.txt if AI models are being kept so reinstall rediscovers custom AI folders.
    if (CustomAi <> '') and (not UninstallRemoveAi) and IsSafeDefaultDataChild(DataDir, AiPtrPath) then
      SaveStringToFile(AiPtrPath, CustomAi, False);
    if IsSafeDefaultDataChild(DataDir, IniPath) and IsSafeRegularFile(IniPath) then
      DeleteFile(IniPath);
  end;

  // Remove DataDir only if completely empty.
  RemoveDir(DataDir);
end;
