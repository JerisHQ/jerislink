; JerisLink Windows host installer (H8, unsigned).
;
; Installs JerisLinkHost.exe into Program Files and, through host-setup.ps1
; (run from a locked-down folder in {win}\Temp, checked against the hashes
; this setup was built with; a copy goes next to the exe for Uninstall),
; registers the JerisLinkHost service (LocalSystem, automatic
; start, restart on failure), the inbound firewall rules (TCP 38400 and
; UDP 38412, tailnet addresses only, this exe only) and, when the task is
; left on, the software Secure Attention Sequence policy for services.
; Uninstall removes all of that and, unless told to keep them, the host's
; settings and password.
;
; Review of #107 (round 5, item 3): this is not the setup that is
; published. installer\build-setup.ps1 compiles it, with the uninstall
; helper JerisLinkHostUninstall.exe (bootstrap\), and builds it, with its
; SHA-256, into JerisLinkHostSetup.exe (bootstrap\), the setup that is
; published: that runs it from a folder in {win}\Temp only SYSTEM and
; Administrators may open, with TMP and TEMP on that folder, so Inno Setup's
; loader never runs setup.tmp from (and Setup never makes {tmp} in) the
; user's own temporary folder. The Apps entry runs the helper, which runs
; unins000.exe the same way (see PointUninstallEntryAtHelper).
;
; The version comes from the VERSION file at the repository root.
; build-setup.ps1 -Version x.y.z overrides it (ISCC /DMyAppVersion=x.y.z).
#ifndef UninstallHelperExe
  #error Compile this setup with installer\build-setup.ps1: it builds the uninstall helper and passes /DUninstallHelperExe=<its path>.
#endif
#define UninstallHelperName "JerisLinkHostUninstall.exe"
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
; Review of #107 (round 2, item 3): what host-setup.ps1 and the exe have to
; hash to once copied to the run folder (see MakeRunDir). CI overrides one
; to check that a mismatch stops Setup.
#ifndef HostSetupSha256
  #define HostSetupSha256 GetSHA256OfFile(AddBackslash(SourcePath) + "host-setup.ps1")
#endif
#ifndef HostExeSha256
  #define HostExeSha256 GetSHA256OfFile(AddBackslash(SourcePath) + "..\build\Release\JerisLinkHost.exe")
#endif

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
; Review of #107 (round 5, item 3): the uninstall helper the Apps entry runs.
; Not in the uninstall log: it is still running while Uninstall deletes the
; files; CurUninstallStepChanged deletes it once it has ended.
Source: "{#UninstallHelperExe}"; DestDir: "{app}"; DestName: "{#UninstallHelperName}"; Flags: ignoreversion uninsneveruninstall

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
  ServiceSetupFailed, UninstallEntryFailed: Boolean;
  RunDir: String;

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

// Review of #107 (round 2, item 3): Setup's temporary folder ({tmp}) is not
// always one only administrators may change (Setup locks it down only on a
// local disk that keeps ACLs; elsewhere it gets what the folder above it
// passes on), and a folder in this user's own temporary folder may be
// renamed and replaced by this user's programs. So host-setup.ps1 and the
// exe are not run from there: Windows PowerShell (from System32, commands
// given inline, no script file, no module) makes a new folder in
// {win}\Temp with its owner and DACL set as it is made (owner
// Administrators; SYSTEM and Administrators full control, OWNER RIGHTS read
// and run, nothing inherited), reads it back and refuses anything else,
// and copies the two files into it. Setup then checks the copies hash to
// what this setup was built with. '' when that all worked, else why not.
function PsQuote(const S: String): String;
var
  T: String;
