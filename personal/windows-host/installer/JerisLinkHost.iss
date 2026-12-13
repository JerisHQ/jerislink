; JerisLink Windows host installer (H8, unsigned).
;
; Installs JerisLinkHost.exe into Program Files and, through host-setup.ps1
; (run from Setup's own temporary folder; a copy goes next to the exe for
; Uninstall), registers the JerisLinkHost service (LocalSystem, automatic
; start, restart on failure), the inbound firewall rules (TCP 38400 and
; UDP 38412, tailnet addresses only, this exe only) and, when the task is
; left on, the software Secure Attention Sequence policy for services.
; Uninstall removes all of that and, unless told to keep them, the host's
; settings and password.
;
; The version comes from the VERSION file at the repository root.
; CI may override it with: ISCC /DMyAppVersion=x.y.z JerisLinkHost.iss
#ifndef MyAppVersion
  #define VersionFile FileOpen(AddBackslash(SourcePath) + "..\..\..\VERSION")
  #define MyAppVersion Trim(FileRead(VersionFile))
  #expr FileClose(VersionFile)
  #undef VersionFile
#endif
#define MyAppName "JerisLink Host"
#define MyProductName "JerisLink"
#define MyAppPublisher "Jeris"
#define MyAppExeName "JerisLinkHost.exe"

