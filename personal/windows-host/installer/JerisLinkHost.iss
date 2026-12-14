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
; user's own temporary folder. The Apps entry runs the helper with
; /UNINSTALLER=<the uninstaller this Setup made>, which runs that the same
; way; Setup stops, and rolls back, when the entry cannot be made so (see
; RegisterPreviousData).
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
; Round 11, item 1: what the helper WriteHelper makes has to hash to.
#define UninstallHelperSha256 GetSHA256OfFile(UninstallHelperExe)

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
; files; CurUninstallStepChanged deletes it once it has ended. So Setup's
; rollback does not delete it either: round 8, item 3, DeinitializeSetup
; does, whenever Setup wrote it and did not finish. Round 9, item 3: only
; what Setup read back once it wrote it (see DeinitializeSetup); round 10:
; that same file (its volume and file id), not another file with the same
; content. Round 11, item 1: over an install that has the helper (an
; upgrade), Setup writes it as before, and never removes it. On a new install,
; Setup puts it in {tmp} and WriteHelper makes the one in the install folder:
; a new file (never one that is there already), held open with no one else
; let write, rename or delete it until its file id and SHA-256 are read
; through that same handle, so what is recorded is the file Setup wrote.
#ifdef CiSkipHelperCopy
; CI only (windows-host.yml, T22b): over an install, the helper is not
; written (its source is never there), as when the copy is skipped: what is
; in the install folder then is the helper there was before.
Source: "{win}\Temp\JerisLinkHost-ci-not-there.bin"; DestDir: "{app}"; DestName: "{#UninstallHelperName}"; Flags: external skipifsourcedoesntexist ignoreversion uninsneveruninstall; Check: HelperWasThereBefore
#else
Source: "{#UninstallHelperExe}"; DestDir: "{app}"; DestName: "{#UninstallHelperName}"; Flags: ignoreversion uninsneveruninstall; Check: HelperWasThereBefore
#endif
#ifdef CiHelperThereFirst
; CI only (windows-host.yml, T19b): a file this Setup did not write is put
; at the helper's path just before Setup writes the helper there.
Source: "{#UninstallHelperExe}"; DestDir: "{tmp}"; DestName: "{#UninstallHelperName}"; Flags: ignoreversion deleteafterinstall; Check: HelperNotThereBefore; BeforeInstall: CiHelperThereFirst; AfterInstall: WriteHelper
#else
Source: "{#UninstallHelperExe}"; DestDir: "{tmp}"; DestName: "{#UninstallHelperName}"; Flags: ignoreversion deleteafterinstall; Check: HelperNotThereBefore; AfterInstall: WriteHelper
#endif
#ifdef CiFailAfterHelper
; CI only (windows-host.yml, T15): a file after the helper whose source is
; never there, so Setup stops once it has written the helper. With
; /SUPPRESSMSGBOXES the error's Abort, which is also how Cancel ends Setup
; (6.7.1: Setup.Install.HelperFunc.pas, ProcessEvents and
; AbortRetryIgnoreTaskDialogMsgBox): exit code 5, rolled back.
#ifdef CiForeignHelper
; CI only (T17): with /DCiForeignHelper too, the helper Setup wrote is
; changed just before (CiChangeHelper).
Source: "{win}\Temp\JerisLinkHost-ci-not-there.bin"; DestDir: "{app}"; Flags: external ignoreversion; BeforeInstall: CiChangeHelper
#else
#ifdef CiSwapHelper
; CI only (T18): with /DCiSwapHelper too, the helper Setup wrote is replaced
; just before by another file with the same content (CiSwapHelper).
Source: "{win}\Temp\JerisLinkHost-ci-not-there.bin"; DestDir: "{app}"; Flags: external ignoreversion; BeforeInstall: CiSwapHelper
#else
Source: "{win}\Temp\JerisLinkHost-ci-not-there.bin"; DestDir: "{app}"; Flags: external ignoreversion
#endif
#endif
#endif
#ifdef CiChangeHelperLate
; CI only (windows-host.yml, T22a): on a new install, the helper Setup wrote
; is changed once WriteHelper is done with it, before Setup writes the Apps
; entry (CiChangeHelperLate).
Source: "..\USAGE.md"; DestDir: "{tmp}"; DestName: "ci-change-helper-late.txt"; Flags: ignoreversion deleteafterinstall; BeforeInstall: CiChangeHelperLate
#endif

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

[UninstallRun]
; Review of #107 (round 6, item 1): never run. Setup goes through this right
; after it writes the Apps entry (6.7.1: Setup.Install.pas, PerformInstall:
; RegisterUninstallInfo, then RecordUninstallRunEntries) and records it only
; when the entry does not run the helper (see RegisterPreviousData); its file
; name is then asked for, and StopSetup stops Setup there: everything is
; rolled back (exit code 4) before the service is set up. Round 11, item 1:
; so it does when WriteHelper could not make the helper. Round 12, item 2:
; and when the helper in the install folder, right before the entry is
; pointed at it, is not the one this setup carries (its SHA-256; on a new
; install, the file WriteHelper made too), on a new install and an upgrade
; alike. This is where Setup
; can be stopped from [Code] at all while it installs: an exception raised in
; AfterInstall or in a Check function is handed to Application.HandleException
; and Setup goes on (6.7.1: Setup.MainFunc.pas, NotifyInstallEntry and
; ShouldProcessEntry); one raised while a constant is expanded here is not.
Filename: "{code:StopSetup}"; Check: SetupMustStop; RunOnceId: "JLStopSetup"; Flags: runhidden

[Code]
type
  // BY_HANDLE_FILE_INFORMATION (GetFileInformationByHandle): 13 DWORDs.
  TFileIdentity = record
    Attributes: Cardinal;
    CreatedLow, CreatedHigh, AccessedLow, AccessedHigh, WrittenLow, WrittenHigh: Cardinal;
    Volume: Cardinal;
    SizeHigh, SizeLow: Cardinal;
    Links: Cardinal;
    IndexHigh, IndexLow: Cardinal;
  end;
  // FILE_ID_INFO (GetFileInformationByHandleEx, FileIdInfo): the 64-bit
  // volume serial number, then the 128-bit file id (FILE_ID_128), as DWORDs
  // (low first).
  TFileIdInfo = record
    VolumeLow, VolumeHigh: Cardinal;
    Id0, Id1, Id2, Id3: Cardinal;
  end;