begin
  T := S;
  StringChangeEx(T, '''', '''''', True);
  Result := '''' + T + '''';
end;

function CheckRunDir: String;
var
  Got: String;
begin
  Result := '';
  try
    Got := GetSHA256OfFile(RunDir + '\host-setup.ps1');
    if CompareText(Got, '{#HostSetupSha256}') <> 0 then
      Result := RunDir + '\host-setup.ps1 is not the one this setup was built with (SHA-256 ' + Got + ').';
    Got := GetSHA256OfFile(RunDir + '\{#MyAppExeName}');
    if CompareText(Got, '{#HostExeSha256}') <> 0 then
      Result := Result + RunDir + '\{#MyAppExeName} is not the one this setup was built with (SHA-256 ' + Got + ').';
  except
    Result := 'The files in ' + RunDir + ' could not be read: ' + GetExceptionMessage;
  end;
  if Result <> '' then
    Log('host-setup: ' + Result);
end;

function MakeRunDir: String;
var
  ResultCode, I: Integer;
  Output: TExecOutput;
  Cmd, Prefix, Line, Got: String;
begin
  Prefix := ExpandConstant('{win}\Temp\JerisLinkHostRun-');
  // ~ stands for a single quote here (no path is put in before it is changed).
  Cmd := '$ErrorActionPreference=~Stop~;' +
    '$env:PSModulePath=[IO.Path]::Combine([Environment]::GetFolderPath(~System~),~WindowsPowerShell\v1.0\Modules~);' +
    '$d=[IO.Path]::Combine([Environment]::GetFolderPath(~Windows~),~Temp\JerisLinkHostRun-~+[guid]::NewGuid().ToString(~N~));' +
    '$s=[Security.AccessControl.DirectorySecurity]::new();' +
    '$s.SetAccessRuleProtection($true,$false);' +
    '$s.SetOwner([Security.Principal.SecurityIdentifier]::new(~S-1-5-32-544~));' +
    'foreach($g in @(@(~S-1-5-18~,~FullControl~),@(~S-1-5-32-544~,~FullControl~),@(~S-1-3-4~,~ReadAndExecute~))){' +
      '$s.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new([Security.Principal.SecurityIdentifier]::new($g[0]),$g[1],~ContainerInherit,ObjectInherit~,~None~,~Allow~))};' +
    'if([IO.Directory]::Exists($d)){throw ($d+~ is already there~)};' +
    '[void][IO.Directory]::CreateDirectory($d,$s);' +
    '$r=[Security.AccessControl.DirectorySecurity]::new($d,~Owner,Access~);' +
    '$t=[string[]]@(foreach($a in $r.GetAccessRules($true,$true,[Security.Principal.SecurityIdentifier])){' +
      '$a.IdentityReference.Value+~ ~+$a.AccessControlType+~ ~+[int]$a.FileSystemRights+~ ~+[int]$a.InheritanceFlags+~ ~+[int]$a.PropagationFlags+~ ~+$a.IsInherited});' +
    '[Array]::Sort($t,[StringComparer]::Ordinal);' +
    '$got=~owner ~+$r.GetOwner([Security.Principal.SecurityIdentifier]).Value+~, protected ~+$r.AreAccessRulesProtected+~: ~+($t -join ~; ~);' +
    '$want=~owner S-1-5-32-544, protected True: S-1-3-4 Allow 1179817 3 0 False; S-1-5-18 Allow 2032127 3 0 False; S-1-5-32-544 Allow 2032127 3 0 False~;' +
    'if($got -cne $want){throw ($d+~ is not locked down: ~+$got)};' +
    'function Get-Text($x){$t=[string[]]@(foreach($a in $x.GetAccessRules($true,$true,[Security.Principal.SecurityIdentifier])){' +
      '$a.IdentityReference.Value+~ ~+$a.AccessControlType+~ ~+[int]$a.FileSystemRights+~ ~+[int]$a.InheritanceFlags+~ ~+[int]$a.PropagationFlags+~ ~+$a.IsInherited});' +
      '[Array]::Sort($t,[StringComparer]::Ordinal);~protected ~+$x.AreAccessRulesProtected+~: ~+($t -join ~; ~)};' +
    'foreach($n in @(~host-setup.ps1~,~{#MyAppExeName}~)){' +
      '$f=[IO.Path]::Combine($d,$n);[IO.File]::Copy([IO.Path]::Combine($src,$n),$f);' +
      '$fileGot=Get-Text ([Security.AccessControl.FileSecurity]::new($f,~Access~));' +
      '$fileWant=~protected False: S-1-3-4 Allow 1179817 0 0 True; S-1-5-18 Allow 2032127 0 0 True; S-1-5-32-544 Allow 2032127 0 0 True~;' +
      'if($fileGot -cne $fileWant){throw ($f+~ is not locked down: ~+$fileGot)}};' +
    '~run folder: ~+$d';
  StringChangeEx(Cmd, '~', '''', True);
  Cmd := '$src=' + PsQuote(ExpandConstant('{tmp}')) + ';' + Cmd;
  Log('host-setup: making the run folder');
  if not ExecAndCaptureOutput(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
    '-NoProfile -NonInteractive -Command "' + Cmd + '"', '', SW_HIDE, ewWaitUntilTerminated, ResultCode, Output) then
  begin
    Result := 'PowerShell did not run: ' + SysErrorMessage(ResultCode);
    Log('host-setup: ' + Result);
    Exit;
  end;
  Got := '';
  for I := 0 to GetArrayLength(Output.StdOut) - 1 do
  begin
    Line := Output.StdOut[I];
    Log('host-setup: ' + Line);
    if Pos('run folder: ', Line) = 1 then
      Got := Copy(Line, 13, Length(Line));
  end;
  for I := 0 to GetArrayLength(Output.StdErr) - 1 do
    Log('host-setup stderr: ' + Output.StdErr[I]);
  if (ResultCode <> 0) or (Length(Got) <> Length(Prefix) + 32) or (CompareText(Copy(Got, 1, Length(Prefix)), Prefix) <> 0) then
  begin
    Result := Format('No locked-down folder to run host-setup.ps1 from (exit %d, %s); see the setup log.', [ResultCode, Got]);
    Log('host-setup: ' + Result);
    Exit;
  end;
  RunDir := Got;
  Result := CheckRunDir;
end;

function RunDirArgs: String;
begin
  Result := FolderArgs + ' -CheckExe ' + AddQuotes(RunDir + '\{#MyAppExeName}');
end;

// Before any file is written: the install folder must be safe for a
// LocalSystem service (checked by the new JerisLinkHost.exe itself); it is
// then made, or given exactly its owner and DACL, so only SYSTEM and
// Administrators may write in it, and checked again; the files Setup keeps
// there are checked (no link, no hard link) before Setup opens or replaces
// them; a running JerisLinkHost service is stopped so its exe can be
// replaced. A refusal ends Setup here (exit code 7), with nothing
// installed. Review of #107 (round 2, item 3): run from the locked-down
// run folder, once its files are checked.
function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  ExtractTemporaryFile('{#MyAppExeName}');
  ExtractTemporaryFile('host-setup.ps1');
  if RunDir = '' then
    Result := MakeRunDir
  else
    Result := CheckRunDir;
  if Result = '' then
    Result := RunHostSetup(RunDir + '\host-setup.ps1', '-Prepare ' + RunDirArgs);
end;

// Review of #107 (round 5, item 3): Inno Setup's uninstaller copies itself to
// _unins.tmp in a folder it makes in TEMP and runs that copy (6.7.1:
// Setup.Uninstall.pas, RunFirstPhase, CreateTempDir and CopyFile), so run
// from the Apps entry it would run from the user's own temporary folder.
// Setup has written the entry by now (Setup.Install.pas writes
// UninstallString and QuietUninstallString before ssPostInstall); both are
// pointed at the helper, which runs unins000.exe next to it with TMP and
// TEMP on a folder in {win}\Temp only SYSTEM and Administrators may open.
// '' when that worked, else why not.
function PointUninstallEntryAtHelper: String;
var
  Key, Helper: String;
begin
  Result := '';
  Key := 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}_is1';
  Helper := ExpandConstant('{app}\{#UninstallHelperName}');
  if CompareText(ExtractFileName(ExpandConstant('{uninstallexe}')), 'unins000.exe') <> 0 then
    Result := 'the uninstaller is ' + ExpandConstant('{uninstallexe}') + ', not unins000.exe (the one ' + Helper + ' runs).'
  else if not FileExists(Helper) then
    Result := Helper + ' is not there.'
  else if not RegWriteStringValue(HKLM, Key, 'UninstallString', '"' + Helper + '"') then
    Result := 'UninstallString in HKLM\' + Key + ' could not be written.'
  else if not RegWriteStringValue(HKLM, Key, 'QuietUninstallString', '"' + Helper + '" /SILENT') then
    Result := 'QuietUninstallString in HKLM\' + Key + ' could not be written.';
  if Result = '' then
    Log('host-setup: the Apps entry uninstalls through ' + Helper)
  else
    Log('host-setup: ' + Result);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Args, Why: String;
