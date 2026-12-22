; ORBITAL Desktop Windows kurulumu (Inno Setup 6). Yönetici izni istemez: %LOCALAPPDATA%\Programs altına kurulur.
; CI: iscc /DSurum=0.6.4 /DKaynak=<dist\Orbital> packaging\windows\orbital.iss
; Uygulama kendini günceller: kurulumu /VERYSILENT /GUNCELLE=1 ile çalıştırır (bkz. AppController::runWindowsSetup).
#ifndef Surum
  #error Surum tanımlı değil
#endif
#ifndef Cikti
  #define Cikti "..\.."
#endif

[Setup]
AppId={{7C1E5B0A-3D0C-4B7E-9C55-0B17A1DE5C70}
AppName=ORBITAL Desktop
AppVersion={#Surum}
AppVerName=ORBITAL Desktop
AppPublisher=Origin Edge
AppPublisherURL=https://orbital.oedge.xyz
AppSupportURL=https://orbital.oedge.xyz
VersionInfoVersion={#Surum}
DefaultDirName={autopf}\ORBITAL Desktop
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.17763
OutputDir={#Cikti}
OutputBaseFilename=Orbital-windows-x64-setup
SetupIconFile=..\..\resources\orbital.ico
UninstallDisplayIcon={app}\Orbital.exe
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
CloseApplications=force
RestartApplications=no

[Languages]
Name: "tr"; MessagesFile: "compiler:Languages\Turkish.isl"
Name: "en"; MessagesFile: "compiler:Default.isl"

[Tasks]
Name: "masaustu"; Description: "{cm:CreateDesktopIcon}"

[InstallDelete]
Type: filesandordirs; Name: "{app}\*"

[Files]
Source: "{#Kaynak}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{autoprograms}\ORBITAL Desktop"; Filename: "{app}\Orbital.exe"
Name: "{autodesktop}\ORBITAL Desktop"; Filename: "{app}\Orbital.exe"; Tasks: masaustu

[Run]
Filename: "{app}\Orbital.exe"; Description: "{cm:LaunchProgram,ORBITAL Desktop}"; Flags: nowait postinstall skipifsilent
Filename: "{app}\Orbital.exe"; Flags: nowait; Check: YenidenAc

[Code]
function YenidenAc: Boolean;
begin
  Result := WizardSilent and (ExpandConstant('{param:GUNCELLE|0}') = '1');
end;
