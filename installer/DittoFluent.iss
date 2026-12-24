; DittoFluent Windows 11 Installer Script (Inno Setup 6)
; Build via: scripts\build-installer.ps1  OR  ISCC.exe /DAppVersion=1.2.4 /DSourceDir=... installer\DittoFluent.iss

#ifndef AppVersion
  #define AppVersion "1.2.4"
#endif

#ifndef SourceDir
  #define SourceDir "..\bin\x64\Release"
#endif

#ifndef OutputDir
  #define OutputDir "..\releases"
#endif

#define AppName "DittoFluent"
#define AppPublisher "Wolfgodie"
#define AppURL "https://github.com/Wolfgodie/DittoFluent"
#define AppExeName "DittoFluent.exe"

[Setup]
AppId={{8F54C9A2-3D71-4B8E-9C42-2E1A7D60F3B9}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher={#AppPublisher}
AppPublisherURL={#AppURL}
AppSupportURL={#AppURL}/issues
AppUpdatesURL={#AppURL}/releases
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
LicenseFile=..\LICENSE
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputDir={#OutputDir}
OutputBaseFilename=DittoFluent-Setup-v{#AppVersion}-win-x64
SetupIconFile=..\Assets\installer.ico
WizardImageFile=..\Assets\installer_banner_light.bmp
WizardImageFileDynamicDark=..\Assets\installer_banner_dark.bmp
WizardSmallImageFile=..\Assets\installer_small_light.bmp
WizardSmallImageFileDynamicDark=..\Assets\installer_small_dark.bmp
UninstallDisplayIcon={app}\{#AppExeName}
UninstallDisplayName={#AppName}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern dynamic
CloseApplications=force
CloseApplicationsFilter=*.exe,*.dll
RestartApplications=no
VersionInfoVersion={#AppVersion}.0
VersionInfoCompany={#AppPublisher}
VersionInfoProductName={#AppName}
VersionInfoProductVersion={#AppVersion}
VersionInfoDescription={#AppName} Windows 11 Installer

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked
Name: "autostart"; Description: "Launch {#AppName} automatically when Windows starts"; GroupDescription: "Startup:"

[Files]
Source: "{#SourceDir}\*"; DestDir: "{app}"; Excludes: "*.pdb,*.lib,*.exp,*.ipdb,*.iobj,resources.*.pri,Assets\installer*.*,DittoFluentAI.exe,*.gguf,*.onnx,llama.dll,ggml*.dll,onnxruntime.dll"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Comment: "Fluent Design 2 Clipboard Manager for Windows 11"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExeName}"; Tasks: desktopicon; Comment: "Fluent Design 2 Clipboard Manager for Windows 11"

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "DittoFluent"; ValueData: """{app}\{#AppExeName}"" --minimized"; Tasks: autostart; Flags: uninsdeletevalue

[Run]
Filename: "{app}\{#AppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(AppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\{#AppExeName}"; Flags: nowait skipifnotsilent

[Code]
function InitializeSetup(): Boolean;
var
  ResultCode: Integer;
begin
  // End elevated scheduled task first (if running in Elevated Mode), then stop any remaining instance
  Exec('schtasks.exe', '/End /TN "DittoFluent"', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(250);
  Exec('taskkill.exe', '/F /IM DittoFluentAI.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec('taskkill.exe', '/F /IM DittoFluent.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(150);
  Result := True;
end;

function InitializeUninstall(): Boolean;
var
  ResultCode: Integer;
begin
  Exec('schtasks.exe', '/End /TN "DittoFluent"', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Sleep(200);
  Exec('taskkill.exe', '/F /IM DittoFluentAI.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Exec('taskkill.exe', '/F /IM DittoFluent.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
  Result := True;
end;