begin
  if CurStep <> ssPostInstall then
    Exit;
  Why := PointUninstallEntryAtHelper;
  if Why <> '' then
  begin
    UninstallEntryFailed := True;
    SuppressibleMsgBox('The Apps entry for JerisLink Host was not set to uninstall through ' + '{#UninstallHelperName}' + ':' + #13#10#13#10 +
      Why + #13#10 + 'Run this setup again.', mbCriticalError, MB_OK, IDOK);
  end;
  Args := '-Install ' + RunDirArgs;
  if WizardIsTaskSelected('sas') then
    Args := Args + ' -SasPolicy';
  // Review of #107 (item 1; round 2, item 3): the script copied to the
  // locked-down run folder (checked again), not the copy in the install
  // folder.
  Why := CheckRunDir;
  if Why = '' then
    Why := RunHostSetup(RunDir + '\host-setup.ps1', Args);
  if Why <> '' then
  begin
    ServiceSetupFailed := True;
    SuppressibleMsgBox('The JerisLink Host service was not set up:' + #13#10#13#10 + Why + #13#10 +
      'Run this setup again, or uninstall JerisLink Host.', mbCriticalError, MB_OK, IDOK);
  end;
end;

// Setup ran to the end but the Apps entry does not uninstall through the
// helper: 11; else the service is not set up: 10 (Inno Setup itself uses 1
// to 8).
function GetCustomSetupExitCode: Integer;
begin
  if UninstallEntryFailed then
    Result := 11
  else if ServiceSetupFailed then
    Result := 10
  else
    Result := 0;
end;

// The run folder goes when Setup ends, whatever happened.
procedure DeinitializeSetup;
begin
  if RunDir <> '' then
    if DelTree(RunDir, True, True, True) then
      Log('host-setup: removed ' + RunDir)
    else
      Log('host-setup: could not remove ' + RunDir);
end;

// Review of #107 (round 2, item 4; round 3, item 2): the Apps entry and the
// Start menu shortcut are one each for the app id, so they are the latest
// install's: the one in the folder the entry names ("Inno Setup: App Path",
// else the folder of its UninstallString). Once Setup has installed into
// another folder, the uninstaller left in this one would delete them as it
// ends (and the other install would be left without them). It stops before
// Uninstall begins instead (nothing deleted, exit code not 0) while that
// folder is there, whether or not that install's uninstaller still is, and
// when the entry names no folder at all. With that install uninstalled
// first (or its folder gone), it removes this folder.
// Round 4, item 2: "gone" only when Windows says so (GetFileAttributes fails
// with ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND). DirExists is False for
// any failure, an access denied too, so it cannot tell a folder that is gone
// from one that cannot be read; any other failure, or a file there, stops it.
function GetFileAttributesW(lpFileName: String): Integer;
  external 'GetFileAttributesW@kernel32.dll stdcall';

function InitializeUninstall: Boolean;
var
  Key, This, Owner, Unins, Why: String;
  Attr, Err: Integer;
begin
  Result := True;
  Key := 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}_is1';
  if not RegKeyExists(HKLM, Key) then
    Exit;
  This := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  Unins := '';
  if RegQueryStringValue(HKLM, Key, 'UninstallString', Unins) then
    Unins := RemoveQuotes(Unins);
  Owner := '';
  if not RegQueryStringValue(HKLM, Key, 'Inno Setup: App Path', Owner) then
    Owner := '';
  if (Owner = '') and (Unins <> '') then
    Owner := ExtractFileDir(Unins);
  Owner := RemoveBackslashUnlessRoot(Owner);
  if (Owner <> '') and (CompareText(Owner, This) = 0) then
    Exit;
  Attr := -1;
  Err := 0;
  if Owner <> '' then
  begin
    Attr := GetFileAttributesW(Owner);
    Err := DLLGetLastError;
    if (Attr = -1) and ((Err = 2) or (Err = 3)) then
    begin
      Log('host-setup: the Apps entry names ' + Owner + ', which is gone: going on');
      Exit;
    end;
  end;
  if Owner = '' then
    Why := 'the Apps entry for JerisLink Host names no folder, so whether it and the Start menu shortcut are this install''s' +
      ' cannot be told; this uninstaller (in ' + This + ') would delete them. Run the JerisLink Host setup again (it writes' +
      ' the entry again), then uninstall.'
  else if Attr = -1 then
    Why := 'whether ' + Owner + ' (the folder the Apps entry names) is still there cannot be told (GetFileAttributes error ' +
      IntToStr(Err) + ': ' + SysErrorMessage(Err) + '). If it is, JerisLink Host is installed there, and the Apps entry and' +
      ' the Start menu shortcut are that install''s; this uninstaller (in ' + This + ') would delete them. Let administrators' +
      ' read ' + Owner + ', or uninstall that install first, then run this one again.'
  else if (Attr and $10) = 0 then
    Why := 'the Apps entry for JerisLink Host names ' + Owner + ', which is not a folder, so whether the entry and the Start menu' +
      ' shortcut are this install''s cannot be told; this uninstaller (in ' + This + ') would delete them. Run the JerisLink' +
      ' Host setup again (it writes the entry again), then uninstall.'
  // Round 5, item 3: the entry runs the helper, which runs unins000.exe in
  // its folder; that install can be uninstalled only with both there.
  else if (Unins <> '') and FileExists(Unins) and FileExists(AddBackslash(Owner) + 'unins000.exe') then
    Why := 'JerisLink Host is installed in ' + Owner + ' now, and the Apps entry and the Start menu shortcut are that install''s;' +
      ' this uninstaller (in ' + This + ') would delete them. Uninstall that install first (Apps, or ' + Unins + '),' +
      ' then run this one again to remove ' + This + '.'
  else
  begin
    if Unins = '' then
      Unins := 'the Apps entry names none'
    else if not FileExists(Unins) then
      Unins := Unins + ' is not there'
    else
      Unins := AddBackslash(Owner) + 'unins000.exe is not there';
    Why := 'JerisLink Host is installed in ' + Owner + ' now, and the Apps entry and the Start menu shortcut are that install''s;' +
      ' this uninstaller (in ' + This + ') would delete them. That install''s uninstaller is missing (' + Unins + '):' +
      ' run the JerisLink Host setup again into ' + Owner + ' (it puts it back), uninstall that install, then run this one' +
      ' again to remove ' + This + '.';
  end;
  Log('host-setup: ' + Why);
  SuppressibleMsgBox('JerisLink Host was not removed:' + #13#10#13#10 + Why + #13#10#13#10 + 'Nothing was deleted.',
    mbCriticalError, MB_OK, IDOK);
  Result := False;