var
  ServiceSetupFailed, UninstallEntryFailed, UninstallEntryBound, HelperWasThere: Boolean;
  PrepareRan, PrepareOk, InstallDone, HelperWrote, HelperIdOk: Boolean;
  RunDir, HelperSha, HelperIdWhy, HelperWriteWhy, EntryWhy: String;
  HelperId: TFileIdInfo;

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

// Review of #107 (round 7, item 1): where -Prepare records what was there
// before Setup changes it (files, Start menu shortcut, Apps entry, service
// state), in the locked-down run folder, for -Restore.
function BackupArgs: String;
begin
  Result := ' -Backup ' + AddQuotes(RunDir + '\old');
end;

// Before any file is written: the install folder must be safe for a
// LocalSystem service (checked by the new JerisLinkHost.exe itself); it is
// then made, or given exactly its owner and DACL, so only SYSTEM and
// Administrators may write in it, and checked again; the files Setup keeps
// there are checked (no link, no hard link) before Setup opens or replaces
// them; a running JerisLinkHost service is stopped so its exe can be
// replaced. A refusal ends Setup here (exit code 7), with nothing
// installed. Review of #107 (round 2, item 3): run from the locked-down
// run folder, once its files are checked. Round 7, item 1: what is there
// is recorded first (BackupArgs), for DeinitializeSetup to put back when
// Setup does not finish.
#ifdef CiForeignHelper
// CI only (windows-host.yml, T17): the helper this Setup wrote, changed
// before the file after it fails (CiFailAfterHelper), so what is at its
// path is no longer what Setup wrote there.
procedure CiChangeHelper;
begin
  if SaveStringToFile(ExpandConstant('{app}\{#UninstallHelperName}'), 'CI: changed after Setup wrote it', True) then
    Log('host-setup: CI build (CiForeignHelper): changed ' + ExpandConstant('{app}\{#UninstallHelperName}') + ' after Setup wrote it');
end;
#endif
#ifdef CiSwapHelper
// CI only (windows-host.yml, T18): the helper this Setup wrote, replaced
// before the file after it fails (CiFailAfterHelper) by a copy of it put in
// its place, as a second Setup writing the same helper there could: what is
// at its path has the SHA-256 Setup read back, but it is another file.
procedure CiSwapHelper;
var
  Helper, Twin: String;
begin
  Helper := ExpandConstant('{app}\{#UninstallHelperName}');
  Twin := Helper + '.ci-twin';
  if not CopyFile(Helper, Twin, True) then
    Log('host-setup: CI build (CiSwapHelper): could not copy ' + Helper)
  else if not DeleteFile(Helper) then
    Log('host-setup: CI build (CiSwapHelper): could not delete ' + Helper)
  else if not RenameFile(Twin, Helper) then
    Log('host-setup: CI build (CiSwapHelper): could not rename ' + Twin + ' to ' + Helper)
  else
    Log('host-setup: CI build (CiSwapHelper): replaced ' + Helper + ' with a copy of it (the same content, another file)');
end;
#endif

#ifdef CiChangeHelperLate
// CI only (windows-host.yml, T22a): the helper this Setup wrote on a new
// install, changed after WriteHelper has checked it and let it go, before
// Setup writes the Apps entry.
procedure CiChangeHelperLate;
var
  Helper: String;
begin
  Helper := ExpandConstant('{app}\{#UninstallHelperName}');
  if not HelperWasThere then
    if SaveStringToFile(Helper, 'CI: changed after Setup wrote it', True) then
      Log('host-setup: CI build (CiChangeHelperLate): changed ' + Helper + ' after Setup wrote it, before the Apps entry is written');
end;
#endif

#ifdef CiHelperThereFirst
// CI only (windows-host.yml, T19b): on a new install, a file this Setup did
// not write put at the helper's path once -Prepare has passed, just before
// Setup writes the helper there, as a second Setup writing it could.
procedure CiHelperThereFirst;
var
  Helper: String;
begin
  Helper := ExpandConstant('{app}\{#UninstallHelperName}');
  if not HelperWasThere then
    if SaveStringToFile(Helper, 'CI: put there before this Setup wrote the helper', False) then
      Log('host-setup: CI build (CiHelperThereFirst): put a file this Setup did not write at ' + Helper);
end;
#endif

// Round 11, item 1: which [Files] entry writes the helper (see there).
function HelperWasThereBefore: Boolean;
begin
  Result := HelperWasThere;
end;

function HelperNotThereBefore: Boolean;
begin
  Result := not HelperWasThere;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  HelperWasThere := FileExists(ExpandConstant('{app}\{#UninstallHelperName}'));
#ifdef CiSkipHelperCopy
  if HelperWasThere then
    Log('host-setup: CI build (CiSkipHelperCopy): ' + ExpandConstant('{app}\{#UninstallHelperName}') + ' is not written over: the helper there before is left');
#endif
#ifdef CiForeignHelper
  // CI only (windows-host.yml, T17): a file at the helper's path that this
  // Setup does not write, put there once Setup has looked (when the install
  // folder is there and the helper is not), as someone who may write in a
  // folder -Prepare then refuses could.
  if not HelperWasThere then
    if DirExists(ExpandConstant('{app}')) then
      if SaveStringToFile(ExpandConstant('{app}\{#UninstallHelperName}'), 'CI: a file this Setup did not write', False) then
        Log('host-setup: CI build (CiForeignHelper): put a file this Setup did not write at ' + ExpandConstant('{app}\{#UninstallHelperName}'));
#endif
  ExtractTemporaryFile('{#MyAppExeName}');
  ExtractTemporaryFile('host-setup.ps1');
  if RunDir = '' then
    Result := MakeRunDir
  else
    Result := CheckRunDir;
  if Result = '' then
  begin
    PrepareRan := True;
    Result := RunHostSetup(RunDir + '\host-setup.ps1', '-Prepare ' + RunDirArgs + BackupArgs);
    PrepareOk := Result = '';
  end;
end;

// Attributes of a path, -1 when they cannot be read (see InitializeUninstall).
function GetFileAttributesW(lpFileName: String): Integer;
  external 'GetFileAttributesW@kernel32.dll stdcall';

