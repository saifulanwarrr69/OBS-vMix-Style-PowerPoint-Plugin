[Setup]
AppName=OBS vMix-Style PowerPoint Plugin
AppVersion=1.0.0
DefaultDirName={autopf}\obs-studio
DefaultGroupName=OBS Studio
OutputDir=Output
OutputBaseFilename=obs-vmix-ppt-installer
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
DirExistsWarning=no

[Files]
Source: "..\build\Release\obs-vmix-ppt.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion

[Messages]
WelcomeLabel2=Installer ini akan memasang plugin PowerPoint (vMix Style) ke dalam folder OBS Studio Anda secara otomatis.%n%nPastikan OBS Studio dalam keadaan tertutup sebelum melanjutkan.
