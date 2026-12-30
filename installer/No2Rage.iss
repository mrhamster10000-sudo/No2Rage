; No2Rage v1.0.0 Windows x64 installer
; Build through: cmake --build build --config Release --target package_installer
; or scripts/build_installer.ps1. The build script supplies the authoritative
; AppVersion generated from the CMake project version.

#ifndef AppVersion
  #error AppVersion must be supplied. Use cmake --build build --config Release --target package_installer or scripts/build_installer.ps1.
#endif

#ifndef SourceDir
  #define SourceDir "..\"
#endif

#ifndef BuildDir
  #define BuildDir SourceDir + "build\Release\"
#endif

#ifndef OutputDir
  #define OutputDir SourceDir + "dist"
#endif

#define MyAppName "No2Rage"
#define MyAppExeName "No2Rage.exe"
#define MyCliExeName "No2Rage-cli.exe"
#define MyInstallerName "No2Rage-Setup-" + AppVersion + "-x64"

[Setup]
AppId={{EDB20670-B36B-46B1-86B2-F581A0B2A36A}
AppName={#MyAppName}
AppVersion={#AppVersion}
AppVerName={#MyAppName} {#AppVersion}
VersionInfoVersion={#AppVersion}
VersionInfoProductVersion={#AppVersion}
VersionInfoDescription={#MyAppName} Setup
VersionInfoProductName={#MyAppName}
VersionInfoOriginalFilename={#MyInstallerName}.exe
DefaultDirName={autopf64}\{#MyAppName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
DisableWelcomePage=no
LicenseFile={#SourceDir}LICENSE
OutputDir={#OutputDir}
OutputBaseFilename={#MyInstallerName}
SetupIconFile={#SourceDir}src\ui\win32\assets\no2rage_icon.ico
UninstallDisplayName={#MyAppName}
UninstallDisplayIcon={app}\{#MyAppExeName}
MinVersion=10.0
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
CloseApplications=yes
CloseApplicationsFilter=*.exe
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
DirExistsWarning=auto
AlwaysRestart=no

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#BuildDir}{#MyAppExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#BuildDir}{#MyCliExeName}"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}installer\no2rage-install.marker"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}LICENSE"; DestDir: "{app}"; DestName: "LICENSE.txt"; Flags: ignoreversion
Source: "{#SourceDir}installer\THIRD-PARTY-NOTICES.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}README.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#SourceDir}third_party\sqlite\LICENSE.md"; DestDir: "{app}\licenses"; DestName: "sqlite-license.md"; Flags: ignoreversion
Source: "{#SourceDir}third_party\flag-icons\LICENSE.md"; DestDir: "{app}\licenses"; DestName: "flag-icons-license.md"; Flags: ignoreversion

[Icons]
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{localappdata}\{#MyAppName}"; IconFilename: "{app}\{#MyAppExeName}"; Comment: "No2Rage network monitoring dashboard"
Name: "{group}\No2Rage command-line tool"; Filename: "{app}\{#MyCliExeName}"; Parameters: "--help"; WorkingDir: "{localappdata}\{#MyAppName}"; IconFilename: "{app}\{#MyCliExeName}"; Comment: "Open No2Rage command-line options"
Name: "{commondesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; WorkingDir: "{localappdata}\{#MyAppName}"; IconFilename: "{app}\{#MyAppExeName}"; Tasks: desktopicon

[Run]
Filename: "{app}\{#MyAppExeName}"; Description: "Launch {#MyAppName}"; WorkingDir: "{localappdata}\{#MyAppName}"; Flags: nowait postinstall skipifsilent