end;

// Before Uninstall deletes the files: the Send to shortcuts to this exe, the
// service, the firewall rules, the event source and the policy go, then
// (unless kept) the settings.
// A silent uninstall keeps nothing.
// Review of #107 (item 6; round 2, item 5): when that fails (a Send to
// shortcut to this exe cannot be deleted, the service cannot be stopped or
// removed, a key cannot be removed, the script is not there), Uninstall
// stops here, before it deletes any file: the files, host-setup.ps1 and the
// uninstall entry stay, so it can be run again once the cause is fixed (or
// after this setup is run again). Its exit code is then not 0.
// Review of #107 (round 5, item 3): after the files, the helper (not in the
// uninstall log). Run from the Apps entry, it waits for unins000.exe, which
// ends once Uninstall has deleted the files and is told to (6.7.1:
// Setup.Uninstall.pas, DeleteUninstallDataFiles, before usPostUninstall), so
// it ends within moments; it is deleted then, and the install folder with
// it. If it cannot be deleted in 20 seconds, both are deleted when Windows
// restarts.
procedure RemoveUninstallHelper;
var
  App, Helper: String;
begin
  App := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  Helper := App + '\{#UninstallHelperName}';
  DelayDeleteFile(Helper, 80);
  if FileExists(Helper) then
  begin
    Log('host-setup: ' + Helper + ' could not be deleted; it and ' + App + ' are deleted when Windows restarts');
    try
      RestartReplace(Helper, '');
      RestartReplace(App, '');
    except
      Log('host-setup: ' + GetExceptionMessage);
    end;
  end
  else if RemoveDir(App) then
    Log('host-setup: removed ' + App)
  else if DirExists(App) then
    Log('host-setup: ' + App + ' is not empty; left there');
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Args, Why: String;
begin
  if CurUninstallStep = usPostUninstall then
    RemoveUninstallHelper;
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