// Review of #107 (round 10): a file is known by its volume and file id, read
// through a handle that is then what reads its SHA-256 and, in
// DeinitializeSetup, deletes it. Round 11, item 2: the 64-bit volume serial
// number and the 128-bit file id (FILE_ID_INFO), as Windows gives them; the
// 64-bit file index GetFileInformationByHandle gives need not be unique on
// ReFS.
const
  JL_FILE_READ_DATA = $1;
  JL_FILE_WRITE_DATA = $2;
  JL_FILE_READ_ATTRIBUTES = $80;
  JL_FILE_DELETE = $10000;
  JL_FILE_SHARE_READ = 1;
  JL_CREATE_NEW = 1;
  JL_OPEN_EXISTING = 3;
  JL_FILE_ATTRIBUTE_NORMAL = $80;
  JL_FILE_FLAG_OPEN_REPARSE_POINT = $200000;
  JL_FILE_DISPOSITION_INFO = 4;
  JL_FILE_ID_INFO = 18;
  JL_FILE_DISPOSITION_INFO_EX = 21;
  // FILE_DISPOSITION_FLAG_DELETE or FILE_DISPOSITION_FLAG_POSIX_SEMANTICS: the
  // name goes at once, as DeleteFileW does, even while another program (a
  // scanner) still has the file open.
  JL_DISPOSITION_DELETE_POSIX = 3;
  JL_LMEM_ZEROINIT = $40;
  JL_FILE_ID_INFO_SIZE = 24;

function CreateFileW(lpFileName: String; dwDesiredAccess, dwShareMode: Cardinal; lpSecurityAttributes: Integer;
  dwCreationDisposition, dwFlagsAndAttributes: Cardinal; hTemplateFile: Integer): Integer;
  external 'CreateFileW@kernel32.dll stdcall';
function GetFileInformationByHandle(hFile: Integer; var Info: TFileIdentity): Integer;
  external 'GetFileInformationByHandle@kernel32.dll stdcall';
function GetFileInformationByHandleEx(hFile, FileInformationClass, lpFileInformation: Integer; dwBufferSize: Cardinal): Integer;
  external 'GetFileInformationByHandleEx@kernel32.dll stdcall';
function SetFileInformationByHandle(hFile, FileInformationClass: Integer; var Info: Cardinal; dwBufferSize: Cardinal): Integer;
  external 'SetFileInformationByHandle@kernel32.dll stdcall';
function CloseHandle(hObject: Integer): Integer;
  external 'CloseHandle@kernel32.dll stdcall';
function LocalAlloc(uFlags, uBytes: Cardinal): Integer;
  external 'LocalAlloc@kernel32.dll stdcall';
function LocalFree(hMem: Integer): Integer;
  external 'LocalFree@kernel32.dll stdcall';
procedure MoveFileIdInfo(var Destination: TFileIdInfo; Source: Integer; Length: Cardinal);
  external 'RtlMoveMemory@kernel32.dll stdcall';

// A file opened by its path with share read only (no one may write, rename or
// delete it while the handle is open), not through a link at that path.
function OpenFileOnly(const Path: String; Access: Cardinal): Integer;
begin
  Result := CreateFileW(Path, Access, JL_FILE_SHARE_READ, 0, JL_OPEN_EXISTING, JL_FILE_FLAG_OPEN_REPARSE_POINT, 0);
end;

function ShaOfHandle(H: Integer): String;
var
  S: THandleStream;
begin
  S := THandleStream.Create(H);
  try
    Result := GetSHA256OfStream(S);
  finally
    S.Free;
  end;
end;

// A DWORD as 8 hex digits.
function Hex8(V: Cardinal): String;
var
  I, D: Integer;
  W: Cardinal;
begin
  Result := '';
  W := V;
  for I := 1 to 8 do
  begin
    D := W and 15;
    Result := Copy('0123456789ABCDEF', D + 1, 1) + Result;
    W := W shr 4;
  end;
end;

// "volume <16 hex digits>, file id <32 hex digits>": each one number, as
// fsutil file queryFileID gives the file id.
function FileIdText(const Id: TFileIdInfo): String;
begin
  Result := 'volume ' + Hex8(Id.VolumeHigh) + Hex8(Id.VolumeLow) + ', file id ' + Hex8(Id.Id3) + Hex8(Id.Id2) + Hex8(Id.Id1) +
    Hex8(Id.Id0);
end;

function SameFileId(const A, B: TFileIdInfo): Boolean;
begin
  Result := (A.VolumeLow = B.VolumeLow) and (A.VolumeHigh = B.VolumeHigh) and (A.Id0 = B.Id0) and (A.Id1 = B.Id1) and
    (A.Id2 = B.Id2) and (A.Id3 = B.Id3);
end;

// Review of #107 (round 11, item 2): the volume serial number and file id of
// the file H is open on (FileIdInfo, read into memory LocalAlloc gives, so it
// is aligned as Windows wants it). False when they cannot be read, or there
// is none (all zeros), and Why says so: then which file it is cannot be told
// for sure. In CI (windows-host.yml, T20b, built with /DCiNoFileId) every
// file id reads as all zeros, as on a file system that gives none.
function ReadFileId(H: Integer; var Id: TFileIdInfo; var Why: String): Boolean;
var
  Buf: Integer;
begin
  Result := False;
  Why := '';
  Id.VolumeLow := 0;
  Id.VolumeHigh := 0;
  Id.Id0 := 0;
  Id.Id1 := 0;
  Id.Id2 := 0;
  Id.Id3 := 0;
  Buf := LocalAlloc(JL_LMEM_ZEROINIT, JL_FILE_ID_INFO_SIZE);
  if Buf = 0 then
  begin
    Why := 'its file id could not be read: ' + SysErrorMessage(DLLGetLastError);
    Exit;
  end;
  if GetFileInformationByHandleEx(H, JL_FILE_ID_INFO, Buf, JL_FILE_ID_INFO_SIZE) = 0 then
    Why := 'its file id could not be read: ' + SysErrorMessage(DLLGetLastError)
  else
    MoveFileIdInfo(Id, Buf, JL_FILE_ID_INFO_SIZE);
  LocalFree(Buf);
  if Why <> '' then
    Exit;
