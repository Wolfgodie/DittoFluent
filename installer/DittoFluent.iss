; DittoFluent v2.0.0 (Pure Native Rust) — Lean Windows x64 Installer
#define MyAppName "DittoFluent"
#define MyAppVersion "2.0.1"
#define MyAppPublisher "Wolfgodie"
#define MyAppURL "https://github.com/Wolfgodie/DittoFluent"
#define MyAppExeName "DittoFluent.exe"
#ifndef VCRedistDir
  #error "Pass /DVCRedistDir=<Visual Studio x64 Microsoft.VC143.CRT redistributable directory>."
#endif

[Setup]
AppId={{8E9E4E4B-5C12-4A42-9A56-D1770F10E972}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion} (Rust)
AppPublisher={#MyAppPublisher}
AppPublisherURL={#MyAppURL}
AppSupportURL={#MyAppURL}/issues
AppUpdatesURL={#MyAppURL}/releases
DefaultDirName={localappdata}\Programs\{#MyAppName}
DefaultGroupName={#MyAppName}
PrivilegesRequired=lowest
PrivilegesRequiredOverridesAllowed=dialog
DisableProgramGroupPage=yes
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
Source: "..\Assets\app.ico"; DestDir: "{app}\Assets"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; IconFilename: "{app}\Assets\app.ico"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; IconFilename: "{app}\Assets\app.ico"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: string; ValueName: "DittoFluent"; ValueData: """{app}\{#MyAppExeName}"" --minimized"; Flags: uninsdeletevalue; Tasks: startup

[UninstallRun]
Filename: "schtasks.exe"; Parameters: "/Delete /TN ""DittoFluentElevatedStartup"" /F"; Flags: runhidden skipifdoesntexist

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "Launch {#MyAppName}"; Flags: nowait postinstall skipifsilent
