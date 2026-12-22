#define MyAppName "OBS vMix PPT & PDF Controller"
#define MyAppVersion "1.3.0"
#define MyAppPublisher "Sultan Agung Media"
#define MyPluginId "obs-vmix-ppt"

[Setup]
AppId={{8F3B2E1A-4D6C-4E9B-9A2D-7C1E5F8A3B01}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\obs-studio
DisableDirPage=no
DirExistsWarning=no
DisableProgramGroupPage=yes
OutputDir=release
OutputBaseFilename={#MyPluginId}-v{#MyAppVersion}-windows-x64-installer
Compression=lzma
SolidCompression=yes
WizardStyle=modern
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
CloseApplications=yes

[Languages]
Name: "english"; MessagesFile: "compiler:Default.isl"

[Messages]
WelcomeLabel2=Installer ini akan memasang {#MyAppName} v{#MyAppVersion} ke folder instalasi OBS Studio Anda.%n%nPastikan OBS Studio sudah ditutup sebelum melanjutkan.

[Files]
; Sesuaikan path Source jika output build CMake Anda berada di folder berbeda (mis. build\Release\obs-vmix-ppt.dll)
Source: "build\Release\{#MyPluginId}.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion
; Sertakan file locale/data jika folder data tersedia
; Source: "data\*"; DestDir: "{app}\data\obs-plugins\{#MyPluginId}"; Flags: ignoreversion recursesubdirs createallsubdirs

[UninstallDelete]
Type: files; Name: "{app}\obs-plugins\64bit\{#MyPluginId}.dll"
Type: filesandordirs; Name: "{app}\data\obs-plugins\{#MyPluginId}"

[Code]
function InitializeSetup(): Boolean;
begin
  Result := True;
end;