#ifdef CiNoFileId
  Id.Id0 := 0;
  Id.Id1 := 0;
  Id.Id2 := 0;
  Id.Id3 := 0;
  Log('host-setup: CI build (CiNoFileId): a file id read as all zeros');
#endif
  if ((Id.VolumeLow = 0) and (Id.VolumeHigh = 0)) or ((Id.Id0 = 0) and (Id.Id1 = 0) and (Id.Id2 = 0) and (Id.Id3 = 0)) then
    Why := 'Windows gives no file id for it (' + FileIdText(Id) + ')'
  else
    Result := True;
end;

// Deletes the file H is open on (with delete access) through H.
function DeleteThroughHandle(H: Integer): String;
var
  Gone: Cardinal;
begin
  Result := '';
  Gone := JL_DISPOSITION_DELETE_POSIX;
  if SetFileInformationByHandle(H, JL_FILE_DISPOSITION_INFO_EX, Gone, 4) = 0 then
  begin
    Gone := 1;
    if SetFileInformationByHandle(H, JL_FILE_DISPOSITION_INFO, Gone, 1) = 0 then
      Result := 'it could not be deleted: ' + SysErrorMessage(DLLGetLastError);
  end;
end;

#ifdef CiSwapBeforeId
function CiDeleteFileW(lpFileName: String): Integer;
  external 'DeleteFileW@kernel32.dll stdcall';

// CI only (windows-host.yml, T19): the helper this Setup wrote, replaced by a
// copy of it (the same content, another file) after Setup wrote it and before
// Setup reads its file id, as a second Setup writing the same helper there
// could.
procedure CiSwapBeforeIdNow(const Helper, Source: String);
var
  Twin: String;
  Err: Integer;
begin
  Twin := Helper + '.ci-twin';
  if not CopyFile(Source, Twin, True) then
  begin
    Log('host-setup: CI build (CiSwapBeforeId): could not copy ' + Source);
    Exit;
  end;
  if CiDeleteFileW(Helper) = 0 then
  begin
    Err := DLLGetLastError;
    DeleteFile(Twin);
    Log(Format('host-setup: CI build (CiSwapBeforeId): could not replace %s before Setup read its file id: %s (error %d)', [Helper, SysErrorMessage(Err), Err]));
  end
  else if not RenameFile(Twin, Helper) then
    Log('host-setup: CI build (CiSwapBeforeId): deleted ' + Helper + ' but could not rename ' + Twin + ' to it')
  else
    Log('host-setup: CI build (CiSwapBeforeId): replaced ' + Helper + ' with a copy of it (the same content, another file) before Setup read its file id');
end;
#endif

// Review of #107 (round 11, item 1): on a new install, makes the helper in
// the install folder, once Setup has put it in {tmp} (AfterInstall; the
// install folder is locked down by then: -Prepare passed). A new file only
// (CREATE_NEW): a file that is there already is not this Setup's, is never
// written over, and is left (Setup stops, exit code 4). The handle that
// makes it lets no one else write, rename or delete it (share read only)
// and is held until what DeinitializeSetup goes by (its volume serial number
// and 128-bit file id, and its SHA-256 read back) has been read through it,
// so that is the file Setup wrote and no other (round 9, item 3; round 10).
// A copy that fails, or a helper that does not hash to the one this setup
// was built with, is deleted through that handle, and Setup stops (exit
// code 4, as it does for a file already there): this only records why
// (HelperWriteWhy), and StopSetup stops Setup (see [UninstallRun]). With no
// reliable file id, Setup goes on, and leaves the helper if it does not
// finish. Round 12, item 2: HelperWriteWhy says Setup did not finish writing
// the helper until WriteHelper has, so an exception WriteHelper does not
// handle (Inno Setup logs it and goes on) still stops Setup.
procedure WriteHelper;
var
  Path, Source, Why, Left: String;
  H, Err: Integer;
  Src: TFileStream;
  Dst: THandleStream;
begin
  Path := ExpandConstant('{app}\{#UninstallHelperName}');
  Source := ExpandConstant('{tmp}\{#UninstallHelperName}');
  HelperWrote := False;
  HelperIdOk := False;
  HelperIdWhy := '';
  HelperWriteWhy := 'Setup did not finish writing ' + Path;
  HelperSha := '';
  H := CreateFileW(Path, JL_FILE_READ_DATA or JL_FILE_WRITE_DATA or JL_FILE_READ_ATTRIBUTES or JL_FILE_DELETE, JL_FILE_SHARE_READ, 0,
    JL_CREATE_NEW, JL_FILE_ATTRIBUTE_NORMAL or JL_FILE_FLAG_OPEN_REPARSE_POINT, 0);
  if H = -1 then
  begin
    Err := DLLGetLastError;
    Log('host-setup: left ' + Path + ': Setup could not make it as a new file: ' + SysErrorMessage(Err) + ' (error ' + IntToStr(Err) + ')');
    HelperWriteWhy := 'Setup could not make ' + Path + ': ' + SysErrorMessage(Err);
    Exit;
  end;
  HelperWrote := True;
  Why := '';
  try
    try
      Src := TFileStream.Create(Source, $20);
      try
        Dst := THandleStream.Create(H);
        try
          Dst.CopyFrom(Src, Src.Size, 65536);
#ifdef CiSwapBeforeId
          CiSwapBeforeIdNow(Path, Source);
#endif
          HelperIdOk := ReadFileId(H, HelperId, HelperIdWhy);
          Dst.Seek(0, 0);
          HelperSha := GetSHA256OfStream(Dst);
        finally
          Dst.Free;
        end;
      finally
        Src.Free;
      end;
      if CompareText(HelperSha, '{#UninstallHelperSha256}') <> 0 then
        Why := Path + ' is not the helper this setup was built with (SHA-256 ' + HelperSha + ', not {#UninstallHelperSha256})';
    except
      Why := Path + ' could not be written: ' + GetExceptionMessage;
    end;
    if Why = '' then
    begin
#ifdef CiWriteHelperThrows
      // CI only (windows-host.yml, T22c): WriteHelper stops here with an
      // exception, once it has written and read back the helper and before it
      // logs it, as any error it does not handle would; Inno Setup logs it
      // and goes on.
      Log('host-setup: CI build (CiWriteHelperThrows): an exception in WriteHelper');
      RaiseException('CI: an exception in WriteHelper');
