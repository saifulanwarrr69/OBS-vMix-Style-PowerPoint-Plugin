[Setup]
AppName=OBS vMix-Style PowerPoint & PDF Plugin
AppVersion=1.1.0
AppPublisher=Saiful Anwar
DefaultDirName={commonpf}\obs-studio
DisableDirPage=no
DefaultGroupName=OBS vMix-Style PPT Plugin
OutputBaseFilename=obs-vmix-ppt-installer
Compression=lzma2
SolidCompression=yes
ArchitecturesInstallIn64BitMode=x64compatible

[Files]
Source: "..\build\obs-vmix-ppt.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion
