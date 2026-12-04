[Setup]
AppId={{E60AD2B3-CECF-4A90-B760-2E1BBB2F9648}
AppName=P2P Remote
AppVersion={#AppVersion}
AppPublisher=P2P Remote
DefaultDirName={localappdata}\Programs\P2P Remote
DefaultGroupName=P2P Remote
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UninstallDisplayIcon={app}\p2premote_qt.exe
OutputBaseFilename=p2premote-{#AppVersion}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
RestartApplications=no

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\P2P Remote"; Filename: "{app}\p2premote_qt.exe"; WorkingDir: "{app}"
Name: "{autodesktop}\P2P Remote"; Filename: "{app}\p2premote_qt.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
Filename: "{app}\p2premote_qt.exe"; Description: "{cm:LaunchProgram,P2P Remote}"; WorkingDir: "{app}"; Flags: nowait postinstall skipifsilent