#endif
      if HelperIdOk then
        Log('host-setup: wrote ' + Path + ' (SHA-256 ' + HelperSha + ', ' + FileIdText(HelperId) + ')')
      else
        Log('host-setup: wrote ' + Path + ' (SHA-256 ' + HelperSha + '), with no reliable file id (' + HelperIdWhy +
          '): it is left there if Setup does not finish');
    end
    else
    begin
      HelperSha := '';
      Log('host-setup: ' + Why);
      Left := DeleteThroughHandle(H);
      if Left = '' then
      begin
        HelperWrote := False;
        Log('host-setup: removed ' + Path);
      end
      else
        Log('host-setup: left ' + Path + ': ' + Left);
    end;
  finally
    CloseHandle(H);
  end;
  HelperWriteWhy := Why;
end;

// Review of #107 (round 10): deletes the helper at Path only when it is the
// file WriteHelper made (its volume and file id) with the SHA-256 read back
// then, both checked through one handle that no one else may write, rename
// or delete through while it is open, and deleted through that handle (so not
// by its path, where another file could be by then). Round 11, item 2: the
// 128-bit file id and 64-bit volume serial number; with no reliable file id
// for what is there, it is left. Returns '' once it is deleted, else why it
// is left.
function DeleteHelperWritten(const Path: String): String;
var
  H: Integer;
  Info: TFileIdentity;
  Id: TFileIdInfo;
  Got, Why: String;
begin
  H := OpenFileOnly(Path, JL_FILE_READ_DATA or JL_FILE_READ_ATTRIBUTES or JL_FILE_DELETE);
  if H = -1 then
  begin
    Result := 'it could not be opened to be checked: ' + SysErrorMessage(DLLGetLastError);
    Exit;
  end;
  try
    try
      if GetFileInformationByHandle(H, Info) = 0 then
        Result := 'it could not be read: ' + SysErrorMessage(DLLGetLastError)
      else if (Info.Attributes and $410) <> 0 then
        Result := 'it is not a plain file (attributes ' + IntToStr(Info.Attributes) + ')'
      else if not ReadFileId(H, Id, Why) then
        Result := 'no reliable file id to tell it by: ' + Why
      else if not SameFileId(Id, HelperId) then
        Result := 'it is not the file this Setup wrote (' + FileIdText(Id) + ', not ' + FileIdText(HelperId) + ')'
      else
      begin
        Got := ShaOfHandle(H);
        if CompareText(Got, HelperSha) <> 0 then
          Result := 'it is not the helper this Setup wrote (SHA-256 ' + Got + ', not ' + HelperSha + ')'
        else
          Result := DeleteThroughHandle(H);
      end;
    except
      Result := 'it could not be read: ' + GetExceptionMessage;
    end;
  finally
    CloseHandle(H);
  end;
end;

// Review of #107 (round 12, item 2): '' when the helper at Path, open as H
// (share read only: no one may write, rename or delete it while the Apps
// entry is pointed at it), is the one this setup carries: a plain file whose
// SHA-256, read through H, is the one this setup was built with. On a new
// install, also only once WriteHelper made it and finished (HelperWrote, the
// SHA-256 it read back), and, with a reliable file id, the same file (its
// volume and 128-bit file id). Else why not: then the entry is not pointed
// at it and Setup is stopped and rolled back (StopSetup). On an upgrade
// Inno Setup writes it by its path (a copy can be skipped), so what is
// there is checked by its content.
function CheckHelperToBind(const Path: String; H: Integer): String;
var
  Info: TFileIdentity;
  Id: TFileIdInfo;
  Got, Why: String;
begin
  Result := '';
  try
    if (not HelperWasThere) and (not HelperWrote) then
      Result := 'Setup did not write ' + Path
    else if (not HelperWasThere) and (CompareText(HelperSha, '{#UninstallHelperSha256}') <> 0) then
      Result := 'Setup did not finish writing ' + Path
    else if GetFileInformationByHandle(H, Info) = 0 then
      Result := Path + ' could not be read: ' + SysErrorMessage(DLLGetLastError)
    else if (Info.Attributes and $410) <> 0 then
      Result := Path + ' is not a plain file (attributes ' + IntToStr(Info.Attributes) + ')'
    else
    begin
      if (not HelperWasThere) and HelperIdOk then
      begin
        if not ReadFileId(H, Id, Why) then
          Result := Path + ': no reliable file id to tell it by: ' + Why
        else if not SameFileId(Id, HelperId) then
          Result := Path + ' is not the file this Setup wrote (' + FileIdText(Id) + ', not ' + FileIdText(HelperId) + ')';
      end;
      if Result = '' then
      begin
        Got := ShaOfHandle(H);
        if CompareText(Got, '{#UninstallHelperSha256}') <> 0 then
          Result := Path + ' is not the helper this setup was built with (SHA-256 ' + Got + ', not {#UninstallHelperSha256})';
      end;
    end;
  except
    Result := Path + ' could not be read: ' + GetExceptionMessage;
  end;
end;

// uninsNNN.exe (the names Inno Setup gives its uninstaller: unins000.exe to
// unins999.exe).
function IsUninstallerName(const Name: String): Boolean;
var
  I: Integer;
begin
  Result := (Length(Name) = 12) and (CompareText(Copy(Name, 1, 5), 'unins') = 0) and (CompareText(Copy(Name, 9, 4), '.exe') = 0);
  if Result then
    for I := 6 to 8 do
      if (Name[I] < '0') or (Name[I] > '9') then
        Result := False;
end;

// Points the Apps entry at the helper (both strings) and reads them back:
// '' when they are what they should be, else why not.
function WriteUninstallEntry(const Key, Want: String): String;
var
  Got, Why: String;
begin
  Why := '';
#ifdef CiBreakUninstallEntry
  Log('host-setup: CI build (CiBreakUninstallEntry): the Apps entry is not pointed at the helper');
#else
  if not RegWriteStringValue(HKLM, Key, 'UninstallString', Want) then
    Why := 'UninstallString in HKLM\' + Key + ' could not be written'
  else if not RegWriteStringValue(HKLM, Key, 'QuietUninstallString', Want + ' /SILENT') then
    Why := 'QuietUninstallString in HKLM\' + Key + ' could not be written';
