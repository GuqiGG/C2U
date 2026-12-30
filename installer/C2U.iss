#define AppVersion "0.1.0"
#ifndef Payload
  #define Payload "..\target\launcher-release\C2U"
#endif
[Setup]
AppId=C2U.Launcher
AppName=C2U
AppVersion={#AppVersion}
DefaultDirName={localappdata}\Programs\C2U
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputBaseFilename=C2U-Setup
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
[Files]
Source: "{#Payload}\*"; DestDir: "{app}"; Flags: recursesubdirs createallsubdirs ignoreversion; Excludes: "*bccompress*"
[Icons]
Name: "{autoprograms}\C2U"; Filename: "{app}\C2U.exe"
[Run]
Filename: "{app}\C2U.exe"; Description: "打开 C2U"; Flags: nowait postinstall skipifsilent
