; Windows installer for StreamGuard (Inno Setup 6).
;
; Build the plugin and stage it first:
;   cmake --install build_x64 --config RelWithDebInfo --prefix stage
; then:
;   iscc /DAppVersion=0.3.0 /DStageDir=..\stage installer\streamguard.iss
;
; The installer puts the plugin into the OBS Studio folder it finds in the
; registry (or the one the user picks). Code signing happens outside this
; script (see .github/workflows/build.yml: it signs when a certificate secret
; is configured).

#ifndef AppVersion
  #define AppVersion "0.3.0"
#endif
#ifndef StageDir
  #define StageDir "..\stage"
#endif

[Setup]
AppId={{4F0C2B7E-5A8D-4C51-9B7E-1E2A6C9D3F10}
AppName=StreamGuard for OBS Studio
AppVersion={#AppVersion}
AppPublisher=StreamGuard
DefaultDirName={code:ObsDir}
DirExistsWarning=no
DisableProgramGroupPage=yes
Uninstallable=yes
UninstallFilesDir={app}\data\obs-plugins\streamguard\uninstall
OutputBaseFilename=StreamGuard-{#AppVersion}-Windows-x64-Installer
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
WizardStyle=modern
AppPublisherURL=https://github.com/ahmedhassantariq/streamguard
AppSupportURL=https://github.com/ahmedhassantariq/streamguard/issues
AppCopyright=Copyright (C) 2026 The StreamGuard authors. GPL-2.0-or-later.
VersionInfoDescription=StreamGuard for OBS Studio installer
LicenseFile=..\LICENSE

[Messages]
SelectDirLabel3=Setup will install StreamGuard into this OBS Studio folder.
SelectDirBrowseLabel=This should be the folder that contains bin\64bit\obs64.exe.

[Files]
Source: "{#StageDir}\obs-plugins\64bit\streamguard.dll"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion
Source: "{#StageDir}\obs-plugins\64bit\streamguard.pdb"; DestDir: "{app}\obs-plugins\64bit"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#StageDir}\data\obs-plugins\streamguard\*"; DestDir: "{app}\data\obs-plugins\streamguard"; Flags: ignoreversion recursesubdirs

[Code]
function ObsDir(Param: String): String;
var
  Path: String;
begin
  // OBS' own installer records its folder as the default value of this key.
  if RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', Path) and (Path <> '') then
    Result := Path
  else
    Result := ExpandConstant('{commonpf64}\obs-studio');
end;

function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  if (CurPageID = wpSelectDir) and
     not FileExists(AddBackslash(WizardDirValue) + 'bin\64bit\obs64.exe') then
    Result := MsgBox('This folder does not look like an OBS Studio installation ' +
                     '(bin\64bit\obs64.exe is missing). Install here anyway?',
                     mbConfirmation, MB_YESNO) = IDYES;
end;
