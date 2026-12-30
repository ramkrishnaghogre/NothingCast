#define MyAppName "NothingCast"
#define MyAppVersion "2.1.0"
#define MyAppPublisher "NothingCast Contributors"
#define MyAppExeName "NothingCastReceiver.exe"

[Setup]
AppId={{8F5E2B7A-4C91-4E2A-9D31-6B7C8E9F0123}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
OutputDir=..\final
OutputBaseFilename=NothingCast-Windows-Setup
SetupIconFile=res\app.ico
UninstallDisplayIcon={app}\{#MyAppExeName}
Compression=lzma2/ultra64
SolidCompression=yes
WizardStyle=modern
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
LicenseFile=..\LICENSE

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "build\Release\{#MyAppExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\LICENSE"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\README.md"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; IconFilename: "{app}\{#MyAppExeName}"
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; IconFilename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "netsh"; Parameters: "advfirewall firewall delete rule name=""NothingCast Receiver"""; Flags: runhidden; StatusMsg: "Configuring Windows Firewall..."
Filename: "netsh"; Parameters: "advfirewall firewall add rule name=""NothingCast Receiver (TCP)"" dir=in action=allow program=""{app}\{#MyAppExeName}"" protocol=TCP localport=47820,47821 profile=private,public"; Flags: runhidden; StatusMsg: "Allowing encrypted A/V stream through firewall..."
Filename: "netsh"; Parameters: "advfirewall firewall add rule name=""NothingCast Receiver (UDP Discovery)"" dir=in action=allow program=""{app}\{#MyAppExeName}"" protocol=UDP localport=47819 profile=private,public"; Flags: runhidden; StatusMsg: "Allowing local discovery through firewall..."
Filename: "{app}\{#MyAppExeName}"; Description: "{cm:LaunchProgram,{#StringChange(MyAppName, '&', '&&')}}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "netsh"; Parameters: "advfirewall firewall delete rule name=""NothingCast Receiver (TCP)"""; Flags: runhidden; RunOnceId: "DelFwTcp"
Filename: "netsh"; Parameters: "advfirewall firewall delete rule name=""NothingCast Receiver (UDP Discovery)"""; Flags: runhidden; RunOnceId: "DelFwUdp"