#endif
  if Why = '' then
  begin
    Got := '';
    if not RegQueryStringValue(HKLM, Key, 'UninstallString', Got) then
      Got := '';
    if CompareStr(Got, Want) <> 0 then
      Why := 'UninstallString in HKLM\' + Key + ' is [' + Got + '], not [' + Want + ']'
    else
    begin
      Got := '';
      if not RegQueryStringValue(HKLM, Key, 'QuietUninstallString', Got) then
        Got := '';
      if CompareStr(Got, Want + ' /SILENT') <> 0 then
        Why := 'QuietUninstallString in HKLM\' + Key + ' is [' + Got + '], not [' + Want + ' /SILENT]';
    end;
  end;
  Result := Why;
end;

// Review of #107 (round 5, item 3): Inno Setup's uninstaller copies itself to
// _unins.tmp in a folder it makes in TEMP and runs that copy (6.7.1:
// Setup.Uninstall.pas, RunFirstPhase, CreateTempDir and CopyFile), so run
// from the Apps entry it would run from the user's own temporary folder. The
// entry runs the helper instead, which runs the uninstaller next to it with
// TMP and TEMP on a folder in {win}\Temp only SYSTEM and Administrators may
// open.
// Round 6, item 1: the helper is told which uninstaller, the one this Setup
// made ({uninstallexe}: unins000.exe, or another number when a file named
// unins000.* is in {app} already; Setup.Install.pas,
// GenerateUninstallInfoFilename): UninstallString is
// "<app>\JerisLinkHostUninstall.exe" /UNINSTALLER=uninsNNN.exe (and
// QuietUninstallString the same with /SILENT). Setup calls this right after
// it writes the entry (RegisterUninstallInfo); both strings are written and
// read back. When that fails, SetupMustStop is True and StopSetup
// stops Setup (see [UninstallRun]) before the service is set up, so there is
// never an entry that runs the uninstaller itself.
// Round 12, item 2: not by whether a helper is there, but by what it is: it
// is opened (share read only, held until both strings are read back) and
// checked (CheckHelperToBind), on a new install and an upgrade.
procedure RegisterPreviousData(PreviousDataKey: Integer);
var
  Key, App, Helper, Unins, Want, Why: String;
  H: Integer;
begin
  UninstallEntryBound := False;
  EntryWhy := '';
  Key := 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}_is1';
  App := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  Helper := App + '\{#UninstallHelperName}';
  Unins := ExpandConstant('{uninstallexe}');
  Want := '"' + Helper + '" /UNINSTALLER=' + ExtractFileName(Unins);
  Why := '';
  if CompareText(RemoveBackslashUnlessRoot(ExtractFileDir(Unins)), App) <> 0 then
    Why := 'the uninstaller is ' + Unins + ', not in ' + App
  else if not IsUninstallerName(ExtractFileName(Unins)) then
    Why := 'the uninstaller is ' + Unins + ', not uninsNNN.exe'
  else if not FileExists(Unins) then
    Why := Unins + ' is not there'
  else if HelperWriteWhy <> '' then
    Why := HelperWriteWhy
  else
  begin
    H := OpenFileOnly(Helper, JL_FILE_READ_DATA or JL_FILE_READ_ATTRIBUTES);
    if H = -1 then
      Why := Helper + ' could not be opened to be checked: ' + SysErrorMessage(DLLGetLastError)
    else
    begin
      try
        Why := CheckHelperToBind(Helper, H);
        if Why = '' then
          Why := WriteUninstallEntry(Key, Want);
      finally
        CloseHandle(H);
      end;
    end;
  end;
  UninstallEntryBound := Why = '';
  EntryWhy := Why;
  if UninstallEntryBound then
    Log('host-setup: the Apps entry uninstalls through ' + Want)
  else
    Log('host-setup: the Apps entry does not uninstall through the helper: ' + Why);
end;

// Round 11, item 1: True too when WriteHelper could not make the helper.
function SetupMustStop: Boolean;
begin
  Result := (not UninstallEntryBound) or (HelperWriteWhy <> '');
end;

// Asked for only when the Apps entry does not run the helper: stops Setup,
// which rolls back what it did (files, the uninstaller and the entry) with
// exit code 4. DeinitializeSetup deletes the helper (not in the uninstall
// log) when this Setup put it there. Round 7, item 1: on an upgrade, it
// puts back the install there was before (see DeinitializeSetup).
// Round 8, item 3: so it does for every other way Setup does not finish.
// Round 11, item 1: and when WriteHelper could not make the helper: a file
// there already is left; a copy that failed or a helper that does not hash
// to this setup's is deleted through the handle that made it (WriteHelper).
// Round 12, item 2: and when the helper is not the one this setup carries
// right before the entry is pointed at it (CheckHelperToBind).
function StopSetup(Param: String): String;
begin
  if HelperWriteWhy <> '' then
  begin
    Log('host-setup: stopping Setup: ' + HelperWriteWhy);
    RaiseException(HelperWriteWhy + ' (see the setup log). Setup was stopped and what it did was undone (an install there was before is put back as it was); ' +
      'the new service was not set up. Run this setup again.');
  end;
  UninstallEntryFailed := True;
  Log('host-setup: stopping Setup: the Apps entry would not uninstall through {#UninstallHelperName}: ' + EntryWhy);
  RaiseException('The Apps entry for JerisLink Host could not be set to uninstall through {#UninstallHelperName}: ' + EntryWhy + ' (see the setup log). ' +
    'Setup was stopped and what it did was undone (an install there was before is put back as it was); the new service was not set up. ' +
    'Run this setup again.');
  Result := '';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Args, Why: String;
