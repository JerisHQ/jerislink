# JerisLink Windows host — usage guide

> Status: experimental development build (phases H1–H8). Unsigned, not included in a published GitHub Release yet, and not security audited. Use only on machines and a Tailscale tailnet you control.

`JerisLinkHost.exe` streams a Windows PC's screen, sound, input, clipboard, and files to a JerisLink viewer over your [Tailscale](https://tailscale.com) tailnet. Like the macOS host, it adds no transport encryption of its own and listens only on a tailnet IPv4 address (`100.64.0.0/10`) unless explicitly configured for `loopback` testing.

For low-level protocol notes, log field definitions, and test suite details, see [README.md](README.md).

## Build from source

Requirements: Windows 10/11 x64, Visual Studio 2022 (C++ desktop workload), and CMake 3.20+. From a Developer Command Prompt for VS 2022:

```bat
cd personal\windows-host
cmake -S . -B build -A x64
cmake --build build --config Release --target JerisLinkHost
```

The output binary is `build\Release\JerisLinkHost.exe`. The commands below assume your working directory is `personal\windows-host` (if you `cd build\Release` or copy the executable elsewhere, omit the `build\Release\` prefix).

## Install with the installer (H8, unsigned)

`JerisLinkHost-<version>-windows-x64-setup.exe` installs the host as a Windows service. CI builds it (artifact `jerislink-windows-host-setup-unsigned`); to build it yourself, build the host as above, install Inno Setup 6.7, and run `pwsh -NoProfile -File installer\build-setup.ps1` (it builds the uninstall helper, the Inno Setup setup and the bootstrapper; the setup lands in `installer\dist\`). It needs Windows 10 22H2 (build 19045) or Windows 11, x64, and administrator rights. Neither the setup nor `JerisLinkHost.exe` is code-signed yet, so SmartScreen warns before it runs.

The setup is a small native bootstrapper (`installer\bootstrap\jlboot.cpp`) around the Inno Setup setup. It makes a folder of its own, `%windir%\Temp\JerisLinkHostBoot-<id>`, owned by Administrators with only SYSTEM and Administrators allowed and nothing inherited, and reads that back; writes the Inno Setup setup it carries there and checks it against the SHA-256 it was built with; and runs it from there with `TMP` and `TEMP` set to that folder, so Inno Setup's loader and Setup unpack and run only inside it, whatever the user's `TEMP` is. It deletes the folder when Setup ends, through the handle it has held it with since it made and checked it and only while it is still that folder, and passes on Setup's exit code; a folder that fails the check is left as it is, never cleaned up (exit code `22`), and so is one it cannot open again to delete once it lets go of it (another program has it open, say): it cannot check that it is still that folder, so it only logs it and leaves it, never deletes it or marks it for deletion by its path. It loads DLLs from System32 only (nothing from the folder it was started from) and imports only `KERNEL32` and `ADVAPI32`. Its own exit codes: `21` not run as an administrator; `22` the folder could not be made or checked; `23` the Inno Setup setup could not be written or its SHA-256 is not the one it was built with (nothing run); `24` it could not be started; `26` the DLL search could not be limited to System32. Pass `/BOOTLOG="<file>"` for a log of these steps.

What Setup does (the Windows changes are made by `installer\host-setup.ps1`, run with Windows PowerShell):

1. Before it writes anything, Setup copies `host-setup.ps1` and the new `JerisLinkHost.exe` into a new folder of its own, `%windir%\Temp\JerisLinkHostRun-<id>`, made with its permissions already set (owned by Administrators, only SYSTEM and Administrators, nothing inherited) and read back, and checks both copies against the SHA-256 the setup was built with; it runs them from there, never from its temporary folder or the install folder, and deletes that folder when it ends. Anything else stops Setup with exit code `7` and nothing installed. The new exe then checks the install folder (default `%ProgramFiles%\JerisLink Host`) and every folder above it the way the service checks itself when it starts (section 2a, code `2`): no link, and only SYSTEM, Administrators and TrustedInstaller may change them; the install folder, or the folder it is to be made in, must not pass anyone else a write right by inheritance either (`CREATOR OWNER` only, which goes to whoever makes the file; `CREATOR GROUP` counts, as it gives the maker's primary group, such as Domain Users). A folder that fails stops Setup with exit code `7` and nothing installed; the setup log says why (`refused to install into …`). The folder is then made (or, when it is there, set) before Setup writes into it: owned by Administrators, with exactly SYSTEM and Administrators full control and Users and `OWNER RIGHTS` read and run, for the folder and everything in it, nothing else and nothing inherited from above; read back and compared. The files Setup keeps there (its own five and the uninstaller's `unins???.exe` and `.dat`) are checked too: one that is a link or a hard link stops Setup here (exit code `7`), before Setup opens or writes any of them. An earlier install's uninstaller files (`unins???.*`: Setup appends to its uninstall log, and Uninstall later runs what that lists as an administrator) are looked at before their permissions are touched: each has to be owned by SYSTEM, Administrators or TrustedInstaller, nobody else may change or delete it, and no other program may have it open to write or delete; otherwise Setup stops here too (exit code `7`, `… is not safe to go on with: …` in the log) and nothing is changed. Delete those `unins???.*` files (do not run that uninstaller) and run Setup again: it writes a new uninstall log. Before Setup changes anything, permissions included, what is there is recorded in the run folder (copies of the files Setup keeps in the install folder and of the Start menu shortcut, every value of the Apps entry, and whether the service runs), to put back if Setup does not finish (exit code `4` below). Each of those files is opened so no other program may write or delete it, checked, and copied through that same handle; when one of them may be changed by someone other than SYSTEM, Administrators and TrustedInstaller, or is owned by someone else (Uninstall and the service run these files as an administrator), nothing is recorded to put back, the log says why (`nothing recorded to put back: …`), and Setup goes on. A running `JerisLinkHost` service is then stopped so its exe can be replaced.
2. Copies `JerisLinkHost.exe`, `USAGE.md`, `COPYING-opus.txt`, `host-setup.ps1` and the uninstall helper `JerisLinkHostUninstall.exe`, points the Apps entry at the helper (see Uninstall), and runs `host-setup.ps1` again from its run folder (both copies checked against the SHA-256 again). It checks and sets the folder again, and gives the files Setup put there (and the uninstaller's) exactly what the folder passes on, checked file by file; other files in the folder are left alone, and one of Setup's files that is a link or a hard link stops it (exit code `10`).
3. Registers the `JerisLinkHost` service as in section 2a: LocalSystem, `"<folder>\JerisLinkHost.exe" --service --log "<folder>\host.log"`, automatic start, restarted by Windows 5, 30 and 60 seconds after it fails, and the `JerisLinkHost` source in the Application event log.
4. Adds two inbound Windows Firewall rules, `JerisLinkHost-TCP-In` (TCP `38400`) and `JerisLinkHost-UDP-In` (UDP `38412`), group `JerisLink Host`: for this exe only, from `100.64.0.0/10` and `fd7a:115c:a1e0::/48` only, all profiles.
5. Task **Let services send Ctrl+Alt+Del** (on by default): adds Services to the machine policy *Disable or enable software Secure Attention Sequence* (`SoftwareSASGeneration` under `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System`: `1`, or `3` when it already allowed Ease of Access programs) and records the value it found (registry `Setup` subkey below). Nothing in the host sends Ctrl+Alt+Del yet (see Known limitations); the policy is set now so a later version can. Running Setup again with the task off puts the value it found back, unless the policy was changed since; with the task on, a value changed since Setup set it (by hand, or by a policy) is recorded as the one to put back.
6. Starts the service and adds the Start menu shortcut **JerisLink Host Settings** (`--connection-settings`, section 1). The last page offers to open it: until a connection password is set the agent exits `78` and nothing listens.

Unattended install, from an elevated prompt:

```bat
JerisLinkHost-<version>-windows-x64-setup.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG="%TEMP%\jerislink-host-setup.log"
```

Add `/MERGETASKS="!sas"` to leave the policy alone, and `/DIR="<folder>"` for another folder (it must pass the check in step 1). A silent install does not open the settings window; set the password with `"%ProgramFiles%\JerisLink Host\JerisLinkHost.exe" --connection-settings`. Exit codes: `0` installed; `7` the folder, one of the files in it, or the run folder was refused (or another check before any file was written failed); `10` the files are in place but the service, the firewall rules or the policy were not set up (the log lines start with `host-setup:`; run Setup again or uninstall); `4` Setup stopped and undid what it did, as Inno Setup does after an error: also when the Apps entry could not be set to run the uninstall helper (see below; the service is not set up then; run Setup again); over an earlier install, that install is then put back as it was (see Upgrade); `21`–`26` the bootstrapper's (above); Inno Setup's own codes otherwise.

**Upgrade:** run a newer setup over the installed one. It keeps the folder, the connection password and settings, the autostart choice (on, off, or disabled in Services), and the task choice, and starts the service again unless it is disabled. When the upgrade does not finish (Setup stopped or failed after it began to write, exit code `4`, or was cancelled then, or a file could not be copied, exit code `5`), Inno Setup's rollback leaves the files that were there with the new contents and deletes the Apps entry and the Start menu shortcut; Setup then puts back what it recorded before it began (step 1): those files as they were, the shortcut, the Apps entry with every value it had, and the service started again when it was running. The log says `host-setup: put back the install there was before Setup`, or, with a message, what could not be put back. When step 1 recorded nothing to put back (a file of that install someone else could change), nothing is put back and the log and a message say so (`the install there was before Setup was not put back`): run Setup again. When putting it back fails part way (for example the service is disabled and cannot be started), Setup keeps the run folder (`%windir%\Temp\JerisLinkHostRun-<id>`, only SYSTEM and Administrators may open it) with what it recorded in its `old` folder, and the log and the message give the command that puts it back (`host-setup: to put it back once the cause is fixed, run as an administrator: …`, `powershell.exe … host-setup.ps1 -Restore …` from that folder). Fix the cause, run that command as an administrator (exit code `0` when everything is back), then delete the folder. Disk Cleanup and Storage Sense may delete old files under `%windir%\Temp`, so do it soon; running Setup again also works. The uninstall helper is deleted whenever this Setup wrote it and did not finish (Cancel, a file that cannot be copied, an Apps entry that cannot be set), unless one was there before.

**Autostart:** the settings window's **開機自動啟動** section (開 / 關), or `JerisLinkHost.exe --autostart on|off|status` from an elevated prompt. `off` sets the service to manual start; it does not stop a running service, and the service can still be started by hand (`sc start JerisLinkHost`). A service disabled in Services shows as disabled until you turn it on here.

**Uninstall** (Settings > Apps, or `JerisLinkHostUninstall.exe /UNINSTALLER=unins000.exe` in the install folder, with the uninstaller the Apps entry names; `/VERYSILENT /SUPPRESSMSGBOXES` for no questions; these are the only supported ways, never `unins000.exe` run by itself, see below):

The Apps entry runs the uninstall helper and names the uninstaller this Setup made: `"<folder>\JerisLinkHostUninstall.exe" /UNINSTALLER=unins000.exe` (another number when a file named `unins000.*` was in the folder already; `QuietUninstallString` the same with `/SILENT`). Setup writes both and reads them back right after Inno Setup writes the entry; when that fails, Setup stops before the service is set up and undoes what it did (exit code `4`), so there is never an entry that runs the uninstaller itself. The helper checks that its folder, that uninstaller, its `.dat` and `host-setup.ps1` (which the uninstaller runs as an administrator) may be changed only by SYSTEM, Administrators and TrustedInstaller, keeps `host-setup.ps1` open so no one can write it until the uninstaller ends, makes a folder in `%windir%\Temp` the way the setup does, and runs the uninstaller with `TMP` and `TEMP` on it, so the copy Inno Setup's uninstaller makes of itself (`_unins.tmp`) runs from there and not from the user's `TEMP`. It passes on the uninstaller's exit code (`25`: no `/UNINSTALLER=uninsNNN.exe`, or more than one, or another bad argument, or a file or folder it checks is missing or may be changed by someone else; `21`, `22`, `24` and `26` as for the setup). The uninstaller's copy is still running when the helper ends, so what is left of that folder is deleted by Windows at the next restart. The helper is still running for a moment when Uninstall deletes it; if it cannot be deleted within 20 seconds, it is renamed to `JerisLinkHostUninstall-<time>-<n>.old` and only that file (and the install folder, if it is empty then) is deleted at the next restart, so a helper a new install puts there before the restart is kept. Do not run the uninstaller (`unins000.exe`) yourself: it would make its copy in your `TEMP` and run it from there as an administrator, outside the protected folder.


- removes every user's **Send to > JerisLink** shortcut that points at this exe: opened once at that user's profile path, read and deleted through that same handle, and kept (with a line in the uninstall log) when it is a link or a hard link or there is a link on the way, the profile folder included; one that is this exe's but cannot be deleted (read-only, say) stops Uninstall, once the others are tried;
- removes the `JerisLinkHost` service and its event log source;
- removes the two firewall rules, each when it is for this folder's exe;
- puts `SoftwareSASGeneration` back to the last value Setup found and did not set itself (removed if it was not set), unless it was changed since;
- asks whether to delete the settings and connection password (a silent uninstall deletes them): `HKLM\SOFTWARE\Jeris\JerisLinkHost` (and `HKLM\SOFTWARE\Jeris` when nothing else is in it) and `HKLM\SOFTWARE\JerisLinkHost`;
- then removes the install folder, `service.log` and `host.log` included, the Start menu shortcut and the Apps entry.

The Start menu shortcut and the Apps entry are one each, shared by every install of the app, so they belong to the folder Setup last installed into. After Setup was run again with another `/DIR`, the uninstaller left in the first folder stops before it begins (nothing deleted, exit code not `0`, the reason in a message and in its log) while the folder the Apps entry names is there, even when that install's uninstaller is missing (run Setup again into that folder to put it back), when the entry names no folder at all or names a file, and when that folder cannot be checked (for example administrators may not read it; the message gives the Windows error): uninstall that install first (from Apps), then run the first folder's `JerisLinkHostUninstall.exe /UNINSTALLER=uninsNNN.exe` to remove that folder. Only when Windows reports the folder the entry names as not found (`ERROR_FILE_NOT_FOUND` or `ERROR_PATH_NOT_FOUND`) is the entry stale, and the first folder's uninstaller goes on.

The service, the event log source, the policy and the settings are removed only when this folder's install is the one in use: the `JerisLinkHost` service runs this folder's exe, or, with no service, Setup last installed into this folder. When another install has them (such as a `tools\host-service-dev.ps1` install), they stay, and the uninstall log says so.

When any of this fails (a Send to shortcut of this exe cannot be deleted, the service cannot be stopped, a key cannot be removed, `host-setup.ps1` is missing), Uninstall shows why and stops before it deletes any file: the files, the uninstaller, the Start menu shortcut and the Apps entry stay, and its exit code is not `0`. Fix the cause and uninstall again; with `host-setup.ps1` missing, run Setup again first.

Files the host received for a user (`Downloads\JerisLink`) and the per-user staging folder (`%LOCALAPPDATA%\JerisLinkHost`) belong to that user and stay.

Notes:

- Remove a service installed with `tools\host-service-dev.ps1 -Uninstall` first: Setup replaces any `JerisLinkHost` service with its own and leaves the old folder in place.
- Setup runs PowerShell with `-ExecutionPolicy Bypass`. A Group Policy that sets the PowerShell execution policy to `AllSigned` or `Restricted` overrides that: Setup then stops with exit code `7` before it writes anything, and Uninstall stops before it deletes anything until the policy lets the script run again.
- Setup does not restart Windows and does not need to.
- Inno Setup's own loader unpacks Setup into a temporary folder and starts it from there before any of the checks above run, and Uninstall copies itself to one the same way; Inno Setup locks that folder down only when it is on a local volume with permissions or under `%windir%\Temp`. The bootstrapper and the uninstall helper (above) give both a folder under `%windir%\Temp` that only SYSTEM and Administrators may open, so an administrator's `TEMP` on a network share or on a drive without permissions no longer matters.

## Starting the host

### 1. Set a connection password (required)

The Windows host has no passwordless mode: if no password is set, it refuses to listen and exits with code `78`.

Open the connection settings window:

```bat
build\Release\JerisLinkHost.exe --connection-settings
```

Installed with the installer, open **JerisLink Host Settings** from the Start menu instead (the same window). If started without administrator rights, `--connection-settings` prompts UAC once and relaunches itself elevated (if UAC is declined, it exits `77`). In the window:

- **密碼 (Password):** Enter the password twice and save. It must be at least 10 NFC-normalized Unicode code points long (unlike the macOS host, which counts extended grapheme clusters after NFC normalization; ASCII passwords are checked identically, while non-ASCII combining sequences can count differently) and contain an uppercase ASCII letter (`A–Z`), a lowercase ASCII letter (`a–z`), and a symbol (not an ASCII letter, digit, or Unicode whitespace). There is no "clear password" button. Only the PBKDF2-SHA256 derived key (600,000 iterations) is stored, protected with machine-scope DPAPI under `HKLM\SOFTWARE\Jeris\JerisLinkHost\Secret\Key` (ACL restricted to `SYSTEM` and `Administrators`).
- **白名單 (Whitelist, optional):** Tailscale IPv4 addresses (`100.64.0.0/10`) allowed to attempt authentication, separated by new lines, commas, spaces, or tabs. Leave empty to allow any address that can reach the listener to try the password.
- **黑名單 (Blacklist):** Manually add or remove blocked IPv4 addresses. Repeated wrong passwords also add addresses automatically (5th/10th/15th failure locks the IP for 5/10/15 minutes; 20th failure persists a blacklist entry; 20 failures from any IPs within 60 seconds pause all challenges for 5 minutes).
- **主題 (Theme):** Switches the settings window between `green` (default) and `blue`.

Changes saved in the settings window are picked up automatically by a running host (via `RegNotifyChangeKeyValue` plus a 1-second poll). Changing the password or whitelist voids all active connections immediately; blacklisting an IP disconnects it immediately.

### 2. Run the host (elevated)

Run `JerisLinkHost.exe` from an **Administrator** command prompt (exits `77` if not elevated):

```bat
build\Release\JerisLinkHost.exe
```

Listen address selection order (in `tailnet` mode; when `--bind` is omitted and registry `ListenMode` is `loopback`, `127.0.0.1` is bound directly and `BindIP` is ignored):

1. `--bind <ipv4>` on the command line (forces `tailnet` mode and overrides registry `ListenMode` and `BindIP`; must be in `100.64.0.0/10`, otherwise exits `64`).
2. Registry `BindIP` under `HKLM\SOFTWARE\Jeris\JerisLinkHost` (used only when `ListenMode` is `tailnet`; must be in `100.64.0.0/10`, otherwise exits `78`).
3. This PC's lowest active Tailscale IPv4 address (`100.64.0.0/10`).

The host never binds `0.0.0.0` or non-tailnet interfaces. In `tailnet` mode, any explicit `--bind` address (which forces `tailnet` mode) or registry `BindIP` address must be an active IPv4 address on this PC: if that specific address is not up, the host logs `net.waiting` once and retries every 2 seconds indefinitely without falling back to another active tailnet IPv4 (the same wait applies when no address is specified and no tailnet IPv4 is up). This bind-address wait runs before the streaming loop, so `--seconds` does not time it out. Setting registry `ListenMode` to `loopback` (no UI field; applies on next start when `--bind` is not passed) binds `127.0.0.1` directly for local testing without checking `BindIP`.

### 2a. Or run it as a Windows service (H7a, dev builds)

The installer sets the service up this way (see Install with the installer); `tools\host-service-dev.ps1` below is for dev builds.

The `JerisLinkHost` service runs as LocalSystem and never listens itself. It starts one **agent** (`JerisLinkHost.exe --agent`, the host itself, as SYSTEM) in the console session on `WinSta0\Default` and keeps it running:

- A logon, logoff, user switch, or a remote session taking the console ends the agent and starts a new one at once for the new session (a connected viewer is disconnected). At the sign-in screen the agent runs with no user: file transfers are refused and Send to is off.
- An agent that exits with `64`, `77`, or `78` (for example no password yet) is started again every 30 seconds (logged once per code, then every 10 minutes). Any other exit is retried after 1, 2, 4 … 60 seconds, back to 1 second once an agent ran for 60 seconds.
- Stopping the service ends the agent (a job object), however the service ends.

File actions run as the user logged on to the console session (`files.user_context token=session`).

**UAC prompts, the lock screen and the sign-in screen (H7b, dev builds).** By default the agent's capture and input follow the active input desktop, as at the machine itself: a UAC prompt, the lock screen and the sign-in screen show on the viewer, and the input owner can click Yes or No, or type the Windows password to unlock. What does not change: the JerisLink connection password is still required, and nothing is shown or driven before it is accepted; only the input owner injects; file actions still run as the user logged on to the console session.

- After the input desktop changes (a UAC prompt comes up or goes, a lock, an unlock), viewer input is refused until the viewer has shown a picture of the new screen: the viewer reports the frames it presents (`FRAME_SHOWN`), and input goes in again only once a frame captured on the new desktop is on the viewer's screen. A lock or an unlock counts as a change even when the desktop keeps its name (the Windows 11 lock screen is on `Default`), and only a frame the host captured and sent after the change counts, reported on the viewer's current connection, and only once the socket took every packet of that frame (a packet a `--test-*` link drops does not count until a NACK repair of it goes); capture reopens at each change (`desktop.visit`). Video the encoder still held from before the change, and NACK repairs of frames from before it, are dropped right before they would go: after the pacing wait, under the gate's lock, the input desktop is named again for each packet, and a packet of a visit that is over, or one sent while the input desktop cannot be named, is dropped (`stream.dropped_old_visit`, `nack.resend_dropped reason=old_visit`, `resend_old_visit=` in `stats.net`), and the next frame sent is a key frame. Keys and clicks sent before that are dropped, never replayed, so a key or click meant for one screen never lands on the next one (an Enter typed just as a UAC prompt comes up does not answer it). A viewer that does not report frames (older builds) gets input only on the user's own unlocked desktop, 1 second after it is back, as with H7a.
- No frame goes out while the capture thread is not on the input desktop or the input desktop cannot be named (`desktop.unknown`); capture reopens and tries again.
- While the session is locked or another desktop has the input, the clipboard (both ways, including the first read when a clipboard connection opens), Explorer copy announces and `Send to` wait until the user's own desktop is back, and the last check and the step itself (a clipboard write or send, a file paste landing on the clipboard, an Explorer window starting) are one step under the desktop gate's lock, checked once more right after: a clipboard write the desktop moved under is undone (the clipboard as it was, `clipboard.rx_undone`, `file.paste_clipboard=undone`) and an Explorer window is ended at once (`file.open_folder=undone`, `reason=shell_desktop_changed`). A clipboard write is undone in its own step, before the clipboard is closed, so no program sees it and nothing can be copied over it first: the clipboard is emptied again and everything it held put back from a backup of every format taken in that same step (`restored=1`). The write's sequence number and the text it replaced are read in the write's own step, so a copy made just before or after it is never taken for the host's, and a file paste the user copied over right away is still announced. Ending Explorer is best effort: when the folder was handed to an Explorer that was already running, that request cannot be taken back and the window opens. Explorer copy announces and `Send to` go message by message under the gate: held before the first byte, they wait for the user's desktop (`file.announce=held`, `file.push=held`); stopped between two whole messages, they are aborted and the viewer is told (`CANCEL`, `file.announce=aborted`, `file.push=aborted`); a message cut part way (the desktop moved while its bytes were going) cannot be finished, so the file connection is reset instead (no `CANCEL`; `file.session=closed reason=send_failed`). Clipboard or file bytes already handed to the network before the change cannot be taken back. A new file paste or file send from the viewer at that moment is refused (`file.offer=refused reason=not_user_desktop`; the viewer is told, nothing is written). A paste already under way does not go on the clipboard (`file.paste_clipboard=paused`); a send already under way still lands in `Downloads\JerisLink`, but no Explorer window opens for it or for `REVEAL` (`reason=shell_not_user_desktop`). A clipboard write or file paste held back at its last check, after the clipboard was already emptied for it, puts back everything the clipboard held, every format, in the same step (`restored=1`; `formats=` is how many; `lost=` counts any Windows would not take back, logged rather than dropped silently). That backup is taken before anything is emptied, and the write goes ahead only when it holds every format: when the clipboard holds one that cannot be copied (owner-drawn, private or GDI-object formats, data its program fails to render, or over 256 MiB in all, bitmaps (each copied as the same bitmap and checked byte for byte: its bits a pixel, dimension and pixels, so a monochrome mask stays one; a DIB section, whose full format such as a V5 header's colour data cannot be read back, or a bitmap that cannot be copied that way is refused), metafiles and palettes counted with the rest; one of those whose size cannot be told is refused too), the write is refused and the clipboard left as it is (`clipboard.rx_refused`, `file.paste_clipboard=refused`, `reason=backup_incomplete format=0x…`; the viewer's text or paste does not land). The connection and the desktop are checked again after the backup, which can wait on a program that renders late, so a takeover or a lock meanwhile leaves the clipboard untouched. A paste whose viewer lost the session to a takeover while it waited for the clipboard does not land (`file.paste_clipboard=paused reason=voided`).
- Typing on those screens: the digit row, the punctuation keys, the numpad operators, and the numpad digits and decimal point without Shift go in as the character a US keyboard has on that key with Shift as held (`KEYEVENTF_UNICODE`), so the keyboard layout or input method of the sign-in screen (the machine's default, not the user's) cannot turn `+` into `-`. Letters, Space, Enter, the other keys, and any key pressed while Ctrl, Alt or Win is held still go as keys. A key held down keeps the way it went down until it is let go, also when the screen changes while it is held. See Known limitations for viewers with a keyboard layout other than US.
- `Ctrl+Alt+Del` (the secure attention sequence) and `Win+L` cannot be sent from the viewer yet.
- While a viewer streams, the host keeps the display on (`--keep-display on`, the default): it holds `ES_DISPLAY_REQUIRED` from the moment a viewer session holds the stream (a takeover keeps it) and gives it back once no session is left (`display.keep held reason=session`, `display.keep released reason=no_session` or `reason=host_stop`). A display that Windows turned off for idle time can make desktop duplication fail with access denied until it is on again. `--keep-display off` (for example `-HostOptions '--keep-display','off'`) never asks, and the display follows the power plan as before. When Windows refuses the request the host logs `display.keep FAIL request=hold err=<n> (the stream goes on)` once per session and streams as usual.
- To keep the H7a behaviour (the picture freezes and input is dropped on those screens), set `SecureDesktop` to `pause` (see Registry keys) and restart the service. A value other than `follow` or `pause`, or one that cannot be read, also means `pause`.
- The agent logs its mode at start (`agent.desktop_gate on mode=follow` or `mode=pause`; `setting=unknown` when the value was not understood). In follow mode each change logs `desktop.gate mode=follow input_desktop=<name> capture=on input=<on|await_frame|user_only|settle|dropped> clipboard=<on|paused> …`, and each thread that moves to a desktop logs `desktop.follow thread=<capture|input> … desktop=<name> ok=1` (`ok=0 err=<n>` when it could not). `desktop.input proof=sent gen=<n> fid=<n> visit=<n>` names the first frame of a desktop visit sent to the viewer and `desktop.input proof=shown …` says the viewer presented it (input is `on` from there). A desktop handle that could not be closed is kept and closed later (`close=kept`, `desktop.follow leave … restore=<ok|fail> close=<ok|kept>`). On those screens the capture should stay on DDA (`capture.open backend=dda`); `backend=gdi` with `dda_unavailable="dda.duplicate hr=0x80070005 (access_denied)"` means Windows refused desktop duplication there, and the picture comes from the slower GDI path. That line then ends with `dda_context="thread_desktop=<name> input_desktop=<name> moved=<0|1> access=0x<mask> session=<n> console=<n> follow=<0|1>"`: where the capture thread stood when it opened (the desktop it is on, whether follow mode moved it and with what access, the agent's session and the console's). Input that went to a desktop other than the user's own logs `desktop.input sent=button desktop=<name> visit=<n> n=<presses on this visit>` for each mouse button press, and `desktop.input sent=key desktop=<name> visit=<n>` for keys, at most one line a second; neither says which button or key.

Install, check, and remove it from an elevated PowerShell:

```powershell
.\tools\host-service-dev.ps1 -Install -Exe .\build\Release\JerisLinkHost.exe   # optional: -HostOptions '--fps','60'
.\tools\host-service-dev.ps1 -Status
.\tools\host-service-dev.ps1 -Uninstall
```

`-Install` copies the exe to `%ProgramFiles%\JerisLinkHostDev` (owned by Administrators; only SYSTEM and Administrators may write) and registers `"<folder>\JerisLinkHost.exe" --service --log "<folder>\host.log" [host options]`, automatic start. The service writes `service.log` and the agent `host.log` in that folder. The password is still set with `--connection-settings`; until then the agent exits `78` and nothing listens.

The service refuses to start (service-specific exit code, `sc query JerisLinkHost` shows it; the reason goes to the Application event log):

| Code | Meaning |
| --- | --- |
| `1` | A host option after `--service` that the host refuses, or one that does not serve (`--probe`, `--audio-probe`, `--video-bench`, `--connection-settings`, `--snapshot`, `--seconds`, `--send-to`, `--agent`, …). |
| `2` | The exe, its folder, or a folder above it is a link, or someone other than SYSTEM, Administrators, or TrustedInstaller owns it or may change it. Nothing is written there. |
| `3` | Not running as LocalSystem. |
| `4` | The service's own setup failed (its log or the job object). |

### 3. Connect from the viewer

On the viewer PC, enter this Windows host's Tailscale IPv4 address and the connection password.

| Viewer build | Mouse moves | Cursor shape | Sound | File paste (`Ctrl+V`) | NACK & ABR |
| --- | --- | --- | --- | --- | --- |
| Matching dev build of `Jerislink.exe` (#90+) | Yes (UDP via `POINTER_SYNC`) | Yes | Yes | Yes (`Ctrl+V`) | Yes (fresh RTT ≥ 1 ms, pings with `--nack off`) |
| Dev build of `Jerislink.exe` (H2–H5, pre-#90) | Yes (UDP via `POINTER_SYNC`) | Yes | Yes | H5+ only | Yes (pre-#90 RTT caveats below) |
| 0.4.x / Microsoft Store 0.4.1 with default options | No (UDP moves dropped; host logs `mrm1.legacy_off`) | No | Yes | No | Yes (pre-#90 RTT caveats below) |
| 0.4.x with `--source-ip <host-ip> --mouse-move-transport tcp` | Yes (TCP) | No | No (no MRM1 socket) | No | No (no MRM1 socket) |

> Note: Pair the Windows host with a matching dev build of the viewer (H5+ for Windows-host `Ctrl+V` file paste; #90+ for reliable ABR RTT reporting on sub-0.5 ms links, stale-echo handling, and ABR-without-NACK pings). Viewer CLI options, defaults, exit codes, and ports did not change in #90. If using an older 0.4.x viewer, always pass `--mouse-move-transport tcp`.

### 4. Optional local diagnostics (no elevation or password required)

```bat
build\Release\JerisLinkHost.exe --probe
build\Release\JerisLinkHost.exe --video-bench 5
build\Release\JerisLinkHost.exe --audio-probe 5
```

- `--probe` lists DXGI outputs, captures one frame, encodes 10 H.264 frames, and exits.
- `--video-bench N` times the serial and threaded video pipelines locally for `N` seconds each without network I/O.
- `--audio-probe N` loops WASAPI capture through Opus and MRA1 v2 over `127.0.0.1` into the viewer's jitter buffer/decoder for `N` seconds.

## Command-line reference

### Streaming and general options

| Option | Value | Default | Description |
| --- | --- | --- | --- |
| `--bind` | `<tailnet-ipv4>` | In `tailnet` mode: registry `BindIP`, else lowest `100.64.0.0/10` IPv4; in `loopback` mode: `127.0.0.1` (`BindIP` ignored) | Explicit local Tailscale IPv4 address to listen on (forces `tailnet` mode, overriding registry `ListenMode` and `BindIP`). Must be in `100.64.0.0/10` (exit `64` otherwise) and active on this PC; if not up yet, the host waits every 2 seconds without falling back to another tailnet address. |
| `--fps` | `1`–`240` | `30` | Target capture/encode frame rate and GOP length (in frames). |
| `--bitrate` | `4`–`100` | `25` | Initial H.264 target bitrate and ABR ceiling in Mbit/s. A viewer's `VIDEO_CONFIG` can override it (`4`–`100`; `0` = `25` Mbit/s). When audio is enabled, the video encoder receives the active bitrate minus the 170 kbit/s Opus reserve (never below half). |
| `--max-size` | `<W>x<H>` (`W >= 16`, `H >= 16`) | `1920x1080` | Maximum encoded width and height (even dimensions, aspect ratio preserved; larger sources are point-sampled down on the CPU). |
| `--capture` | `auto` \| `dda` \| `gdi` | `auto` | Screen capture backend: `auto` tries DXGI Desktop Duplication and falls back to GDI; `dda` requires DXGI Desktop Duplication; `gdi` forces GDI BitBlt. |
| `--capture-output` | `0`–`63` \| `\\.\DISPLAYn` \| `DISPLAYn` | First DXGI output | Output to capture with Desktop Duplication (case-insensitive for device names). Allowed **only** with `--capture dda` (exit `64` otherwise). |
| `--gdi-captureblt` | `on` \| `off` | `on` | For GDI capture only: `on` uses `SRCCOPY \| CAPTUREBLT` (includes layered windows); `off` uses plain `SRCCOPY`. Also accepted by `--probe` and `--video-bench`. |
| `--no-audio` | *(flag)* | Audio enabled (`on_request`) | Disables WASAPI loopback audio; omits audio flag `0x80` from `VIDEO_CONFIG` ACK, removes the 170 kbit/s Opus bitrate reserve, and ignores MRM1 `0x45` requests. Cannot be combined with `--audio-probe`. |
| `--nack` | `on` \| `off` | `on` | Enables/disables MRM1 `0x41` NACK packet retransmission (`VIDEO_CONFIG` ACK flag `0x20`). Invalid values exit `64`. |
| `--abr` | `on` \| `off` | `on` | Enables/disables ABR bitrate adaptation from MRM1 `0x42` receiver reports (`VIDEO_CONFIG` ACK flag `0x40`). Invalid values exit `64`. |
| `--keep-display` | `on` \| `off` | `on` | `on` holds `ES_DISPLAY_REQUIRED` (`SetThreadExecutionState`) while a viewer session streams, so Windows does not turn the display off for idle time under the stream, and gives it back when no session is left (`display.keep held` / `released`); `off` never asks. Invalid values exit `64`. |
| `--test-drop-pct` | `> 0` to `50` (percent) | `0` (off) | **Test only:** drops each outgoing MR02 video packet (originals and resends) with the given probability right before sending (no queueing/delay; audio, MRM1, and control untouched; logs `test.link ... TEST ONLY`). Values outside `(0, 50]` exit `64`. |
| `--test-link-mbps` | `1`–`1000` (Mbit/s) | `0` (off) | **Test only:** drops outgoing MR02 video packets (originals and resends) exceeding an `M` Mbit/s token-bucket policer (`100 ms` burst, minimum `64 KiB`) right before sending (no queueing/delay; audio, MRM1, and control untouched; logs `test.link ... TEST ONLY`). Parsed with `atoi`; exits `64` if the value is missing or if the parsed integer is outside `1..1000` (trailing characters are ignored, e.g. `1000.9` is accepted as `1000`). |
| `--log` | `<path>` | Registry `LogPath`, else stdout only | Appends timestamped log lines to `<path>` in addition to stdout. |
| `--seconds` | `<N>` | `0` (run until stopped) | Stops the streaming host automatically once `N` seconds have elapsed since process start (`N > 0`). Checked only inside the streaming loop after the listen address is up and bound; it does not time out the bind-address wait. |
| `--snapshot` | `<file.bmp>` | *(disabled)* | Saves a captured BGRA frame as a 32-bit BMP (immediately during `--probe`, or after 10 seconds of active streaming in host mode). |

### Standalone modes (mutually exclusive)

Only one of `--connection-settings`, `--probe`, `--video-bench`, or `--audio-probe` may be specified per run (combining them exits `64`). The Explorer `Send to` commands are also standalone and must be passed as the first argument (`argv[1]`).

| Option | Value | Default | Description |
| --- | --- | --- | --- |
| `--connection-settings` | *(flag)* | Off | Opens the connection settings window (re-launches elevated via UAC if needed). |
| `--probe` | *(flag)* | Off | Lists DXGI outputs (`probe.outputs` unless `--capture gdi`), captures one frame, encodes 10 frames, and exits. Needs no elevation or password. |
| `--video-bench` | `1`–`120` (seconds) | `0` (off) | Benchmarks the serial and threaded capture/convert/encode/pacing loops locally for `N` seconds each (no network). Needs no elevation or password. |
| `--audio-probe` | `1`–`600` (seconds) | `0` (off) | Tests WASAPI loopback -> Opus -> MRA1 v2 over `127.0.0.1` -> viewer jitter buffer/decoder for `N` seconds. Needs no elevation or password. Cannot be combined with `--no-audio`. |
| `--audio-probe-keepalive-fault` | `<FROM>-<TO>` (`0 <= FROM < TO <= N`) | Disabled (`-1`) | Test-only switch for `--audio-probe N`: simulates a broken silent keepalive stream from second `FROM` to `TO` and verifies gap-fill continuity and recovery. |
| `--autostart` | `on`, `off` or `status` (`argv[1]`) | — | The `JerisLinkHost` service's start type: `on` automatic, `off` manual (neither starts nor stops it). Prints `autostart on`, `off`, `disabled` or `no_service`. `on` and `off` need elevation; `status` does not. |
| `--install-send-to` | *(flag, `argv[1]`)* | — | Creates `JerisLink.lnk` in the current user's Explorer `Send to` folder pointing to this executable with `--send-to`. Run once as the normal user (not elevated). |
| `--send-to` | `<file1> [file2 ...]` (`argv[1]`) | — | Sends up to 1,000 plain files to the running host over its per-user, per-session named pipe so the host pushes them to the connected viewer. Not elevated. Set `JERISLINK_SENDTO_QUIET=1` to suppress error dialogs. |
| `--send-to-too-many` | *(flag, `argv[1]`)* | — | Internal overflow handler used when too many items are passed to `Send to`; displays the "too many items" dialog and exits. |

Removed H1 flags: `--dev-no-password` and `--allow` were removed in H3 and always exit with code `64`.

### Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Success (normal stop, probe/bench/install passed, or `--connection-settings` launched elevated child). |
| `1` | Initialization failure (COM / Media Foundation), `--audio-probe` failed validation, `--install-send-to` failed, or `--autostart` could not set or read the start type (no `JerisLinkHost` service, or the service manager refused). |
| `2` | Failed to bind network sockets (host mode), or capture open/acquire failed (`--probe` / `--video-bench`). |
| `3` | Encoder failed (`--probe` / `--video-bench`), or `--audio-probe` could not initialize audio/sockets/Opus. |
| `4` | `--video-bench` produced no frame within 10 seconds. |
| `21`–`29` | `--send-to` / `--send-to-too-many` did not start a push (`20 + Reply` code, e.g. not connected, busy, too many items, bad request, not trusted, failed). |
| `64` | Invalid, missing, removed, or conflicting command-line arguments; `--service` not started by the service control manager; `--agent` not run as SYSTEM (only the service starts it). |
| `77` | Not elevated (host mode requires Administrator; `--connection-settings` UAC prompt refused; `--autostart on` or `off`). |
| `78` | No connection password set, or invalid `ListenMode` / `BindIP` registry configuration. |

## Choosing a capture mode

- **`--capture auto` (default):** Opens DXGI Desktop Duplication (DDA) on the first DXGI output. If DDA cannot open (for example, unsupported graphics driver, staging texture failure, or unsupported pixel format), it falls back to GDI BitBlt on the primary screen. A rotated display (portrait, or a tablet turned) stays on DDA: the host reads the rotation itself and sends the picture the right way up, and when the rotation changes during a session it follows within about a second without the viewer reconnecting (the stream changes size). Once DDA has opened, a DDA reopen that fails (as it can for a moment right after a mode change) is retried on DDA five times over about 3 seconds before `auto` uses GDI; while on GDI the host tries DDA again after 2, 4, 8, 16 and then every 32 seconds and goes back to it as soon as it opens. During one viewer's stream the host keeps to the monitor DDA first opened (its adapter LUID, GDI device name and the display targets Windows listed for it, with the monitor's device path when Windows names it): a reopen after a rotation takes that monitor wherever DXGI now lists it, the GDI fallback captures that monitor at its place on the desktop (not the primary screen), and while it is not listed the host logs `dda.no_output ... pinned=...` or `gdi.no_output pinned=...` and keeps waiting for it instead of streaming another monitor. If Windows listed no display target for that output when the stream started (the display paths could not be read, or none came from it), or listed one without a monitor device path (that names only the connector, which another monitor could be plugged into), the host cannot tell later whether the same device name is still on that monitor: after a capture loss it logs `dda.output_unverified ...` and `gdi.output_unverified pinned=...` (with `target=unknown`, or `target_identity=none` on the target without a path) and sends no frames until the next stream (a new viewer session or a takeover). A virtual display (a Hyper-V-like VM's display, or one from a virtual display driver) is held to the same rule: after a rotation or a capture loss the host takes it back only if Windows reports the same identity for it again (the same device name, adapter and target, with the same monitor device path and EDID codes); if Windows gives its target no device path, it pauses until the next stream like any other output. A real rotation of a virtual display has not been verified yet; this reopen is covered by unit tests only. The next stream starts on the first output again.
- **`--capture dda`:** Requires DXGI Desktop Duplication and never falls back to GDI. DDA waits in `AcquireNextFrame` for desktop changes (up to one frame interval, capped at 100 ms) on a dedicated capture thread, using a non-blocking `Map(..., D3D11_MAP_FLAG_DO_NOT_WAIT)` poll so stopping or reopening does not hang.
  - **Selecting a specific monitor or virtual display (`--capture-output`):**
    1. Run `build\Release\JerisLinkHost.exe --probe` to see the available DXGI outputs in the `probe.outputs` log line (showing index `0..N`, device name `\\.\DISPLAYn`, adapter description, geometry, adapter LUID, and active monitor targets).
    2. Start the host with `--capture dda --capture-output <index>` (e.g. `1`) or `--capture dda --capture-output \\.\DISPLAY2` (or `DISPLAY2`).
    3. **Output pinning:** On the first open that finds the output displayed on exactly one identified monitor (a non-empty monitor device path from `QueryDisplayConfig`, plus EDID manufacturer/product IDs when valid), the host pins that output by adapter LUID, GDI device name, and monitor target identity until exit. If the output disappears, becomes cloned (`targets >= 2`), moves to another monitor, or lacks a monitor device path (`target_identity=none`), the host refuses to capture a different monitor and retries until the pinned output returns. Restart the host if you intentionally move to a different monitor or adapter.
    4. **Virtual displays (e.g. Parsec VDD):** The host neither creates nor manages virtual displays; plug one in beforehand. `--capture-output` will only accept it if Windows reports a monitor device path for its target.
- **`--capture gdi`:** Captures the primary screen via `BitBlt` on a dedicated capture thread, paced to `--fps`, handing only the newest frame to the encode thread (`capture_dropped` counts overwritten grabs). Use `--gdi-captureblt off` to omit `CAPTUREBLT` (skips layered/transparent windows, which can be faster on some drivers) if needed; use `--video-bench N` to compare `on` vs `off`.

If capture is lost (display mode change, desktop switch, output disconnected), the host reopens with exponential backoff: `100 ms` -> `200 ms` -> `400 ms` -> `800 ms` -> `1000 ms`, resetting to `100 ms` once a frame succeeds.

## Network quality (NACK and ABR)

Both features use the same wire protocol as the macOS host (no new message types, caps, or fields) and are enabled by default (`--nack on`, `--abr on`):

- **NACK packet retransmission (`--nack on|off`):**
  - Advertised via `VIDEO_CONFIG` ACK flag `0x20`. Each frame's MR02 packets are cached per session for up to 250 ms, 32 frames, and 4 MiB.
  - Incoming `MRM1 0x41` NACKs (up to 32 packet ranges; `(0, 0xFFFF)` requests the whole frame) are resent byte for byte with MR02 flag `0x04` (newly session-tagged) through the shared pacer (total bitrate rounded up to whole Mbit/s, multiplied by `4`, and clamped to `40`–`400 Mbit/s`), capped at a 20% per-100 ms sliding-window repair budget accounted when repairs are queued (on NACK arrival).
  - The pending repair queue holds at most 2,048 packets and 2 MiB, and repairs that wait longer than 250 ms are dropped at dequeue. Cache misses, over-budget NACKs, and full-queue NACKs trigger a keyframe (IDR) instead.
  - Blacklisted or pending-journal viewers receive no repairs: the guard is checked on NACK arrival and re-checked after pacing right before send, dropping any waiting repairs for that session (`nack.resend_refused`).
- **ABR bitrate adaptation (`--abr on|off`):**
  - Advertised via `VIDEO_CONFIG` ACK flag `0x40`. Driven by viewer `MRM1 0x42` receiver reports every 250 ms (`AbrHost` over `jl::AbrController`), with ceiling from `VIDEO_CONFIG` (or `--bitrate`) and floor `min(6 Mbit/s, ceiling)`. A new session, takeover, or ceiling change resets ABR to the ceiling.
  - Heavy loss (`> 10%` after NACK) or two consecutive NACK-budget misses halve the bitrate; moderate loss (`> 2%` after NACK), raw loss (`> 5%`), sustained rising delay, or two consecutive reports with a send-queue peak of at least `3` (`send_queue` in `jl::AbrController`; the Windows host currently reports `queueMax = 0` because frames send inline) step down by 20%. Stepping up (+5% of the ceiling, at most once per second) requires 3 seconds of accumulated qualifying clear reports.
  - Bitrate changes apply live to the open Media Foundation H.264 encoder (`CODECAPI_AVEncCommonMeanBitRate`, no IDR); if the encoder refuses the live change, the host reopens the encoder at the new rate and requests an IDR on the next frame. The video encoder receives the ABR bitrate minus 170 kbit/s for Opus audio (never below half; no reserve with `--no-audio`), while pacing and the NACK repair budget follow the total bitrate.
- **Slow-host (< 35 fps) RTT trend and viewer pairing (#90):**
  - Because the viewer's delay-slope estimator measures against its own `--fps` (default `60`, counting gaps up to `1.75×` = `29.2 ms`), hosts running below 35 fps (including the default `--fps 30`, `33.3 ms` gaps) use `RttTrend` over the viewer's echoed `rtt_ms` whenever the viewer's own slope is unmeasured. `RttTrend` first requires **at least 3 seconds of fresh RTT history** (within its 4-second window) before classifying RTT as `flat` (range ≤ 2 ms, which counts as clear), `rising` (`> 2 ms` over window min, which blocks climbing and steps down on steep rise), or `falling` (treated as unknown); `rtt_ms == 0`, no host ping echo in the last `2.5 s`, or `< 3 s` of history also report `unknown` (neither climbs nor steps down). Once reports qualify as clear, `AbrController` **separately** requires 3 seconds of accumulated clear reports before stepping up. At `35` fps or higher, the macOS host's rule applies unchanged.
  - A #90+ Windows viewer reports at least `1 ms` for fresh ping echoes (so sub-0.5 ms links no longer read as `0`/unknown), reports `0` once the newest echo is older than `2.5 s` (preventing blind climbs on stale RTT), and sends 1-second `MRM1 0x43` keep-alive pings whenever ABR reports are enabled—even if the host runs with `--nack off`. Viewer CLI options, defaults, exit codes, and ports are unchanged (viewer logs add `rtt_report_ms` and `rtt_report_stale` to `stats.5s`, and `rtt_report_stale` to the session summary).
- **Local loss/policer testing (`--test-drop-pct`, `--test-link-mbps`):** Off by default. Drops outgoing MR02 video packets right before sending so NACK repairs and ABR transitions can be observed in `stats.net`, `mrm1.nack`, `abr.change`, and `encoder.rate`. Restart the host without these flags for normal use.

## Sound and A/V sync

- **Capture and encoding:** Captures the Windows default output device using WASAPI shared-mode loopback, converts to 48 kHz stereo PCM, encodes as Opus (128 kbit/s VBR, 10 ms / 480-frame packets), and sends session-tagged MRA1 v2 UDP packets to the viewer's requested audio port.
- **On-demand streaming:** Unless `--no-audio` is set, the host advertises audio support (`0x80`) in the `VIDEO_CONFIG` ACK. Audio streams only while the active viewer refreshes MRM1 `0x45` (with Opus flag `0x02`) at least every 10 seconds, and stops immediately on viewer stop or session takeover.
- **Continuous stream across silence and device changes:**
  - A zero-amplitude silent render stream keeps the loopback mix clock active while nothing is playing. If Windows refuses or drops that keepalive stream, the host retries every 1 second and synthesizes gap-fill silence after 30 ms of stall (20 ms behind live) so the viewer receives a steady 10 ms packet stream without buffering restarts (gaps/overlaps beyond 200 ms trigger a clean stream restart).
  - Switching the default output device (Sound settings, plugging/unplugging a headset) reopens loopback automatically with the MRA1 restart flag.
  - If no output device exists, the host sends timed silence and checks for a new device (immediately on Windows notification, or every 2 seconds).
  - The host never changes Windows system volume, mutes devices, or opens devices in exclusive mode.
- **A/V sync (MR02 capture timestamps):** When a viewer opts in via `VIDEO_CONFIG` caps `0x10`, the host stamps newly captured video frames with flag `0x08` and an 8-byte big-endian QPC microsecond timestamp on the same clock as MRA1 audio (`LastPresentTime` for DDA; BitBlt midpoint for GDI). Stamped packets are capped at 1,200 bytes on the wire including the 8-byte session tag. Static screen refreshes are sent unstamped. On the viewer, `av_sync` compares median video vs audio arrival skew every 2 seconds and delays audio only (0–150 ms, ±15 ms deadband) so input latency stays unaffected. Pass `--av-sync off` to `Jerislink.exe` to measure and log skew without adjusting delay.

## Clipboard and file transfer

The host handles the viewer's clipboard channel (`0x30`) and file channel (`0x50`) on the existing protocol with no new wire types. Logs record connection and session metadata (peer IP address, session open/close/refused states, close reasons, capabilities, transfer IDs, byte sizes, item/message counts, and status/error codes), never clipboard text or file names.

- **Text clipboard (both directions):** UTF-8 plain text up to 60 KiB (`CLIPBOARD_TEXT` `0x31`), with no line-ending conversion. Text already on the clipboard at connect time is not pushed, and text received from the viewer is not echoed back.
- **Viewer -> Host paste (`Ctrl+V`):**
  - With a matching H5+ dev viewer connected to a Windows host, copying files on the viewer PC and pressing plain `Ctrl+V` inside the viewer uploads the files (`kPaste`), stages them under `%LOCALAPPDATA%\JerisLinkHost\incoming\t<id>-<tick>\files`, places them on the Windows host clipboard as `CF_HDROP` (copy), and forwards `Ctrl+V` if ready within 3 seconds (otherwise the viewer chip prompts you to press `Ctrl+V` again).
  - Modified chords (`Ctrl+Shift+V`, `Ctrl+Alt+V`, `Ctrl+Win+V`), `Win+V`, `Shift+Insert`, and right-click Paste are never held by the viewer.
  - The latest paste folder is kept until the next paste; stale staging folders recorded in the host's signed ledger older than 24 hours are swept on the next staging run.
- **Viewer -> Host send (drag-and-drop or viewer Send to):**
  - Files stage in `Downloads\JerisLink\.jlstaging` (hidden) and move into `Downloads\JerisLink`, renaming clashes as `name (2).ext`.
  - After landing, the host asks the desktop Explorer (`ShellWindows`) to open the folder (and `REVEAL` reopens it) only if the desktop shell process runs as the host's user in the same session and is **not elevated**. On accounts where Explorer runs elevated (such as the built-in Administrator), opening/reveal is skipped (`reason=shell_elevated`) and files remain in `Downloads\JerisLink`.
- **Host -> Viewer copy (Explorer `Ctrl+C`):**
  - Copying files in Explorer announces metadata (`OFFER` + `ENTRY`); file bytes are read only when the viewer pastes, verified per file with SHA-256 and checked to ensure volume, file ID, and size still match. Symlinks and junctions are skipped.
- **Host -> Viewer `Send to` (Explorer):**
  1. Run `build\Release\JerisLinkHost.exe --install-send-to` once as the normal user (not elevated). This adds `JerisLink` to Explorer's `Send to` menu (`%APPDATA%\Microsoft\Windows\SendTo\JerisLink.lnk`).
  2. Select up to 1,000 plain files in Explorer (folders and links are refused), right-click -> **Send to > JerisLink** (on Windows 11: **Show more options** first).
  3. Explorer runs `JerisLinkHost.exe --send-to <files>` (unelevated), which contacts the running host over `\\.\pipe\JerisLinkHost.SendTo.<user SID>.<session>` and pushes the files to the newest live viewer supporting `push_service`.
- **File security boundary:** Every host file action runs under an unelevated impersonation token (`SelfContext`: admin groups deny-only, Medium integrity, only `SeChangeNotifyPrivilege`). Paths are walked relative to open handles with `FILE_OPEN_REPARSE_POINT` (refusing junctions, symlinks, mount points, and OneDrive placeholder reparse points), checked against the viewer's path-safety rules (no `..`, no `:`, no reserved device names), never overwrite existing files, and the host attempts to write Mark of the Web (`Zone.Identifier`, `ZoneId=3`); if writing the zone stream fails, the host logs `file.motw=failed` (once per transfer) and still lands the file.

## Ports and registry

### Network ports (same as macOS host)

| Port | Protocol | Purpose |
| --- | --- | --- |
| `38400` | TCP (bind address) | MRC1 control, authentication (`AUTH`), ping, `VIDEO_CONFIG`, `HOST_INFO`, input, clipboard (`0x30`), file transfer (`0x50`) |
| `38412` | UDP (bind address) | MRM1 keyframe requests (`0x40`), NACK (`0x41`), ABR receiver reports (`0x42`), ping (`0x43`), pointer moves (`0x24`), audio requests (`0x45`); cursor shape (`0x31`) and pong (`0x44`) back (all session-tagged) |
| `38402` | UDP (to session viewer) | MR02 H.264 video packets (session-tagged) |
| Viewer's port (from MRM1 `0x45`) | UDP (to session viewer) | MRA1 v2 Opus audio packets (session-tagged) |

### Registry keys (`HKLM\SOFTWARE\Jeris\JerisLinkHost`, 64-bit view)

Readable by Users; writable only by Administrators and SYSTEM (`Secret` subkey is readable/writable only by Administrators and SYSTEM).

| Value | Type | Meaning |
| --- | --- | --- |
| `ListenMode` | `REG_SZ` | `tailnet` (default) or `loopback` (local tests only; no UI field) |
| `BindIP` | `REG_SZ` | Explicit tailnet IPv4 to bind in `tailnet` mode (must be active on this PC); absent/empty uses the lowest tailnet IPv4; ignored when `ListenMode` is `loopback` |
| `AllowedIPs` | `REG_MULTI_SZ` | Whitelist of tailnet IPv4 addresses; empty allows any address to try the password |
| `BlockedIPs` | `REG_MULTI_SZ` | Blacklist (`ip<TAB>unix_seconds<TAB>reason`) |
| `PasswordSet` | `REG_DWORD` | `1` once a password is set (`Secret\Key` is authoritative) |
| `Theme` | `REG_SZ` | `green` (default) or `blue` for `--connection-settings` |
| `LogPath` | `REG_SZ` | Default log file path when `--log` is omitted |
| `SecureDesktop` | `REG_SZ` | Service agent only (H7b): `follow` (default when absent) shows and drives UAC prompts, the lock screen and the sign-in screen; `pause` keeps the H7a gate. Anything else, or an unreadable value, means `pause`. Read when the agent starts |
| `Setup\SasSet`, `Setup\SasBefore`, `Setup\SasBeforeAbsent` | `REG_DWORD` | Installer only (H8): the `SoftwareSASGeneration` value it set, and the value it found before it set it (`SasBeforeAbsent` `1` when there was none): from the first install, and again from an upgrade when the value was changed since. Uninstall puts that back. The `Setup` subkey is removed when there is nothing to put back |
| `Secret\Key` | `REG_BINARY` | DPAPI-protected password key, salt, iteration count, and host ID |

## Known limitations

- **H.264 software encoding only (no HEVC, no hardware encoder):** Media Foundation's software H.264 encoder (`CLSID_CMSH264EncoderMFT`) is used and capped at `--max-size` (default `1920x1080`). Viewer requests for HEVC fall back to H.264 (`VIDEO_CONFIG` ACK flag `0x04`).
- **ABR and RTT-trend limits (H6):** ABR adjusts bitrate only (it does not lower frame rate or enforce an IDR size cap). Below 35 fps (including default `--fps 30`), when the viewer's own delay slope is unmeasured, `RttTrend` relies on 1/8-smoothed ping RTT: congestion step-down reacts slower than at 60 fps, climbing back waits first for the smoothed RTT to settle and build at least 3 s of flat history (range ≤ 2 ms within `RttTrend`'s 4 s window; tens of seconds after a queue drains) and then separately for 3 s of accumulated qualifying clear reports in `AbrController` before stepping up, and paths whose smoothed RTT jitters by more than 2 ms over 4 s do not climb back. On real lossy, narrow, or DERP-relayed networks, H6 and viewer #90 have not yet been field-tested end to end (verified by unit tests, simulated-link loopbacks, and synthetic-loss host runs).
- **Observed DDA capture artifact:** Horizontal black banding has been observed during DDA capture in certain environments.
- **Secure desktop (H7b) only through the service:** UAC prompts, the lock screen and the sign-in screen are shown and driven only by the service's SYSTEM agent (section 2a); a host started by hand runs as the user and cannot open them. `Ctrl+Alt+Del` and `Win+L` (ignored by `SendInput`) cannot be sent from the viewer, the cursor shape may not update on those screens, and the sign-in screen right after a restart has not been hand-tested yet. Clipboard, sound, capture, input, and Explorer reveal from the SYSTEM agent have not yet been hand-tested at length on a real console session.
- **UAC split-admin account not yet field-tested end to end:** `JerisLinkHostFileTest` checks `SelfContext` against whichever token branch matches the executing account's actual elevation type (`linked` only when `TokenElevationType` is `full`, otherwise `filtered`), so which branch automated runs cover depends on the runner account's elevation type, and full manual testing on a UAC split-admin account has not been completed yet. On accounts where Explorer runs elevated (such as the built-in Administrator), automatic Explorer folder opening and `REVEAL` after a file send are skipped (`reason=shell_elevated`).
- **Unsigned development builds:** `JerisLinkHost.exe` and its setup are not code-signed yet (SmartScreen warns). The installer (H8) is tested from zero on a CI runner (install, autostart off and on, upgrade, uninstall, refused folders (`CREATOR GROUP` included), a setup whose built-in SHA-256 does not match, the policy put back, links among its files (its uninstall log too) and in user profiles, an earlier uninstall log someone else may change or owns, a second install in another folder (its uninstaller and its `UninstallString` missing too), a failing uninstall stopped and run again, a Send to shortcut that cannot be deleted, an uninstaller other than `unins000.exe`, an Apps entry that cannot be set (Setup stops and rolls back), a `host-setup.ps1` someone else may change, a run folder swapped for a junction before it is checked, a new install before the restart that deletes the old helper, `build-setup.ps1 -BaseName ..`, build folders that are junctions, a run folder another program holds open so it cannot be deleted, an upgrade that rolls back (the install before put back), an earlier file someone else could change (not put back), a put-back that fails (the run folder kept and the logged command run again), a setup that stops after writing the helper (it is deleted)); a from-zero install on a real Windows 10 or 11 PC, and the service coming up after a restart, have not been verified yet. The setup sets the software Secure Attention Sequence policy, but nothing in the host sends Ctrl+Alt+Del yet.
- **Capture and input edge cases:**
  - Rotated displays (portrait, or a tablet turned) are captured with DDA, and each frame is turned on the CPU before encoding: about 2–4 ms per frame at 1920x1200 and 11–21 ms at 3840x2160 (90 or 270 degrees; the low figures on an x86-64 CI runner, the high ones on an ARM development machine), so at 4K the turn can take most of a 60 fps frame budget (16.7 ms). A rotation change mid-session freezes the picture until DDA reopens; the first reopen is tried after 100 ms. Real rotated panels have not been field-tested yet: the Hyper-V test VMs cannot rotate their display, so rotation is covered by unit tests only.
  - AltGr characters on European keyboard layouts are not supported (Right Alt arrives as Alt).
  - On the secure desktop (UAC prompts, the lock screen and the sign-in screen), digits and punctuation always type the character a US keyboard has on the key the viewer sends, with Shift as held. With a viewer keyboard layout other than US, those keys type that US character, which may not be what the viewer's keyboard shows on the key, and characters typed with AltGr or a dead key cannot be typed there. A password with such characters has to be typed at the machine itself, or from a viewer with a US layout.
  - The host does not send `NOTICE paste_busy` when a user presses `Ctrl+V` in Explorer while a file transfer is active.
  - `JerisLinkHost.exe --send-to` is a console executable, so invoking Explorer's `Send to > JerisLink` may briefly flash a console window.
  - Older 0.4.x viewers must be started with `--mouse-move-transport tcp` to move the pointer, which disables their MRM1 socket (no cursor shape updates, no audio, and no NACK/ABR).