[Setup]
AppId={{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
AppVerName={#MyAppName} {#MyAppVersion}
AppPublisher={#MyAppPublisher}
; One folder, so uninstall leaves no empty parent behind.
DefaultDirName={autopf}\JerisLink Host
DisableProgramGroupPage=yes
OutputDir=dist
OutputBaseFilename=JerisLinkHost-{#MyAppVersion}-windows-x64-setup
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
; Windows 10 22H2 (build 19045) and Windows 11.
MinVersion=10.0.19045
; A LocalSystem service, firewall rules and a machine policy.
PrivilegesRequired=admin
SetupLogging=yes
CloseApplications=yes
RestartApplications=no
UninstallDisplayIcon={app}\{#MyAppExeName}
UninstallDisplayName={#MyAppName}
WizardStyle=modern
VersionInfoVersion={#MyAppVersion}.0
VersionInfoProductName={#MyProductName}
VersionInfoProductVersion={#MyAppVersion}
VersionInfoProductTextVersion={#MyAppVersion}
VersionInfoTextVersion={#MyAppVersion}
VersionInfoCompany={#MyAppPublisher}
VersionInfoDescription={#MyAppName} Setup
VersionInfoCopyright=Copyright 2026 jeris.org

[Tasks]
Name: "sas"; Description: "Let services send Ctrl+Alt+Del (sets the Windows policy ""Disable or enable software Secure Attention Sequence"" to include Services, so the viewer can open the Ctrl+Alt+Del screen). Uninstall puts the policy back."

[Dirs]
; host-setup.ps1 -Prepare makes the folder (locked down) before Setup writes
; in it, so Setup finds it there: without this Uninstall would not remove it.
Name: "{app}"; Flags: uninsalwaysuninstall

[Files]
Source: "..\build\Release\JerisLinkHost.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "host-setup.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\USAGE.md"; DestDir: "{app}"; Flags: ignoreversion
Source: "..\..\third_party\opus\COPYING"; DestDir: "{app}"; DestName: "COPYING-opus.txt"; Flags: ignoreversion

[Icons]
; The connection settings (password, whitelist, blacklist, autostart); one UAC prompt.
Name: "{autoprograms}\JerisLink Host Settings"; Filename: "{app}\{#MyAppExeName}"; Parameters: "--connection-settings"; Comment: "JerisLink host connection settings"

[Run]
; The host does not listen until it has a password.
Filename: "{app}\{#MyAppExeName}"; Parameters: "--connection-settings"; Description: "Set the connection password now"; Flags: nowait postinstall skipifsilent runascurrentuser

[UninstallDelete]
; What the service and its agent write next to the exe.
Type: files; Name: "{app}\service.log"
Type: files; Name: "{app}\host.log"

[Code]
var
  ServiceSetupFailed: Boolean;

// Runs host-setup.ps1 in the 64-bit Windows PowerShell; everything it
// prints goes to Setup's (or Uninstall's) log. '' when it worked, else
// what went wrong, for a message box.
function RunHostSetup(const Script, Args: String): String;
var
  ResultCode, I: Integer;
  Output: TExecOutput;
  Params, Why: String;
begin
  Params := '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File ' + AddQuotes(Script) + ' ' + Args;
  Log('host-setup: powershell.exe ' + Params);
  if not ExecAndCaptureOutput(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'), Params, '', SW_HIDE,
    ewWaitUntilTerminated, ResultCode, Output) then
  begin
    Result := 'PowerShell did not run: ' + SysErrorMessage(ResultCode);
    Log('host-setup: ' + Result);
    Exit;
  end;
  Why := '';
  for I := 0 to GetArrayLength(Output.StdOut) - 1 do
  begin
    Log('host-setup: ' + Output.StdOut[I]);
    if Pos('error: ', Output.StdOut[I]) = 1 then
      Why := Why + Copy(Output.StdOut[I], 8, Length(Output.StdOut[I])) + #13#10;
  end;
  for I := 0 to GetArrayLength(Output.StdErr) - 1 do
    Log('host-setup stderr: ' + Output.StdErr[I]);
  Log(Format('host-setup: exit %d', [ResultCode]));
  if ResultCode = 0 then
    Result := ''
  else if Why <> '' then
    Result := Why
  else
    Result := Format('host-setup.ps1 failed with exit code %d (see the setup log).', [ResultCode]);
end;

function FolderArgs: String;
begin
  Result := '-Folder ' + AddQuotes(ExpandConstant('{app}'));
end;

// Before any file is written: the install folder must be safe for a
// LocalSystem service (checked by the new JerisLinkHost.exe itself); it is
// then made, or locked down, so only SYSTEM and Administrators may write in
// it, and checked again; a running JerisLinkHost service is stopped so its
// exe can be replaced. A refusal ends Setup here (exit code 7), with
// nothing installed.
function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  ExtractTemporaryFile('{#MyAppExeName}');
  ExtractTemporaryFile('host-setup.ps1');
  Result := RunHostSetup(ExpandConstant('{tmp}\host-setup.ps1'),
    '-Prepare ' + FolderArgs + ' -CheckExe ' + AddQuotes(ExpandConstant('{tmp}\{#MyAppExeName}')));
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Args, Why: String;
begin
  if CurStep <> ssPostInstall then
    Exit;
  Args := '-Install ' + FolderArgs + ' -CheckExe ' + AddQuotes(ExpandConstant('{tmp}\{#MyAppExeName}'));
  if WizardIsTaskSelected('sas') then
    Args := Args + ' -SasPolicy';
  // Review of #107 (item 1): the script Setup extracted to its own
  // temporary folder (only this administrator, Administrators and SYSTEM
  // may use it), not the copy in the install folder.
  Why := RunHostSetup(ExpandConstant('{tmp}\host-setup.ps1'), Args);
  if Why <> '' then
  begin
    ServiceSetupFailed := True;
    SuppressibleMsgBox('The JerisLink Host service was not set up:' + #13#10#13#10 + Why + #13#10 +
      'Run this setup again, or uninstall JerisLink Host.', mbCriticalError, MB_OK, IDOK);
  end;
end;

// Setup ran to the end but the service is not set up: 10 (Inno Setup itself
// uses 1 to 8).
function GetCustomSetupExitCode: Integer;
begin
  if ServiceSetupFailed then
    Result := 10
  else
    Result := 0;
end;

// Before Uninstall deletes the files: the service, the firewall rules, the
// event source and the policy go, then (unless kept) the settings.
// A silent uninstall keeps nothing.
// Review of #107 (item 6): when that fails (the service cannot be stopped
// or removed, a key cannot be removed, the script is not there), Uninstall
// stops here, before it deletes any file: the files, host-setup.ps1 and the
// uninstall entry stay, so it can be run again once the cause is fixed (or
// after this setup is run again). Its exit code is then not 0.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Args, Why: String;
begin
  if CurUninstallStep <> usUninstall then
    Exit;
  Args := '-Uninstall ' + FolderArgs;
  if not UninstallSilent then
    if SuppressibleMsgBox('Also delete the JerisLink Host settings and connection password?' + #13#10#13#10 +
      'Choose No to keep them for a later install.', mbConfirmation, MB_YESNO, IDYES) = IDNO then
      Args := Args + ' -KeepSettings';
  Why := RunHostSetup(ExpandConstant('{app}\host-setup.ps1'), Args);
  if Why <> '' then
  begin
    Log('Uninstall stopped before deleting any file: ' + Why);
    SuppressibleMsgBox('JerisLink Host was not removed:' + #13#10#13#10 + Why + #13#10 +
      'No file was deleted. Fix the cause and uninstall again (or run the JerisLink Host setup again, then uninstall).',
      mbCriticalError, MB_OK, IDOK);
    Abort;
  end;
end;