begin
#ifdef CiSpoilRunDir
  // CI only (windows-host.yml, T16): once -Prepare has run, the script in
  // the run folder is changed, so it no longer hashes to what this setup was
  // built with when Setup then does not finish.
  if (CurStep = ssInstall) and (RunDir <> '') then
    if SaveStringToFile(RunDir + '\host-setup.ps1', #13#10 + '# CI: changed after -Prepare' + #13#10, True) then
      Log('host-setup: CI build (CiSpoilRunDir): changed ' + RunDir + '\host-setup.ps1 after -Prepare');
#endif
  if CurStep <> ssPostInstall then
    Exit;
  // Round 7, item 1: Setup finished (ssPostInstall comes only then), so
  // nothing is put back from here on.
  InstallDone := True;
  // Round 6, item 1: StopSetup has stopped Setup before this when the Apps
  // entry does not run the helper; the service is never set up without it.
  if (not UninstallEntryBound) or (HelperWriteWhy <> '') then
  begin
    ServiceSetupFailed := True;
    Log('host-setup: the Apps entry does not uninstall through {#UninstallHelperName}: the service is not set up');
    SuppressibleMsgBox('The JerisLink Host service was not set up: the Apps entry does not uninstall through {#UninstallHelperName}.' + #13#10 +
      'Run this setup again.', mbCriticalError, MB_OK, IDOK);
    Exit;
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

// Setup ran to the end but the service is not set up: 10 (Inno Setup itself
// uses 1 to 8). Round 6, item 1: an Apps entry that would not run the helper
// is no longer an exit code of its own (it was 11, with the service set up):
// StopSetup stops Setup, which then ends with 4.
function GetCustomSetupExitCode: Integer;
begin
  if ServiceSetupFailed then
    Result := 10
  else
    Result := 0;
end;

// The run folder goes when Setup ends, but for the one case below.
// Review of #107 (round 7, item 1): when -Prepare ran but Setup did not
// finish (StopSetup, a failure, a cancel; Inno Setup has rolled back by
// now), what -Prepare recorded is put back first (host-setup.ps1 -Restore,
// from the run folder, checked again): the files with what they had before
// (the rollback keeps those that were there with Setup's new contents), the
// Start menu shortcut and every value of the Apps entry (the rollback
// deletes both), and the service started again when it was running.
// Review of #107 (round 9, item 1): a file there before Setup that someone
// other than SYSTEM, Administrators and TrustedInstaller could change stops
// Setup at -Prepare, before anything is recorded or changed.
// Round 8, item 2: when -Restore fails, the run folder is kept as it was
// made (only SYSTEM and Administrators may change it), with what was
// recorded and the script that puts it back; the log and the message name
// it and give the command that puts it back once the cause is fixed.
// Round 9, item 2: the run folder's script and exe are checked against the
// SHA-256 this setup was built with first; when they fail, -Restore is not
// run and the folder is kept as well (what was recorded is in it), but no
// command is given: the log and the message say not to run them, and to
// run this setup again.
// Round 8, item 3: whenever -Prepare ran and Setup did not finish (StopSetup,
// a file that cannot be copied, Cancel), the helper this Setup put in the
// install folder (kept out of the uninstall log, so not rolled back; Inno
// Setup 6.7.1, Setup.Install.pas, uninsneveruninstall) goes, and the folder
// with it when nothing else is left in it. Round 9, item 3: only when
// -Prepare passed (the folder is locked down) and Setup wrote the helper,
// and only a plain file there with the SHA-256 Setup read back; anything
// else at that path is left, and the log says why. Round 10: only the same
// file too (its volume and file id), checked and deleted through one handle
// (DeleteHelperWritten): another file with the same content put there, as a
// second Setup writing the same helper could, is left. Round 11: what is
// gone by is what WriteHelper read through the handle that made the file
// (item 1), the 128-bit file id and 64-bit volume serial number (item 2); a
// helper with no reliable file id is left.
procedure DeinitializeSetup;
var
  App, Helper, Why, Retry: String;
  Attr: Integer;
  KeepRunDir: Boolean;
begin
  KeepRunDir := False;
  if PrepareRan and not InstallDone and (RunDir <> '') then
    if FileExists(RunDir + '\old\old-install.xml') then
    begin
      Why := CheckRunDir;
      if Why <> '' then
      begin
        KeepRunDir := True;
        Log('host-setup: did not put back the install there was before Setup: ' + Why);
        Log('host-setup: kept ' + RunDir + ' (what was there before Setup is in ' + RunDir + '\old; only SYSTEM and Administrators may change it)');
        Log('host-setup: do not run ' + RunDir + '\host-setup.ps1 or ' + RunDir + '\{#MyAppExeName}: they are not the ones this setup was built with');
        Log('host-setup: run this setup again; then delete ' + RunDir);
        SuppressibleMsgBox('Setup did not finish, and the JerisLink Host install there was before was not put back: the files that put it back ' +
          'are not the ones this setup was built with:' + #13#10#13#10 + Why + #13#10#13#10 +
          'Do not run the files in ' + RunDir + '. What was there before Setup is kept in ' + RunDir + '\old (only SYSTEM and ' +
          'Administrators may change it). Run this setup again, then delete ' + RunDir + '.', mbCriticalError, MB_OK, IDOK);
      end
      else
      begin
        Why := RunHostSetup(RunDir + '\host-setup.ps1', '-Restore ' + RunDirArgs + BackupArgs);
        if Why = '' then
          Log('host-setup: put back the install there was before Setup')
        else
        begin
          KeepRunDir := True;
          Retry := ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe') + ' -NoProfile -NonInteractive -ExecutionPolicy Bypass -File ' +
            AddQuotes(RunDir + '\host-setup.ps1') + ' -Restore ' + RunDirArgs + BackupArgs;
          Log('host-setup: could not put back the install there was before Setup: ' + Why);
          Log('host-setup: kept ' + RunDir + ' (what was there before Setup is in ' + RunDir + '\old; only SYSTEM and Administrators may change it)');
          Log('host-setup: to put it back once the cause is fixed, run as an administrator: ' + Retry);
          Log('host-setup: then delete ' + RunDir);
          SuppressibleMsgBox('Setup did not finish, and the JerisLink Host install there was before could not all be put back:' + #13#10#13#10 +
            Why + #13#10 + 'What was there before Setup is kept in ' + RunDir + '\old (only SYSTEM and Administrators may change it). ' +
            'Once the cause is fixed, put it back by running this as an administrator (it is also in the setup log):' + #13#10#13#10 +
            Retry + #13#10#13#10 + 'Then delete ' + RunDir + '. Or run this setup again.', mbCriticalError, MB_OK, IDOK);
        end;
      end;
    end;
  if PrepareRan and not InstallDone and not HelperWasThere then
  begin
    App := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
    Helper := App + '\{#UninstallHelperName}';
    Attr := GetFileAttributesW(Helper);
    if Attr <> -1 then
    begin
      Why := '';
      if not PrepareOk then
        Why := 'this Setup did not write it (-Prepare did not pass, so Setup wrote no file)'
      else if not HelperWrote then
        Why := 'this Setup did not write it'
      else if HelperSha = '' then
        Why := 'what this Setup wrote there could not be read back'
      else if not HelperIdOk then
        Why := 'no reliable file id was read for what this Setup wrote there (' + HelperIdWhy + ')'
      else if (Attr and $410) <> 0 then
        Why := 'it is not a plain file (attributes ' + IntToStr(Attr) + ')'
      else
        Why := DeleteHelperWritten(Helper);
      if Why <> '' then
        Log('host-setup: left ' + Helper + ': ' + Why)
      else
      begin
        Log('host-setup: removed ' + Helper);
        if RemoveDir(App) then
          Log('host-setup: removed ' + App)
        else if DirExists(App) then
          Log('host-setup: ' + App + ' is not empty; left there');
      end;
    end;
  end;
  if KeepRunDir then
    Log('host-setup: kept ' + RunDir)
  else if RunDir <> '' then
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
// Round 6, item 1: UninstallString is "<app>\JerisLinkHostUninstall.exe"
// /UNINSTALLER=uninsNNN.exe (the helper and the uninstaller it runs, next to
// it), or, as Setup writes it before RegisterPreviousData (and as older
// builds left it), "<app>\uninsNNN.exe". Exe is the program it runs (quotes
// taken off); UninsName the uninstaller in that folder ('' when none can be
// told).
procedure ParseUninstallString(const S: String; var Exe, UninsName: String);
var
  Rest: String;
  I: Integer;
begin
  Exe := Trim(S);
  Rest := '';
  if Copy(Exe, 1, 1) = '"' then
  begin
    Rest := Copy(Exe, 2, Length(Exe));
    I := Pos('"', Rest);
    if I > 0 then
    begin
      Exe := Copy(Rest, 1, I - 1);
      Rest := Trim(Copy(Rest, I + 1, Length(Rest)));
    end
    else
    begin
      Exe := Rest;
      Rest := '';
    end;
  end;
  UninsName := '';
  if CompareText(ExtractFileName(Exe), '{#UninstallHelperName}') = 0 then
  begin
    I := Pos('/UNINSTALLER=', Uppercase(Rest));
    if I > 0 then
    begin
      UninsName := Copy(Rest, I + 13, Length(Rest));
      I := Pos(' ', UninsName);
      if I > 0 then
        UninsName := Copy(UninsName, 1, I - 1);
    end
    else
      UninsName := 'unins000.exe';
  end
  else
    UninsName := ExtractFileName(Exe);
end;

function InitializeUninstall: Boolean;
var
  Key, This, Owner, Entry, Unins, UninsName, Why: String;
  Attr, Err: Integer;
begin
  Result := True;
  Key := 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{E3002435-4E12-4829-8BBA-7EF7A77FF3E3}_is1';
  if not RegKeyExists(HKLM, Key) then
    Exit;
  This := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  Entry := '';
  Unins := '';
  UninsName := '';
  if RegQueryStringValue(HKLM, Key, 'UninstallString', Entry) then
    ParseUninstallString(Entry, Unins, UninsName)
  else
    Entry := '';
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
  // Round 5, item 3; round 6, item 1: the entry runs the helper, which runs
  // the uninstaller it names (/UNINSTALLER=) in its folder; that install can
  // be uninstalled only with both there.
  else if (Unins <> '') and FileExists(Unins) and (UninsName <> '') and FileExists(AddBackslash(Owner) + UninsName) then
    Why := 'JerisLink Host is installed in ' + Owner + ' now, and the Apps entry and the Start menu shortcut are that install''s;' +
      ' this uninstaller (in ' + This + ') would delete them. Uninstall that install first (Apps, or ' + Entry + '),' +
      ' then run this one again to remove ' + This + '.'
  else
  begin
    if Unins = '' then
      Unins := 'the Apps entry names none'
    else if not FileExists(Unins) then
      Unins := Unins + ' is not there'
    else if UninsName = '' then
      Unins := 'the Apps entry names no uninstaller'
    else
      Unins := AddBackslash(Owner) + UninsName + ' is not there';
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
// uninstall log). Run from the Apps entry, it waits for the uninstaller,
// which ends once Uninstall has deleted the files and is told to (6.7.1:
// Setup.Uninstall.pas, DeleteUninstallDataFiles, before usPostUninstall), so
// it ends within moments; it is deleted then, and the install folder with
// it.
// Round 6, item 4: if it cannot be deleted in 20 seconds, it is renamed to
// JerisLinkHostUninstall-<time>-<n>.old (a running exe can be renamed) and
// only that name is deleted when Windows restarts, with the install folder
// if it is empty then. The helper's own name is never marked, so a helper a
// later Setup puts there before the restart stays. One that cannot be
// renamed is left (and logged), not marked. .old files left by an earlier
// uninstall are deleted first.
procedure RemoveUninstallHelper;
var
  App, Helper, Old: String;
  Found: TFindRec;
begin
  App := RemoveBackslashUnlessRoot(ExpandConstant('{app}'));
  Helper := App + '\{#UninstallHelperName}';
  if FindFirst(App + '\JerisLinkHostUninstall-*.old', Found) then
  begin
    try
      repeat
        if (Found.Attributes and $10) = 0 then
          if DeleteFile(App + '\' + Found.Name) then
            Log('host-setup: removed ' + App + '\' + Found.Name);
      until not FindNext(Found);
    finally
      FindClose(Found);
    end;
  end;
  DelayDeleteFile(Helper, 80);
  if FileExists(Helper) then
  begin
    Old := App + '\JerisLinkHostUninstall-' + GetDateTimeString('yyyymmddhhnnss', '-', ':') + '-' + IntToStr(Random(1000000)) + '.old';
    if RenameFile(Helper, Old) then
    begin
      Log('host-setup: ' + Helper + ' could not be deleted; renamed it to ' + Old + ', which (and ' + App +
        ', if empty then) is deleted when Windows restarts');
      try
        RestartReplace(Old, '');
        RestartReplace(App, '');
      except
        Log('host-setup: ' + GetExceptionMessage);
      end;
    end
    else
      Log('host-setup: ' + Helper + ' could not be deleted or renamed; left there (not marked to be deleted when Windows restarts)');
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
