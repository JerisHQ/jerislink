# JerisLink Windows Host — H7a Service and Per-Session Agent Hand-Test Runbook

This runbook guides a tester through manually verifying **H7a** (PR `#102`, branch `feat/h7a-service-agent`, head `a8c4d55`) on a disposable Windows 10/11 x64 machine or VM. It is self-contained: you do not need to read the source code to run it.

## Scope: What H7a Does and Does Not Include

H7 is split into three phases. **Only H7a is in this build:**

- **In H7a (this build):**
  - `JerisLinkHost.exe --service [host options]` runs as a Windows service (`JerisLinkHost`, `LocalSystem`, Session `0`) and **never listens on the network**.
  - The service spawns and supervises one **agent** (`JerisLinkHost.exe --agent [host options]`, the host itself, running as `NT AUTHORITY\SYSTEM`) in the active console session on `WinSta0\Default`, created inside its own Windows Job Object (`KILL_ON_JOB_CLOSE`) so the agent ends whenever the service stops.
  - Normal-desktop gate (`agent.desktop_gate on`): capture hands out frames and viewer input reaches Windows only while the active input desktop is the user's own (`Default`). On UAC prompts, the lock screen, and the sign-in screen (`Winlogon`), capture pauses (viewer stays frozen on the last normal-desktop frame) and viewer input is dropped (`desktop.gate input_desktop=Winlogon capture=paused input=dropped` -> `desktop.gate input_desktop=Default capture=on input=on`).
  - Session following: on logon, logoff, user switch, or a remote session taking the console, the service terminates the old agent and immediately starts a new agent for the new console session/user. At the sign-in screen (no user logged on), the agent runs without a user context: file transfers are refused and Explorer `Send to` is disabled.
  - Restart policy: configuration/settings exits (`64` bad options, `77` not elevated, `78` no password or invalid listen settings) retry every **30 s** (logged once per exit code, then every 10 minutes). All other exits (crashes, killed process, bind failure `2`) back off exponentially: **1, 2, 4, 8, 16, 32, 60 s**, resetting back to **1 s** once an agent stays alive for at least **60 s**.
  - Install-time and startup guards: `host-service-dev.ps1 -Install` runs `JerisLinkHost.exe --check-service-path` on the copied executable before `New-Service`, refusing any path that anyone other than `SYSTEM`, `Administrators`, or `TrustedInstaller` may change (deleting the copy/folder and registering no service), and registers the `JerisLinkHost` Application event source. The service repeats the same checks at start: invalid/non-serving host options (service-specific exit code `1`), unsafe path changed after install (exit code `2`), not running as `LocalSystem` (exit code `3`), or service setup failure (exit code `4`), writing the reason to the Windows **Application** event log (provider `JerisLinkHost`, Event ID `1`).
  - Password required: there is no passwordless mode (`--dev-no-password` and `--allow` are removed and exit `64`). By default the host binds only a Tailscale IPv4 address (`100.64.0.0/10`), never `0.0.0.0`.
  - Per-session user context (`SessionContext`): file operations run under a restricted impersonation token of the user logged on to the console session (admin groups deny-only, Medium integrity), re-checked against the session's active logon ID on every use.
- **NOT in H7a (secure desktops are H7b/H7c; in H7a the desktop gate blocks them — verified as PASS/FAIL in Steps 3.4, 4.6, and 4.7):**
  - **H7b (not present):** secure desktop capture and input (UAC prompts, lock screen, and sign-in screen must **not** be shown or controllable remotely in H7a), secure-desktop toggle in settings, secure-desktop audit logging, pausing clipboard on secure desktop, `HOST_INFO` secure-desktop indicator (`cap 0x10`), and auto-lock on disconnect.
  - **H7c (not present):** `Ctrl+Alt+Del` (`SendSAS`) menu, remote Lock menu, and new wire capabilities.

## Placeholders Used in This Runbook

Replace placeholders with values for your disposable test environment:

| Placeholder | Meaning |
| --- | --- |
| `<test-host>` | Disposable Windows 10/11 x64 test machine or VM running the host service |
| `<viewer-machine>` | Separate machine running a matching dev build of the JerisLink viewer (`Jerislink.exe`) |
| `<test-admin>` | Non-built-in local Administrator account on `<test-host>` (UAC split-admin) |
| `<test-user>` | Standard (non-administrator) local account on `<test-host>` |
| `<tailnet-ip>` | `<test-host>`'s Tailscale IPv4 address (`100.64.0.0/10`) |
| `<test-password>` | Throwaway test password (`>= 10` characters, at least 1 uppercase `A-Z`, 1 lowercase `a-z`, and 1 symbol, e.g. `H7aTest!Pass1`) |

## Assumptions

- **CI artifact contents:** On head `a8c4d55`, the `windows-host` workflow artifact (`jerislink-windows-host-h5-unsigned`) packages both `JerisLinkHost.exe` and `host-service-dev.ps1` at the top of one zip (no separate script download). `JerisLinkHostAuthTest.exe` is still not included in the zip.
- **Interactive desktop for password setup:** Because `JerisLinkHostAuthTest.exe --ci-host-password` is CI-only and not in the artifact zip, this runbook assumes you have an interactive desktop (such as a VM console or RDP GUI, even with no physical screen) to run `JerisLinkHost.exe --connection-settings` in Step 3.2.
- **Console session control:** Steps 3.4, 3.5, 4.6, and 4.7 assume you can interact with the Windows console session (for example via a VM console) to sign out, switch users, dismiss UAC, and unlock the screen.
- **Section 4 grading:** Steps `4.1–4.5` (capture, input, clipboard, audio, file transfer, Explorer reveal, and `Send to` from the `SYSTEM` agent) have not been hand-tested yet and are marked **Observe and Record**. Steps `4.6` (UAC) and `4.7` (lock screen), together with sign-in screen gating in Step `3.4` (`PASS` / `FAIL` / `Not verified` if no live viewer is connected), are strict gate checks verifying the normal-desktop gate.

## Automation vs. Human-Required Steps

A shell-only automated tester (bot) cannot complete steps that require interactive GUI operations on `<test-host>` or a live viewer on a second machine.

| Steps | Runner | Why / What Is Needed |
| --- | --- | --- |
| `1.1–1.3`, `2.1–2.2`, `3.1`, `3.6`, `3.7` (`3.7a–3.7c`), `5.1`, `6.1–6.2` | **Bot-runnable** | Elevated PowerShell on `<test-host>` only (no interactive GUI or second machine required). |
| `3.2–3.5` | **Human required** | Needs `<test-host>`'s console GUI (VM console) and `<test-admin>` / `<test-user>` accounts: `--connection-settings` GUI to set the password (`3.2`, which `3.3` depends on) and console sign-out / sign-in / user switch (`3.4–3.5`). |
| `4.1–4.7` (all of Section 4) | **Human required** | Needs `<test-host>`'s console GUI (VM console), `<test-admin>` account, and a second Windows/macOS `<viewer-machine>` running the JerisLink viewer on the same tailnet (`4.1–4.5` interactive desktop checks; `4.6–4.7` UAC and lock-screen desktop-gate checks). |

---

## 1. Prerequisites, Build Unpacking, and Test Password Setup

### Step 1.1 — Verify Accounts, Console Session, and Clean Starting State

**Prerequisites on `<test-host>`:**

- Disposable Windows 10 or Windows 11 x64 machine or VM (unsigned dev build; SmartScreen or antivirus may warn).
- Local accounts: `<test-admin>` (non-built-in member of `Administrators`, with default UAC enabled so Explorer runs unelevated and UAC prompts on the secure desktop) and `<test-user>` (standard user in `Users`), besides the built-in `Administrator`.
- Signed in to the **console session** (hypervisor/VM console or local keyboard/screen) as `<test-admin>`.
  - *Why console matters:* The service tracks the active **console** session (`WTSGetActiveConsoleSessionId`), not RDP sessions. If you connect to `<test-host>` over RDP, `query user` will show your session on `rdp-tcp#...` rather than `console`, and console-session tests (sign-out, user switch, UAC, lock screen) will not behave the same way.
  - *If `<test-host>` has no physical screen:* Steps 1–3 and 6 work without a physical monitor. In Step 4, DXGI Desktop Duplication (DDA) may fail to open without an attached display and fall back to GDI under the default `--capture auto`; record what you observe.
- An **elevated PowerShell** (`Run as administrator`) open on `<test-host>` (Windows PowerShell 5.1 or PowerShell 7+).
- For Section 4 (viewer tests): Tailscale connected on both `<test-host>` and `<viewer-machine>`, and a matching dev build of `Jerislink.exe` (H5+ / `#90+`) on `<viewer-machine>`.

Run this in your elevated PowerShell on `<test-host>` to confirm prerequisites and clean state:

```powershell
# Confirm elevation
([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

# Confirm active console session and accounts
query user
Get-LocalUser | Select-Object Name, Enabled

# Confirm OS version/build
Get-CimInstance Win32_OperatingSystem | Select-Object Caption, Version, BuildNumber

# Confirm no existing JerisLinkHost service or saved password/config
Get-Service -Name JerisLinkHost -ErrorAction SilentlyContinue
Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost'

# Check Tailscale IPv4 (100.64.0.0/10) if available
Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -like '100.*' } | Select-Object InterfaceAlias, IPAddress
```

**What to look for:**
- Elevation check returns `True`.
- `query user` shows `<test-admin>` on `SESSIONNAME = console` with `STATE = Active` and `ID` > `0` (usually `1` or `2`).
- `Get-Service -Name JerisLinkHost` returns nothing.
- `Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost'` returns `False` (if `True`, remove it first so Step 3.1 starts with no password: `Remove-Item -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Recurse -Force`).

**PASS / FAIL:**
- **PASS:** Elevated is `True`, `<test-admin>` is active in a console session (`ID > 0`), `<test-user>` is enabled, no `JerisLinkHost` service exists, and `HKLM:\SOFTWARE\Jeris\JerisLinkHost` does not exist.
- **FAIL:** Any precondition above cannot be met (fix before proceeding).

---

### Step 1.2 — Download and Unpack the Build and Dev Script into a Protected Staging Folder

1. On GitHub, open the **`windows-host`** workflow run for PR `#102` head (`a8c4d55` on branch `feat/h7a-service-agent`) and download the CI artifact zip named **`jerislink-windows-host-h5-unsigned`** to your normal Downloads folder (e.g., `$env:USERPROFILE\Downloads\jerislink-windows-host-h5-unsigned.zip`).
   - On head `a8c4d55`, this single zip contains **both `JerisLinkHost.exe` and `host-service-dev.ps1`** at the top of the archive (no separate script download is needed). It still does **not** contain `JerisLinkHostAuthTest.exe`.
   - **Do not unpack directly under `C:\`** (folders created under `C:\` inherit `Authenticated Users` Modify, allowing a standard user to tamper with scripts or binaries run elevated). Stage inside a fresh folder under `%ProgramFiles%` (`$env:ProgramFiles\JerisLinkHostStage`) where only `SYSTEM`, `Administrators`, and `TrustedInstaller` can write, and verify the ACL before unpacking.

In elevated PowerShell, (a) create `$env:ProgramFiles\JerisLinkHostStage` fresh, (b) prove standard users have no write access before unpacking, and (c) copy the zip in, unpack, re-check the ACL on the staging folder and both extracted files, unblock them, and record the SHA-256 of `JerisLinkHost.exe` (`-Scope Process` allows running the dev script in this PowerShell window only and does not change persistent machine policy):

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$ZipDownload = Join-Path $env:USERPROFILE 'Downloads\jerislink-windows-host-h5-unsigned.zip'
$StageDir    = Join-Path $env:ProgramFiles 'JerisLinkHostStage'
$TestUser    = '<test-user>'   # replace with your standard user account name from Step 1.1
$TestUserSid = (Get-LocalUser -Name $TestUser -ErrorAction Stop).SID.Value

function Assert-SafeStagePath {
    param([Parameter(Mandatory)][string]$Path)

    $allowedOwners = @(
        'S-1-5-18',                                                      # SYSTEM
        'S-1-5-32-544',                                                  # Administrators
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464' # TrustedInstaller
    )
    $nonAdminSids = @(
        'S-1-5-32-545', # Users
        'S-1-5-11',     # Authenticated Users
        'S-1-1-0',      # Everyone
        'S-1-5-4',      # INTERACTIVE
        $TestUserSid    # <test-user>
    )
    # WriteData(0x2) | AppendData(0x4) | WriteEA(0x10) | DeleteChild(0x40) | WriteAttr(0x100) |
    # Delete(0x10000) | ChangePermissions(0x40000) | TakeOwnership(0x80000) |
    # GENERIC_ALL(0x10000000) | GENERIC_WRITE(0x40000000) (also matches Write, Modify, FullControl)
    $writeMask = 0x500D0156

    $acl = Get-Acl -LiteralPath $Path
    $ownerSid = $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value
    Write-Host "ACL check: $Path (Owner=$($acl.Owner) [$ownerSid])"

    $unsafe = $null
    if ($ownerSid -notin $allowedOwners) {
        $unsafe = "owner=$($acl.Owner) [$ownerSid]"
    }

    foreach ($ace in $acl.Access) {
        $sid = if ($ace.IdentityReference -is [System.Security.Principal.SecurityIdentifier]) {
            $ace.IdentityReference.Value
        } else {
            $ace.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value
        }
        $aceLine = "$($ace.AccessControlType) $($ace.IdentityReference) [$sid] $($ace.FileSystemRights) (Inherited=$($ace.IsInherited))"
        Write-Host "  ACE: $aceLine"

        if (-not $unsafe -and
            $ace.AccessControlType -eq [System.Security.AccessControl.AccessControlType]::Allow -and
            ($sid -in $nonAdminSids) -and
            (([int]$ace.FileSystemRights -band $writeMask) -ne 0)) {
            $unsafe = $aceLine
        }
    }

    if ($unsafe) {
        Write-Host "staging UNSAFE: $unsafe"
        throw "staging UNSAFE ($Path): $unsafe"
    }
    Write-Host "staging ok: $Path"
}

# (a) Create a fresh protected staging folder under %ProgramFiles%
if (Test-Path -LiteralPath $StageDir) {
    Remove-Item -LiteralPath $StageDir -Recurse -Force
}
New-Item -ItemType Directory -Path $StageDir | Out-Null

# (b) Verify standard users have no write access BEFORE copying or unpacking
Assert-SafeStagePath -Path $StageDir

# (c) Copy (do not Move, so %ProgramFiles% ACL is inherited), unpack, and verify extracted files
$StageZip    = Join-Path $StageDir 'jerislink-windows-host-h5-unsigned.zip'
$StageExe    = Join-Path $StageDir 'JerisLinkHost.exe'
$StageScript = Join-Path $StageDir 'host-service-dev.ps1'

Copy-Item -LiteralPath $ZipDownload -Destination $StageZip -Force
Expand-Archive -LiteralPath $StageZip -DestinationPath $StageDir -Force

Assert-SafeStagePath -Path $StageDir
Assert-SafeStagePath -Path $StageExe
Assert-SafeStagePath -Path $StageScript

Unblock-File -LiteralPath $StageExe -ErrorAction SilentlyContinue
Unblock-File -LiteralPath $StageScript -ErrorAction SilentlyContinue

Get-ChildItem -LiteralPath $StageDir | Select-Object Name, Length
Get-FileHash -LiteralPath $StageExe -Algorithm SHA256
```

**What to look for:**
- `Assert-SafeStagePath` prints each ACE and outputs `staging ok:` (with **no** `staging UNSAFE:` line and no thrown error) for `C:\Program Files\JerisLinkHostStage` before unpacking, and again for `C:\Program Files\JerisLinkHostStage`, `C:\Program Files\JerisLinkHostStage\JerisLinkHost.exe`, and `C:\Program Files\JerisLinkHostStage\host-service-dev.ps1` after unpacking.
- Both `JerisLinkHost.exe` and `host-service-dev.ps1` exist in `C:\Program Files\JerisLinkHostStage\` with non-zero sizes.
- Record the SHA-256 hash of `JerisLinkHost.exe` for Section 5.

**PASS / FAIL:**
- **PASS:** `Assert-SafeStagePath` reports `staging ok` on the staging folder before unpack and on the staging folder, `JerisLinkHost.exe`, and `host-service-dev.ps1` after unpack; both files exist in `C:\Program Files\JerisLinkHostStage\` and are unblocked.
- **FAIL:** Any `staging UNSAFE:` line or thrown error, or either file is missing or cannot be unpacked.

---

### Step 1.3 — How to Give the Host a Test Password (Read Now; Do Not Set Until Step 3.2)

**Do not set a password yet.** Step 3.1 verifies the no-password behaviour first; you will set the password in Step 3.2.

There are two ways a password can be set, and they are **not** interchangeable:

1. **Normal way for hand testing (GUI — use this in Step 3.2):**
   - Run `"$env:ProgramFiles\JerisLinkHostDev\JerisLinkHost.exe" --connection-settings` in an interactive desktop session (VM console or RDP GUI; works even without a physical monitor).
   - The window labels are in Traditional Chinese: **密碼** (Password), **白名單** (Whitelist), **黑名單** (Blacklist), **主題** (Theme).
   - Enter `<test-password>` twice (`>= 10` characters, at least one uppercase `A-Z`, one lowercase `a-z`, and one symbol) and save. There is **no** "clear password" button in the UI; Section 6 removes the test password by deleting the registry key.
2. **How CI does it (`JerisLinkHostAuthTest.exe --ci-host-password`) — TEST / CI ONLY:**
   - The `windows-host` CI workflow uses a separate test binary (`JerisLinkHostAuthTest.exe --ci-host-password set` with `$env:CI = 'true'` and `$env:JLH_CI_PASSWORD = '<password>'`, elevated, and `--ci-host-password clear` to delete `HKLM\SOFTWARE\Jeris\JerisLinkHost`).
   - **Plain warning — this tool is CI/test-only:**
     - It refuses to run unless `CI=true` is set in the environment and the shell is elevated (exits `2` otherwise).
     - It is **not included** in the `jerislink-windows-host-h5-unsigned` CI artifact zip (only available if you build `JerisLinkHostAuthTest` from source).
     - `--ci-host-password set` also writes `ListenMode = loopback` (`127.0.0.1` only) to `HKLM\SOFTWARE\Jeris\JerisLinkHost`. That prevents any remote `<viewer-machine>` from connecting over Tailscale unless you later remove `ListenMode` or change it back to `tailnet`.
   - *Note if `<test-host>` has no Tailscale during Steps 3.2–3.6:* After setting the password with `--connection-settings`, if no `100.64.0.0/10` address is up yet, the agent will log `net.waiting` every 2 s and will not open port `38400`. To run Steps 3.2–3.6 locally without Tailscale, you may temporarily set `ListenMode` to `loopback` (shown in Step 3.2) and remove it before Section 4.

**PASS / FAIL:**
- **PASS:** You confirmed no password is set yet (`Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost'` is `False`) and know which password method you will use in Step 3.2.
- **FAIL:** N/A (informational gate; ensure registry key is absent before Step 2.1).

---

## 2. Install the Service and Verify Service / Agent Identity

### Step 2.1 — Install and Start the Service with the Dev Script

Run the dev install script from your elevated PowerShell (in-process via `&`, so array parameters such as `-HostOptions` bind properly):

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Install -Exe "$env:ProgramFiles\JerisLinkHostStage\JerisLinkHost.exe"
```

Then check status with the script:

```powershell
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Status
```

**What to look for:**
- `-Install` prints:
  - `service path ok: C:\Program Files\JerisLinkHostDev\JerisLinkHost.exe`
  - `installed JerisLinkHost: "C:\Program Files\JerisLinkHostDev\JerisLinkHost.exe" --service --log "C:\Program Files\JerisLinkHostDev\host.log"`
  - `started JerisLinkHost; logs: C:\Program Files\JerisLinkHostDev\service.log, C:\Program Files\JerisLinkHostDev\host.log`
  - *(It also registers the Application event source `HKLM:\SYSTEM\CurrentControlSet\Services\EventLog\Application\JerisLinkHost`.)*
- `-Status` shows:
  - `Name : JerisLinkHost`
  - `State : Running`
  - `StartMode : Auto`
  - `StartName : LocalSystem`
  - `ExitCode : 0`
  - `ServiceSpecificExitCode : 0`
  - `PathName : "C:\Program Files\JerisLinkHostDev\JerisLinkHost.exe" --service --log "C:\Program Files\JerisLinkHostDev\host.log"`
- Both `C:\Program Files\JerisLinkHostDev\service.log` and `C:\Program Files\JerisLinkHostDev\host.log` exist.
- *(Diagnostic note: if `-Install` fails to start the service, or whenever `-Status` sees `State` is not `Running`, the script now automatically prints the service exit codes and recent `System` (`Service Control Manager`) and `Application` (`JerisLinkHost`) event log lines.)*

**PASS / FAIL:**
- **PASS:** `-Install` succeeds with exit code `0`, `-Status` reports `State : Running`, `StartName : LocalSystem`, `StartMode : Auto`, and both `service.log` and `host.log` are created under `%ProgramFiles%\JerisLinkHostDev`.
- **FAIL:** Install fails, service is not `Running`, `StartName` is not `LocalSystem`, or logs are missing.

---

### Step 2.2 — Confirm Service Session/Owner, Folder ACL, and Initial Agent Identity

> **Timing note:** Because no password is set yet, the first agent exits `78` within roughly one second after logging `agent.identity`. Here you verify the live **service** process (Session `0`, `LocalSystem`), the locked-down folder ACL, and the agent's logged identity (`agent.started` + `agent.identity`). In **Step 3.2**, once a password is set and the agent stays running, you will also confirm the live agent's `Win32_Process` owner, `SessionId`, and `ParentProcessId`.

Run in elevated PowerShell:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$svcProc = Get-CimInstance Win32_Process -Filter "ProcessId=$($svc.ProcessId)"
$svcOwner = Invoke-CimMethod -InputObject $svcProc -MethodName GetOwner

[pscustomobject]@{
    ServiceState   = $svc.State
    ServiceAccount = $svc.StartName
    ServicePid     = $svc.ProcessId
    ServiceOwner   = "$($svcOwner.Domain)\$($svcOwner.User)"
    ServiceSession = $svcProc.SessionId
} | Format-List

# Confirm folder and executable ACLs (owned by Administrators; only SYSTEM & Administrators may write;
# JerisLinkHost.exe inherits ACEs cleanly so Users can still read/run it)
icacls.exe $dir
icacls.exe (Join-Path $dir 'JerisLinkHost.exe')

# Inspect service.log and host.log for agent launch and identity
Write-Host '=== service.log ==='
Get-Content -LiteralPath (Join-Path $dir 'service.log')
Write-Host '=== host.log ==='
Get-Content -LiteralPath (Join-Path $dir 'host.log')
```

**What to look for:**
- Service process: `ServiceState = Running`, `ServiceAccount = LocalSystem`, `ServiceOwner = NT AUTHORITY\SYSTEM`, `ServiceSession = 0`.
- `icacls` on `$dir` shows only `NT AUTHORITY\SYSTEM:(OI)(CI)(F)`, `BUILTIN\Administrators:(OI)(CI)(F)`, and `BUILTIN\Users:(OI)(CI)(RX)` (no write access for `Users` or `Everyone`).
- `icacls` on `JerisLinkHost.exe` shows inherited file grants only — `NT AUTHORITY\SYSTEM:(I)(F)`, `BUILTIN\Administrators:(I)(F)`, and `BUILTIN\Users:(I)(RX)` (no explicit `(OI)(CI)` entries on the file, so non-elevated users can still read and run it).
- `service.log` contains:
  - `service.start exe=C:\Program Files\JerisLinkHostDev\JerisLinkHost.exe options=--log C:\Program Files\JerisLinkHostDev\host.log`
  - `agent.started pid=<AGENT_PID> session=<S> logon=user` (where `<S>` matches `<test-admin>`'s console session ID from `query user`, `> 0`)
- `host.log` contains:
  - `agent.identity user=S-1-5-18 session=<S> console=<S> winsta=WinSta0 desktop=Default`
    - `user=S-1-5-18` is `LocalSystem`.
    - `session=<S>` equals `console=<S>` and is **not** `0`.
    - `winsta=WinSta0 desktop=Default`.
  - `agent.desktop_gate on`

**PASS / FAIL:**
- **PASS:** Service runs as `NT AUTHORITY\SYSTEM` in Session `0`; `$dir` has `(OI)(CI)` grants and `JerisLinkHost.exe` has inherited `(I)` grants for `SYSTEM`/`Administrators` (`F`) and `Users` (`RX`) only; `service.log` shows `agent.started` in the console session (`session > 0`, `logon=user`); `host.log` shows `agent.identity user=S-1-5-18 session=<S> console=<S> winsta=WinSta0 desktop=Default` with matching `<S>`.
- **FAIL:** Service is not in Session `0` or not `SYSTEM`, folder/file ACL grants write access to `Users`/`Everyone` or leaves explicit `(OI)(CI)` entries on `JerisLinkHost.exe`, `agent.identity` is missing, `user` is not `S-1-5-18`, `session` does not match `console` or equals `0`, or `winsta`/`desktop` is not `WinSta0`/`Default`.

---

## 3. Core H7a Service and Agent Behaviours

### Step 3.1 — No Password: Settings Exit (`78`), 30 s Retry Interval, Nothing Listens

With no password still configured, verify the first exit, wait ~35 seconds, and check the retry:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'

# Confirm nothing listens on control TCP 38400 or MRM1 UDP 38412
Write-Host 'TCP 38400:'
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue
Write-Host 'UDP 38412:'
Get-NetUDPEndpoint -LocalPort 38412 -ErrorAction SilentlyContinue

Write-Host '--- First check: service.log ---'
Get-Content -LiteralPath (Join-Path $dir 'service.log') | Select-String 'agent\.started|agent\.exit'
Write-Host '--- First check: host.log (auth.no_password) ---'
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-String 'auth\.no_password'

Write-Host 'Waiting 35 seconds to observe the 30 s retry...'
Start-Sleep -Seconds 35

Write-Host '--- After 35 s: service.log ---'
Get-Content -LiteralPath (Join-Path $dir 'service.log') | Select-String 'agent\.started|agent\.exit'
Write-Host '--- After 35 s: host.log (auth.no_password) ---'
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-String 'auth\.no_password'

# Confirm still nothing listening
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue
Get-NetUDPEndpoint -LocalPort 38412 -ErrorAction SilentlyContinue
```

**What to look for:**
- Neither TCP `38400` nor UDP `38412` is listening at any point.
- In `service.log`:
  - First failure logs: `agent.exit pid=<P1> code=78 kind=config ran_ms=<N> next_ms=30000`
  - Roughly **30 seconds** after that `agent.exit` timestamp, a second `agent.started pid=<P2> session=<S> logon=user` appears with a new PID (`<P2> != <P1>`).
  - **Expected log throttling:** A second `agent.exit ... code=78` line does **not** appear in `service.log` right away (same settings exit code is logged once, then suppressed for 10 minutes / `600000` ms).
- In `host.log`:
  - `auth.no_password: set one with JerisLinkHost --connection-settings; nothing listens` appears once per agent start (at least 2 lines after 35 s).

**PASS / FAIL:**
- **PASS:** First exit logs `code=78 kind=config ... next_ms=30000`; a new `agent.started` appears ~30 s later with a new PID; `host.log` shows `auth.no_password`; nothing listens on TCP `38400` or UDP `38412`; service remains `Running`.
- **FAIL:** Any listener opens on `38400`/`38412`, exit code is not `78`, `kind` is not `config`, `next_ms` is not `30000`, or the retry interval is significantly different from 30 s.

---

### Step 3.2 — With a Password: Agent Starts, Stays Running, and Listens [Human Required]

> **Human required:** Needs `<test-host>`'s interactive GUI (VM console) to set the password in `--connection-settings`.

1. Set a test password using the connection settings window:

```powershell
& "$env:ProgramFiles\JerisLinkHostDev\JerisLinkHost.exe" --connection-settings
```

In the window, type `<test-password>` in both password fields (**密碼**) and save, then close the window.

2. *(Only if `<test-host>` does **not** have an active Tailscale `100.64.0.0/10` IPv4 right now)* — temporarily set `ListenMode` to `loopback` so the agent binds `127.0.0.1` instead of waiting in `net.waiting`. Because `ListenMode` is read at agent startup, if `host.log` already shows `net.waiting`, restart the service once after setting it:

```powershell
# OPTIONAL — ONLY if Tailscale is not connected during Section 3:
Set-ItemProperty -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Name 'ListenMode' -Value 'loopback' -Type String
# If host.log already logged net.waiting before you ran the line above:
# Restart-Service -Name JerisLinkHost
```

3. Wait up to **35 seconds** for the service's 30 s retry timer to spawn a new agent (do **not** restart the service manually — waiting verifies the 30 s retry picks up the new password automatically), then verify the live agent process, parent PID, session, logs, and sockets:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svcLog = Join-Path $dir 'service.log'
$hostLog = Join-Path $dir 'host.log'

# Wait up to 40 s for a listening TCP 38400 socket
$deadline = (Get-Date).AddSeconds(40)
$listener = $null
while ((Get-Date) -lt $deadline) {
    $listener = Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($listener) { break }
    Start-Sleep -Seconds 1
}

$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$agents = @(Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.ProcessId -ne $svc.ProcessId })

Write-Host "Service PID: $($svc.ProcessId) (State=$($svc.State))"
Write-Host "Agent count: $($agents.Count)"
foreach ($p in $agents) {
    $o = Invoke-CimMethod -InputObject $p -MethodName GetOwner
    [pscustomobject]@{
        Pid             = $p.ProcessId
        ParentProcessId = $p.ParentProcessId
        SessionId       = $p.SessionId
        Owner           = "$($o.Domain)\$($o.User)"
        CommandLine     = $p.CommandLine
    } | Format-List
}

Write-Host 'TCP 38400 listener:'
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue |
    Select-Object LocalAddress, LocalPort, State, OwningProcess | Format-Table -AutoSize
Write-Host 'UDP 38412 endpoint:'
Get-NetUDPEndpoint -LocalPort 38412 -ErrorAction SilentlyContinue |
    Select-Object LocalAddress, LocalPort, OwningProcess | Format-Table -AutoSize

Write-Host '--- Recent host.log ---'
Get-Content -LiteralPath $hostLog -Tail 20
```

**What to look for:**
- Exactly **1** agent process (`Agent count: 1`), and:
  - `Owner` = `NT AUTHORITY\SYSTEM`
  - `SessionId` = `<test-admin>`'s active console session ID (`> 0`)
  - `ParentProcessId` = `Service PID`
  - `CommandLine` contains `--agent`
- TCP `38400` (`Listen`) and UDP `38412` are owned by the **agent's PID** (never the service's PID!), bound to `<tailnet-ip>` (or `127.0.0.1` if you set `ListenMode=loopback`), **never** `0.0.0.0`.
- `host.log` shows (for this agent launch):
  - `agent.identity user=S-1-5-18 session=<S> console=<S> winsta=WinSta0 desktop=Default`
  - `agent.desktop_gate on`
  - `files.user_context token=session`
  - `files.ledger_key=machine` (or `files.ledger_key=machine made=first`)
  - `sendto.pipe=on err=0`
  - `listening control=tcp:<bind-ip>:38400 mrm1=udp:<bind-ip>:38412 video_to=<session viewer>:38402 mode=<tailnet|loopback> auth=password ...`

**PASS / FAIL:**
- **PASS:** Within 40 s of setting the password, exactly one agent runs as `NT AUTHORITY\SYSTEM` in `<test-admin>`'s console session with `ParentProcessId` equal to the service PID; the agent (not the service) listens on `<bind-ip>:38400` (TCP) and `<bind-ip>:38412` (UDP), never `0.0.0.0`; `host.log` contains `files.user_context token=session`, `sendto.pipe=on err=0`, and `listening ... auth=password`.
- **FAIL:** Agent fails to start or keeps exiting `78`, agent runs in Session `0` or under wrong owner/parent, service itself listens, listener binds `0.0.0.0`, or more than one agent runs.

---

### Step 3.3 — Killing the Agent: Restarted with Backoff (`1 s -> 2 s -> 4 s`) and 60 s Reset [Human Required]

> **Human required:** Depends on the password configured interactively in Step 3.2 (once the password is set, the PowerShell script below runs unattended).

Kill the running agent **three times in quick succession** (each before it has run 60 s) to verify exponential crash backoff (`1000`, `2000`, `4000` ms), then let the new agent run **> 60 seconds** and kill it once more to verify the backoff resets to `1000` ms:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svcLog = Join-Path $dir 'service.log'
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"

function Get-AgentPid {
    $p = Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" |
        Where-Object { $_.ProcessId -ne $svc.ProcessId } | Select-Object -First 1
    if ($p) { $p.ProcessId } else { $null }
}

function Wait-NewAgent($oldPid, $timeoutSec) {
    $deadline = (Get-Date).AddSeconds($timeoutSec)
    while ((Get-Date) -lt $deadline) {
        $cur = Get-AgentPid
        if ($cur -and $cur -ne $oldPid) { return $cur }
        Start-Sleep -Milliseconds 250
    }
    return $null
}

$logStart = @(Get-Content -LiteralPath $svcLog).Count

# 3 rapid kills (backoff should escalate: 1000, 2000, 4000 ms)
for ($i = 1; $i -le 3; $i++) {
    $pidBefore = Get-AgentPid
    if (-not $pidBefore) { throw "No agent running before kill #$i" }
    Write-Host "Kill #$i`: terminating agent PID $pidBefore"
    Stop-Process -Id $pidBefore -Force
    $pidAfter = Wait-NewAgent $pidBefore 15
    Write-Host "Kill #$i`: new agent PID = $pidAfter"
    if (-not $pidAfter) { throw "Agent did not restart after kill #$i" }
    # Wait briefly so the new agent is past startup before next kill, but well under 60 s
    Start-Sleep -Seconds 2
}

Write-Host '--- service.log lines from rapid kills ---'
Get-Content -LiteralPath $svcLog | Select-Object -Skip $logStart

Write-Host 'Waiting 65 seconds to verify 60 s stability resets crash backoff...'
Start-Sleep -Seconds 65

$pidStable = Get-AgentPid
$logBeforeReset = @(Get-Content -LiteralPath $svcLog).Count
Write-Host "Post-60s kill: terminating stable agent PID $pidStable"
Stop-Process -Id $pidStable -Force
$pidFinal = Wait-NewAgent $pidStable 10
Write-Host "Post-60s kill: new agent PID = $pidFinal"

Write-Host '--- service.log lines from post-60s kill ---'
Get-Content -LiteralPath $svcLog | Select-Object -Skip $logBeforeReset

# Confirm the restarted agent listens again
Start-Sleep -Seconds 2
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue |
    Select-Object LocalAddress, LocalPort, OwningProcess | Format-Table -AutoSize
```

**What to look for:**
- Rapid kills in `service.log`:
  - Kill 1: `agent.exit pid=<P1> code=<C> kind=crash ran_ms=<R1> next_ms=1000` -> `agent.started pid=<P2> ...` (~1 s later)
  - Kill 2: `agent.exit pid=<P2> code=<C> kind=crash ran_ms=<R2 < 60000> next_ms=2000` -> `agent.started pid=<P3> ...` (~2 s later)
  - Kill 3: `agent.exit pid=<P3> code=<C> kind=crash ran_ms=<R3 < 60000> next_ms=4000` -> `agent.started pid=<P4> ...` (~4 s later)
  *(Note: `code=` may be `1` or `4294967295` depending on PowerShell/.NET version; any exit other than `64`/`77`/`78` is `kind=crash`.)*
- Post-60 s kill in `service.log`:
  - `agent.exit pid=<P4> code=<C> kind=crash ran_ms=<R4 >= 60000> next_ms=1000` -> `agent.started pid=<P5> ...` (~1 s later)
- TCP `38400` is owned by `<P5>`.

**PASS / FAIL:**
- **PASS:** Three rapid kills produce `kind=crash` with `next_ms=1000`, `next_ms=2000`, `next_ms=4000` (each starting a new PID); after running `>= 60000` ms, the next kill resets to `next_ms=1000`; final agent listens on TCP `38400`.
- **FAIL:** Agent fails to restart, backoff does not double (`1000 -> 2000 -> 4000`), backoff does not reset to `1000` after `>= 60000` ms, or final agent does not listen.

---

### Step 3.4 — Sign-Out to the Sign-In Screen (`logon=none`): No-User Agent Behaviour [Human Required]

> **Human required:** Needs `<test-host>`'s console GUI (VM console) to sign out `<test-admin>` to the sign-in screen, **and** `<viewer-machine>` (a second machine running the JerisLink viewer) with a live, authenticated connection to `<test-host>` while the console shows the sign-in screen. If there is no second machine or no live viewer connection during this step, record **`Not verified`** (and state why) — **never mark `PASS` on host logs alone**.

First, record a log marker (line counts) and the current agent PID/session before signing out:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$agent = Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.ProcessId -ne $svc.ProcessId }
[pscustomobject]@{
    BeforeTime      = (Get-Date).ToString('yyyy-MM-dd HH:mm:ss')
    BeforeAgentPid  = $agent.ProcessId
    BeforeSessionId = $agent.SessionId
    ServiceLogLines = @(Get-Content -LiteralPath (Join-Path $dir 'service.log')).Count
    HostLogLines    = @(Get-Content -LiteralPath (Join-Path $dir 'host.log')).Count
} | Format-List
```

Now sign out `<test-admin>` at the console (**Start -> Account -> Sign out**, or run `logoff` in the console session).

- Leave `<test-host>` sitting at the Windows **sign-in screen** (nobody signed in at the console) for **15 seconds** (or longer while completing the viewer check below).
- **Viewer-side sign-in screen check (required for `PASS`):** From `<viewer-machine>`, establish (or reconnect, since the previous agent exited on sign-out) a **live, authenticated connection** to `<test-host>` (`<tailnet-ip>:38400` with `<test-password>`) while `<test-host>` stays on the Windows sign-in screen. Confirm from the viewer side that:
  1. The sign-in screen is **NOT shown** (viewer stays frozen on the last normal-desktop frame and never displays the sign-in UI).
  2. The sign-in screen is **NOT controllable** (mouse moves, clicks, and typing from `<viewer-machine>` change nothing on `<test-host>`'s sign-in screen).
  *(If you do not have `<viewer-machine>` or cannot hold a live, authenticated connection while `<test-host>` is at the sign-in screen, skip this bullet and record **`Not verified`** with the reason in Section 5 — do **not** mark `PASS`.)*
- *(Optional, if you also have an out-of-band admin shell such as OpenSSH/WinRM into `<test-host>` while nobody is at the console):* check that the old agent PID is gone, one new agent is running as `NT AUTHORITY\SYSTEM` in the sign-in console session, and no `JerisLinkHost.SendTo.*` named pipe exists:
  ```powershell
  [System.IO.Directory]::GetFiles('\\.\pipe\') | Where-Object { $_ -like '*JerisLinkHost.SendTo*' }
  ```
- Proceed directly into **Step 3.5** (sign in as `<test-user>`, then switch to `<test-admin>`), or sign back in as `<test-admin>` first to inspect the logs from the sign-in screen window.

After signing back in as `<test-admin>` (either now or at the end of Step 3.5), inspect the log entries recorded during the sign-in screen window (replace `<ServiceLogLines>` and `<HostLogLines>` with the counts you noted above):

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
Write-Host '=== service.log since sign-out ==='
Get-Content -LiteralPath (Join-Path $dir 'service.log') | Select-Object -Skip <ServiceLogLines>
Write-Host '=== host.log since sign-out ==='
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-Object -Skip <HostLogLines>
```

**What to look for (for the sign-out -> sign-in screen transition):**
- In `service.log`:
  - `service.session_event type=logoff session=<BeforeSessionId>` (plus possibly `console_disconnect` / `console_connect`)
  - `service.session_change session=<BeforeSessionId>-><SignInSession> logon=user->none`
  - `agent.ended pid=<BeforeAgentPid> why=session_change gone`
  - `agent.started pid=<SignInAgentPid> session=<SignInSession> logon=none`
- In `host.log` (for `<SignInAgentPid>` while at the sign-in screen):
  - `agent.identity user=S-1-5-18 session=<SignInSession> console=<SignInSession> winsta=WinSta0 desktop=Default`
  - `agent.desktop_gate on`
  - `files.user_context token=none failed=no_user err=1008`
  - `files.ledger_key=run why=user_context`
  - `sendto.pipe=off reason=no_user`
  - `listening control=tcp:<bind-ip>:38400 ...` (the agent still listens because a password is set; file transfers fail closed because `token=none`, Send to pipe is not created, and the desktop gate pauses capture and drops viewer input on the `Winlogon` sign-in desktop — secure-desktop support is H7b/H7c).
  - With `<viewer-machine>` connected and authenticated at the sign-in screen: `desktop.gate input_desktop=Winlogon capture=paused input=dropped`.
- On `<viewer-machine>` during the live connection at the sign-in screen:
  - Sign-in screen is **NOT shown** (viewer stays frozen on the last normal-desktop frame).
  - Sign-in screen is **NOT controllable** (mouse clicks and typing from the viewer change nothing on the sign-in screen).

**PASS / FAIL / Not verified:**
- **PASS:** Only when `<viewer-machine>` had a live, authenticated connection to `<test-host>` while the console showed the sign-in screen, **and**:
  - On sign-out, `service.log` records `service.session_change ... logon=user->none`, `agent.ended pid=<BeforeAgentPid> why=session_change gone`, and `agent.started ... logon=none`; `host.log` records `agent.desktop_gate on`, `files.user_context token=none failed=no_user err=1008`, `sendto.pipe=off reason=no_user`, and `desktop.gate input_desktop=Winlogon capture=paused input=dropped`; and the agent listens without crashing.
  - On `<viewer-machine>`, the tester directly observed both that the sign-in screen was **not shown** (viewer stayed frozen on the last normal-desktop frame) and **not controllable** (mouse clicks and typing changed nothing on the sign-in screen).
- **FAIL:** Old agent is not ended (`still_running` or survives), no `logon=none` agent starts, `host.log` reports a user context or enables `sendto.pipe=on` at the sign-in screen, the agent crashes, or the viewer shows or can click/type into the sign-in screen (or `desktop.gate input_desktop=Winlogon capture=paused input=dropped` is missing during a live connection).
- **Not verified:** No second `<viewer-machine>` or no live, authenticated viewer connection was active while `<test-host>` was at the sign-in screen. Record the reason in Section 5 — **never mark `PASS` on host logs alone**.

---

### Step 3.5 — Sign-In and User Switch at the Console (`<test-user>` <-> `<test-admin>`) [Human Required]

> **Human required:** Needs `<test-host>`'s console GUI (VM console) and both `<test-user>` and `<test-admin>` accounts to sign in and switch users at the console.

1. From the sign-in screen (at the end of Step 3.4), sign in at the console as **`<test-user>`** (standard user account). Wait ~10 seconds on `<test-user>`'s desktop.
2. Perform a **user switch** at the console (without signing `<test-user>` out): **Start -> Account -> `<test-admin>`** (or press `Ctrl+Alt+Del` -> **Switch user**) and sign in as **`<test-admin>`**.
3. Open an elevated PowerShell as `<test-admin>` and inspect the session list, running agent, Send to pipe, and logs:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$agents = @(Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.ProcessId -ne $svc.ProcessId })

Write-Host '=== query user ==='
query user

Write-Host "=== Running agent(s): $($agents.Count) ==="
foreach ($p in $agents) {
    $o = Invoke-CimMethod -InputObject $p -MethodName GetOwner
    [pscustomobject]@{
        Pid             = $p.ProcessId
        ParentProcessId = $p.ParentProcessId
        SessionId       = $p.SessionId
        Owner           = "$($o.Domain)\$($o.User)"
    } | Format-List
}

Write-Host '=== Current user SID & active SendTo pipes ==='
([Security.Principal.WindowsIdentity]::GetCurrent()).User.Value
[System.IO.Directory]::GetFiles('\\.\pipe\') | Where-Object { $_ -like '*JerisLinkHost.SendTo*' }

Write-Host '=== TCP 38400 listener ==='
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue |
    Select-Object LocalAddress, LocalPort, OwningProcess | Format-Table -AutoSize

Write-Host '=== service.log (last 30 lines) ==='
Get-Content -LiteralPath (Join-Path $dir 'service.log') -Tail 30

Write-Host '=== host.log (last 40 lines) ==='
Get-Content -LiteralPath (Join-Path $dir 'host.log') -Tail 40
```

**What to look for:**
- `service.log` shows the full sequence of replacements:
  - When `<test-user>` signed in: `service.session_change ... logon=none->user`, `agent.ended pid=<SignInAgentPid> why=session_change gone`, `agent.started pid=<UserAgentPid> session=<UserSession> logon=user`.
  - When switching to `<test-admin>` (note: Windows may pass through an intermediate sign-in screen `logon=none` before `<test-admin>` finishes signing in, or jump directly `user->user` if `<test-admin>` already had a session): `service.session_change ...`, `agent.ended pid=<UserAgentPid> why=session_change gone` (or ending the intermediate `logon=none` agent), `agent.started pid=<AdminAgentPid> session=<AdminSession> logon=user`.
- `host.log` shows `files.user_context token=session`, `sendto.pipe=on err=0`, and `listening ...` for both `<test-user>` and `<test-admin>`.
- Right now, **exactly 1** agent process is running: `Owner = NT AUTHORITY\SYSTEM`, `ParentProcessId = <Service PID>`, `SessionId = <AdminSession>` (matching `<test-admin>`'s `Active` console session in `query user`), owning TCP `38400`.
- The active named pipe is `\\.\pipe\JerisLinkHost.SendTo.<test-admin SID>.<AdminSession>` (matching `<test-admin>`'s SID, not `<test-user>`'s).

**PASS / FAIL:**
- **PASS:** Every sign-in and user switch ends the previous agent (`why=session_change gone`) and starts a new agent for the new console session; only one agent exists at a time; the current agent runs as `SYSTEM` in `<test-admin>`'s console session, logs `token=session`, listens on `38400`, and advertises `<test-admin>`'s Send to pipe.
- **FAIL:** More than one agent is running, old agent stays alive after sign-in/switch, agent stays in `<test-user>`'s session after switching to `<test-admin>`, or `host.log` fails to acquire `token=session`.

*(Optional cleanup of extra session: you may sign out `<test-user>` later or leave it; it will not interfere with remaining steps as long as `<test-admin>` owns the console.)*

---

### Step 3.6 — Stopping the Service: Agent Ends Immediately and Nothing Listens

Record the current agent PID, stop the service, and check immediately:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svcLog = Join-Path $dir 'service.log'
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$agent = Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.ProcessId -ne $svc.ProcessId }
$agentPid = $agent.ProcessId
Write-Host "Stopping service while agent PID = $agentPid"

Stop-Service -Name JerisLinkHost
Start-Sleep -Seconds 1

Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'" |
    Select-Object Name, State, ExitCode, ServiceSpecificExitCode | Format-List

Write-Host 'Remaining JerisLinkHost processes (expect none):'
Get-Process -Name JerisLinkHost -ErrorAction SilentlyContinue

Write-Host 'Listeners on 38400 / 38412 (expect none):'
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue
Get-NetUDPEndpoint -LocalPort 38412 -ErrorAction SilentlyContinue

Write-Host '--- service.log (last 10 lines) ---'
Get-Content -LiteralPath $svcLog -Tail 10
```

**What to look for:**
- Service reports `State : Stopped`, `ExitCode : 0`, `ServiceSpecificExitCode : 0`.
- `Get-Process -Name JerisLinkHost` returns nothing (agent `<agentPid>` is gone).
- Nothing listens on TCP `38400` or UDP `38412`.
- `service.log` ends with:
  - `service.stop_requested by=stop`
  - `agent.ended pid=<agentPid> why=service_stop gone`
  - `service.stopped`

**PASS / FAIL:**
- **PASS:** Service stops cleanly (`ExitCode = 0`, `ServiceSpecificExitCode = 0`), agent `<agentPid>` exits immediately, no `JerisLinkHost` process or `38400`/`38412` listener remains, and `service.log` contains `agent.ended pid=<agentPid> why=service_stop gone` and `service.stopped`.
- **FAIL:** Agent outlives the service, a listener remains open, or `service.log` shows `still_running` or lacks `service.stopped`.

---

### Step 3.7 — Refused Host Options (`1`), Unsafe Install Folder (Refused at Install), and Direct CLI Refusals (`64`)

> **Important:** Before running Step 3.7b, copy `service.log` and `host.log` from `%ProgramFiles%\JerisLinkHostDev` to your evidence folder (`C:\h7a-evidence\step3\`) because Step 3.7b runs `-Uninstall`, which deletes both logs!

```powershell
# Save Step 2–3.6 logs before -Uninstall removes them
$evDir = 'C:\h7a-evidence\step3'
New-Item -ItemType Directory -Force -Path $evDir | Out-Null
Copy-Item -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\service.log" -Destination $evDir -Force
Copy-Item -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" -Destination $evDir -Force
```

#### Step 3.7a — Direct CLI Refusals (`--service` from console and `--agent` outside SYSTEM)

```powershell
$exe = Join-Path $env:ProgramFiles 'JerisLinkHostDev\JerisLinkHost.exe'
foreach ($argList in @(@('--service'), @('--fps','30','--service'), @('--agent'), @('--agent','--probe'))) {
    $out = & $exe @argList 2>&1
    Write-Host "Args: [$($argList -join ' ')] -> Exit=$LASTEXITCODE | Output: $($out -join ' ')"
}
```

**What to look for:**
- Every case exits with code **`64`**:
  - `--service` prints `--service is for the service control manager...`
  - `--fps 30 --service` prints `unknown option --service`
  - `--agent` prints `--agent is started by the JerisLinkHost service only`
  - `--agent --probe` prints `--agent serves only: ...`

#### Step 3.7b — Refused Host Options -> Service Exit Code `1` (Win32 `1066`), No Log Written

Test both a host-refused bind address (`--bind 0.0.0.0`) and a non-serving mode option (`--probe`):

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$script = Join-Path $env:ProgramFiles 'JerisLinkHostStage\host-service-dev.ps1'
$srcExe = Join-Path $env:ProgramFiles 'JerisLinkHostStage\JerisLinkHost.exe'
$svcLog = Join-Path $env:ProgramFiles 'JerisLinkHostDev\service.log'

foreach ($case in @(
    @{ Name = 'bad-bind'; Opts = @('--bind', '0.0.0.0') },
    @{ Name = 'non-serving-probe'; Opts = @('--probe') }
)) {
    & $script -Uninstall | Out-Null
    & $script -Install -Exe $srcExe -HostOptions $case.Opts -NoStart | Out-Null
    try {
        Start-Service -Name JerisLinkHost -ErrorAction Stop
    } catch {
        Write-Host "[$($case.Name)] Start-Service threw (expected): $($_.Exception.Message)"
    }
    Start-Sleep -Seconds 2
    $s = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
    [pscustomobject]@{
        Case                    = $case.Name
        State                   = $s.State
        ExitCode                = $s.ExitCode
        ServiceSpecificExitCode = $s.ServiceSpecificExitCode
        ServiceLogExists        = (Test-Path -LiteralPath $svcLog)
    } | Format-List
}

# Read the reasons from the Application Event Log BEFORE any -Uninstall
# (-Uninstall removes the JerisLinkHost event source; no -ErrorAction SilentlyContinue,
#  so a missing event throws "No events were found").
Get-WinEvent -LogName Application -MaxEvents 4 -FilterXPath "*[System[Provider[@Name='JerisLinkHost']]]" |
    Select-Object TimeCreated, Id, LevelDisplayName, @{n='EventText';e={($_.Properties | ForEach-Object Value) -join ' '}} |
    Format-List
```

**What to look for:**
- For **both** cases (`--bind 0.0.0.0` and `--probe`):
  - `State : Stopped`
  - `ExitCode : 1066` (`ERROR_SERVICE_SPECIFIC_ERROR`)
  - `ServiceSpecificExitCode : 1`
  - `ServiceLogExists : False` (`service.log` is **not** created)
- Application Event Log (`ProviderName = JerisLinkHost`, `Id = 1`, `Level = Error`, read before any `-Uninstall`):
  - For `--bind 0.0.0.0`: `EventText` contains `JerisLinkHost service: not started: --bind must be a tailnet IPv4 on this PC (100.64.0.0/10), got 0.0.0.0`
  - For `--probe`: `EventText` contains `JerisLinkHost service: not started: --probe does not go with --service`
  - *(Note: `-Install` registers the `JerisLinkHost` event source and `-Uninstall` removes it, so always read events before `-Uninstall`; `$_.Properties` still returns the text afterward. Running `& $script -Status` while the service is stopped also prints these last-hour `System` (`Service Control Manager`) and `Application` (`JerisLinkHost`) events directly.)*

#### Step 3.7c — Unsafe Install Folder (Writable by `Users`) -> Refused at Install (No Service Registered)

Do **not** register or start a service as `SYSTEM` from a Users-writable folder. On `a8c4d55`, `host-service-dev.ps1 -Install` runs `JerisLinkHost.exe --check-service-path` on the copy before `New-Service` and refuses the install outright:

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$script = Join-Path $env:ProgramFiles 'JerisLinkHostStage\host-service-dev.ps1'
$srcExe = Join-Path $env:ProgramFiles 'JerisLinkHostStage\JerisLinkHost.exe'
$badRoot = 'C:\h7a-unsafe'
$badDir = Join-Path $badRoot 'JerisLinkHostDev'

# Clean up the stopped service left by Step 3.7b before testing install-time refusal
& $script -Uninstall | Out-Null
Remove-Item -LiteralPath $badRoot -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force -Path $badRoot | Out-Null

# /inheritance:r removes the Authenticated Users (S-1-5-11) Modify ACE inherited from C:\
# so Users (S-1-5-32-545) is the first unsafe ACE reported.
icacls.exe $badRoot /setowner '*S-1-5-32-544' /Q | Out-Null
icacls.exe $badRoot /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)M' /Q | Out-Null

$refused = ''
try {
    & $script -Install -Exe $srcExe -Folder $badDir -NoStart
} catch {
    $refused = $_.Exception.Message
}

[pscustomobject]@{
    RefusalMessage   = $refused
    ServiceExists    = [bool](Get-Service -Name JerisLinkHost -ErrorAction SilentlyContinue)
    ProcessExists    = [bool](Get-Process -Name JerisLinkHost -ErrorAction SilentlyContinue)
    InstallDirExists = (Test-Path -LiteralPath $badDir)
} | Format-List

# Remove the temporary unsafe parent folder
Remove-Item -LiteralPath $badRoot -Recurse -Force
```

**What to look for:**
- `RefusalMessage` matches: `refused to install the JerisLinkHost service: service path unsafe: C:\h7a-unsafe: grant S-1-5-32-545` (followed by the access mask, `. Install it where only SYSTEM and Administrators may write (Program Files). (exit 2)`).
- `ServiceExists : False` (`Get-Service JerisLinkHost` finds nothing).
- `ProcessExists : False` (no `JerisLinkHost` process is running).
- `InstallDirExists : False` (`C:\h7a-unsafe\JerisLinkHostDev` does not exist — the script deleted the copy and the empty folder it created).
- **No Application Event Log entry is expected for Step 3.7c** (no service was registered or started as `SYSTEM`). The start-time refusal (`ServiceSpecificExitCode = 2` plus an Application Event Log entry, for a path made unsafe after installation) is covered by CI only.

*(Reference: other service-specific exit codes are `2` = unsafe path at start, `3` = not running as LocalSystem, and `4` = service setup failed; you do not need to trigger `2`, `3`, or `4` manually.)*

**PASS / FAIL (for Step 3.7 as a whole):**
- **PASS:**
  - 3.7a: all 4 direct CLI calls exit `64`.
  - 3.7b: both refused-option starts stop with `ExitCode = 1066`, `ServiceSpecificExitCode = 1`, `ServiceLogExists = False`, and write the refusal reason to the Application Event Log (`JerisLinkHost`, Event ID `1`, verified before `-Uninstall`).
  - 3.7c: `-Install` into `C:\h7a-unsafe\JerisLinkHostDev` throws a message matching `refused to install the JerisLinkHost service: service path unsafe: C:\h7a-unsafe: grant S-1-5-32-545`, `Get-Service JerisLinkHost` finds nothing, no `JerisLinkHost` process exists, and `C:\h7a-unsafe\JerisLinkHostDev` does not exist (no event expected).
- **FAIL:** Service stays `Running` or returns a different exit code in 3.7b, logs no Application Event Log entry in 3.7b, writes any file into the folder on refusal, or in 3.7c registers a service, starts a process, leaves `C:\h7a-unsafe\JerisLinkHostDev`, or does not match the expected `grant S-1-5-32-545` refusal message.

---

## 4. Interactive Viewer Checks in a Real Console Session [Human Required]

> **Human required (all of Section 4):** Needs `<test-host>`'s console GUI (VM console), the `<test-admin>` account, and a second Windows/macOS `<viewer-machine>` running the JerisLink viewer on the same tailnet.
>
> **Grading:** Steps `4.1–4.5` are **Observe and Record** (CI runners have no interactive user at the console, so clipboard, WASAPI loopback audio, `SendInput`, DDA capture, file transfer, Explorer reveal, and `Send to` from the `SYSTEM` agent have not been hand-tested yet; record what works, what fails, any dialogs, and matching `host.log` lines). Steps `4.6` (UAC) and `4.7` (lock screen) are strict **PASS / FAIL** checks verifying the H7a normal-desktop gate.

### Preparation for Section 4

1. If you temporarily set `ListenMode = loopback` in Step 3.2, remove it now so the host binds `<tailnet-ip>`:

```powershell
Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Name 'ListenMode' -ErrorAction SilentlyContinue
```

2. Re-install and start the service cleanly, and confirm `<test-admin>` is active on the console and the agent is listening on `<tailnet-ip>:38400`:

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Install -Exe "$env:ProgramFiles\JerisLinkHostStage\JerisLinkHost.exe"
Start-Sleep -Seconds 3
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Status
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue |
    Select-Object LocalAddress, LocalPort, OwningProcess | Format-Table -AutoSize
```

3. On `<viewer-machine>`, connect a matching dev build of `Jerislink.exe` (H5+ / `#90+`) to `<tailnet-ip>` with `<test-password>`.

---

### Step 4.1 — Picture (Video Capture from SYSTEM Agent) [Human Required · Observe and Record]

1. Observe the remote desktop shown in the viewer while moving a window on `<test-host>`.
2. On `<test-host>`, inspect the capture and stats lines:

```powershell
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'stream\.start|capture\.open|capture\.lost|stats ' | Select-Object -Last 10
```

**Record:**
- Does the desktop picture appear and update smoothly?
- Which capture backend opened (`backend=dda` or `backend=gdi`)?
- Note resolution (`size=`), `capture_fps=`, `sent_fps=`, and any visual artifacts (e.g., horizontal banding on DDA, or fallback to GDI if `<test-host>` has no physical screen).

---

### Step 4.2 — Input (Keyboard, Mouse, Cursor Shape, Task Manager) [Human Required · Observe and Record]

1. From `<viewer-machine>`:
   - Move the pointer across `<test-host>` and hover over text fields and window borders (check whether the cursor shape changes between arrow, I-beam, resize arrows).
   - Open Notepad on `<test-host>`, click inside it, and type a short test sentence; test right-click and scroll wheel.
   - Click the viewer overlay's **Task Manager** (Force Quit) button and check whether Task Manager opens (`Ctrl+Shift+Esc`).
2. Check `host.log` for input errors:

```powershell
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'input\.|mrm1\.|stats ' | Select-Object -Last 10
```

**Record:**
- Did pointer movement, clicks, scroll, typing, cursor shape updates, and Task Manager work?
- Values of `input=`, `input_fail=`, `input_err=`, `cursor_sent=`, `cursor_changes=` in `stats`.

---

### Step 4.3 — Clipboard (UTF-8 Text, Both Directions) [Human Required · Observe and Record]

1. **Viewer -> Host:** Copy plain text (e.g. `h7a-viewer-to-host`) on `<viewer-machine>`, focus Notepad on `<test-host>`, press `Ctrl+V`.
2. **Host -> Viewer:** Type and copy different plain text (e.g. `h7a-host-to-viewer`) in Notepad on `<test-host>`, paste into an editor on `<viewer-machine>`.
3. Check `host.log`:

```powershell
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'clipboard\.' | Select-Object -Last 15
```

**Record:**
- Did text copy/paste work viewer -> host and host -> viewer?
- Any `clipboard.rx`, `clipboard.tx`, or `clipboard.rx_failed` lines (note: clipboard text itself is never logged).

---

### Step 4.4 — Audio (WASAPI Loopback from SYSTEM Agent) [Human Required · Observe and Record]

1. Play a short system sound on `<test-host>` (in a PowerShell window on `<test-host>`):

```powershell
(New-Object System.Media.SoundPlayer 'C:\Windows\Media\Alarm01.wav').PlaySync()
```

*(If `Alarm01.wav` is missing, play any audio in a browser or Windows Sound settings test tone.)*

2. Check `host.log`:

```powershell
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'audio\.' | Select-Object -Last 15
```

**Record:**
- Was the sound heard on `<viewer-machine>`?
- What `audio.start`, `audio.levels` (`device=`, `capturing=`, `rms_dbfs=`), or `audio.init FAIL` lines appeared? (If the VM has no audio output device, note that.)

---

### Step 4.5 — File Transfer and Explorer `Send to` [Human Required · Observe and Record]

Test all four file paths while `<test-admin>` (non-built-in local admin) is at the console:

1. **Viewer -> Host paste (`Ctrl+V`):** Copy a small text file on `<viewer-machine>`, open a folder in Explorer on `<test-host>`, press plain `Ctrl+V`.
   - Record whether the file pasted, and check its owner:
     ```powershell
     (Get-Acl '<path-to-pasted-file>').Owner
     ```
     *(Expected user context: `<test-admin>`, not `NT AUTHORITY\SYSTEM`.)*
2. **Viewer -> Host send (drag-and-drop):** Drag a small test file from `<viewer-machine>` onto the viewer window.
   - Check whether it landed in `C:\Users\<test-admin>\Downloads\JerisLink`, check its owner (`Get-Acl`), and note whether Explorer automatically opened the folder.
3. **Host -> Viewer copy (`Ctrl+C` in Explorer):** Select a small file in Explorer on `<test-host>`, press `Ctrl+C`, then paste on `<viewer-machine>`.
4. **Host -> Viewer Explorer `Send to`:**
   - First, open a **non-elevated** PowerShell as `<test-admin>` (normal user prompt — **not** "Run as administrator") and install the `Send to` shortcut pointing at the **installed service executable** (important: `--send-to` verifies the server runs the exact same `.exe` path):
     ```powershell
     # Run in a NON-ELEVATED PowerShell as <test-admin>
     & "$env:ProgramFiles\JerisLinkHostDev\JerisLinkHost.exe" --install-send-to
     Write-Host "install-send-to exit: $LASTEXITCODE"
     ```
   - Create a small test file and test `Send to` both from Explorer (right-click -> **Send to > JerisLink**; on Windows 11 click **Show more options** first) and from the non-elevated PowerShell so you capture the exact exit code:
     ```powershell
     # Run in a NON-ELEVATED PowerShell as <test-admin>
     $sample = Join-Path ([Environment]::GetFolderPath('Desktop')) 'h7a-sendto-test.txt'
     Set-Content -LiteralPath $sample -Value 'h7a send-to test'
     $env:JERISLINK_SENDTO_QUIET = '1'
     & "$env:ProgramFiles\JerisLinkHostDev\JerisLinkHost.exe" --send-to $sample
     Write-Host "send-to exit: $LASTEXITCODE"
     Remove-Item Env:JERISLINK_SENDTO_QUIET -ErrorAction SilentlyContinue
     ```
     *(On `a8c4d55`, the agent's protected pipe DACL grants `SYSTEM` (`S-1-5-18`) full access and grants the console user's SID client-only rights (`0x00120183`, not `GENERIC_ALL`) with owner `Administrators`, so non-elevated `<test-admin>` is still expected to open the pipe and exit `0` when a viewer is connected — not `29` (`NotTrusted`). Exit codes `21`–`29` indicate refusal/failure, e.g. `21` = NotConnected, `29` = NotTrusted; record any non-zero exit as a finding.)*
5. Inspect file and Send to log lines in `host.log` (elevated PowerShell):

```powershell
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'files\.|file\.|sendto\.' | Select-Object -Last 40
```

**Record:**
- Result and landed file owner for Viewer -> Host `Ctrl+V` paste.
- Result, landed file owner, and Explorer auto-open/reveal behaviour (`file.open_folder=failed` or `file.reveal=skipped reason=...` if any) for Viewer -> Host send.
- Result for Host -> Viewer `Ctrl+C` copy.
- Exact exit code, any dialog message (when run via Explorer), and `sendto.*` / `file.push` log lines for Explorer `Send to`.

---

### Step 4.6 — UAC Prompt (Desktop Gate — Blocked in H7a) [Human Required · PASS / FAIL]

> **Expected in H7a (PASS / FAIL):** Secure desktop support belongs to **H7b/H7c** (not in this build). In H7a, the agent's desktop gate pauses capture and drops input while the input desktop is not `Default`. Showing the UAC prompt in the viewer, or letting viewer clicks/keystrokes reach UAC, is **FAIL**.
>
> **Precondition:** UAC must use the secure desktop (the Windows default). The gate keys on the input desktop, so with `PromptOnSecureDesktop = 0` the prompt opens on `Default` and is not gated: record that as a finding, not as a gate FAIL. Check it in elevated PowerShell before step 1 (expected `1`):
>
> ```powershell
> (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System').PromptOnSecureDesktop
> ```

1. While connected from `<viewer-machine>`, trigger a UAC prompt from `<test-admin>`'s non-elevated desktop (e.g., right-click **Command Prompt** -> **Run as administrator**, or run `Start-Process cmd -Verb RunAs` in a non-elevated PowerShell).
2. Observe `<viewer-machine>` for ~5–10 seconds while the UAC prompt is open on `<test-host>`, and try moving the mouse, clicking, and pressing keys in the viewer.
3. On `<test-host>`'s **local / VM console**, dismiss the UAC prompt (click **No**).
4. Confirm that viewer picture and input recover automatically once back on the normal desktop (`Default`).
5. Check `host.log`:

```powershell
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'desktop\.gate|capture\.|gdi\.|input' | Select-Object -Last 20
```

**What to look for:**
- While UAC is open: viewer stays on the last normal-desktop picture (**frozen**; UAC prompt is **not** shown) and viewer mouse/keyboard input does **nothing**.
- In `host.log`:
  - `desktop.gate input_desktop=Winlogon capture=paused input=dropped`
  - After dismissing UAC locally: `desktop.gate input_desktop=Default capture=on input=on`
- After returning to `Default`: remote picture and input resume automatically.

**PASS / FAIL:**
- **PASS:** Viewer stays frozen on the last normal-desktop frame during UAC (never shows the UAC prompt), viewer input does nothing on UAC, `host.log` logs `desktop.gate input_desktop=Winlogon capture=paused input=dropped` followed by `desktop.gate input_desktop=Default capture=on input=on`, and picture and input recover automatically after dismissing UAC locally.
- **FAIL:** Viewer shows the UAC prompt, viewer clicks or typing interact with the UAC prompt, `desktop.gate` lines are missing, or picture/input fails to recover after returning to `Default`.

---

### Step 4.7 — Lock Screen (Desktop Gate — Blocked in H7a) [Human Required · PASS / FAIL]

> **Expected in H7a (PASS / FAIL):** Secure desktop support belongs to **H7b/H7c** (not in this build). While locked, the agent's desktop gate pauses capture and drops viewer input. Showing the lock screen in the viewer, or letting viewer clicks/keystrokes reach it, is **FAIL**. Also, `Win+L` sent from the viewer is ignored by Windows `SendInput` (known limitation).

1. While connected from `<viewer-machine>`, lock `<test-host>` locally on the VM console (press `Win+L`, or run `rundll32.exe user32.dll,LockWorkStation` in `<test-admin>`'s session).
2. Observe `<viewer-machine>` for ~5–10 seconds while `<test-host>` is locked, and try moving the mouse, clicking, and typing from the viewer.
3. Unlock `<test-host>` locally on the VM console as `<test-admin>`.
4. Confirm that viewer picture and input recover cleanly, and check both logs:

```powershell
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
Write-Host '=== service.log (last 10 lines) ==='
Get-Content -LiteralPath (Join-Path $dir 'service.log') -Tail 10
Write-Host '=== host.log (desktop.gate + last 20 lines) ==='
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-String 'desktop\.gate' | Select-Object -Last 10
Get-Content -LiteralPath (Join-Path $dir 'host.log') -Tail 20
```

**What to look for:**
- While locked: viewer keeps the last normal-desktop picture (**frozen**; lock screen is **not** shown) and viewer input does **nothing**.
- In `host.log`:
  - `desktop.gate input_desktop=Winlogon capture=paused input=dropped`
  - After unlocking locally: `desktop.gate input_desktop=Default capture=on input=on`
- In `service.log`: `service.session_event type=lock` and `type=unlock` **without** ending/restarting the agent (same session and logon user).
- After unlocking locally: picture and input recover automatically.

**PASS / FAIL:**
- **PASS:** Viewer stays frozen on the last normal-desktop frame while locked (never shows the lock screen), viewer input does nothing on the lock screen, `host.log` logs `desktop.gate input_desktop=Winlogon capture=paused input=dropped` followed by `desktop.gate input_desktop=Default capture=on input=on`, `service.log` logs `lock`/`unlock` without restarting the agent, and picture and input recover automatically after unlocking locally.
- **FAIL:** Viewer shows the lock screen, viewer clicks or typing reach the lock screen, `desktop.gate` lines are missing, the agent crashes or restarts on lock/unlock, or picture/input fails to recover after unlocking.

---

## 5. Evidence Collection and Results Table Template

### Step 5.1 — Collect Evidence Before Running Cleanup

> **Collect evidence BEFORE Step 6!** Running `host-service-dev.ps1 -Uninstall` deletes `service.log` and `host.log`.

Run this in elevated PowerShell to gather all logs and diagnostic snapshots into `C:\h7a-evidence\`:

```powershell
$evDir = 'C:\h7a-evidence'
$svcDir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
New-Item -ItemType Directory -Force -Path $evDir | Out-Null

# 1. Final service.log and host.log (Step 3 logs were already copied into C:\h7a-evidence\step3\)
Copy-Item -LiteralPath (Join-Path $svcDir 'service.log') -Destination (Join-Path $evDir 'service-final.log') -Force -ErrorAction SilentlyContinue
Copy-Item -LiteralPath (Join-Path $svcDir 'host.log') -Destination (Join-Path $evDir 'host-final.log') -Force -ErrorAction SilentlyContinue

# 2. Service config, status, ACL, sessions, OS info
sc.exe qc JerisLinkHost | Out-File -FilePath (Join-Path $evDir 'sc-qc.txt') -Encoding utf8
sc.exe queryex JerisLinkHost | Out-File -FilePath (Join-Path $evDir 'sc-queryex.txt') -Encoding utf8
@(icacls.exe $svcDir; icacls.exe (Join-Path $svcDir 'JerisLinkHost.exe')) | Out-File -FilePath (Join-Path $evDir 'icacls.txt') -Encoding utf8
query user | Out-File -FilePath (Join-Path $evDir 'query-user.txt') -Encoding utf8
Get-CimInstance Win32_OperatingSystem |
    Select-Object Caption, Version, BuildNumber, OSArchitecture |
    Format-List | Out-File -FilePath (Join-Path $evDir 'os-info.txt') -Encoding utf8

# 3. Application Event Log entries for JerisLinkHost (refusal tests in Step 3.7b;
#    run before Step 6.1 -Uninstall removes the event source; no SilentlyContinue)
Get-WinEvent -LogName Application -MaxEvents 20 -FilterXPath "*[System[Provider[@Name='JerisLinkHost']]]" |
    Select-Object TimeCreated, Id, LevelDisplayName, @{n='EventText';e={($_.Properties | ForEach-Object Value) -join ' '}} |
    Format-List | Out-File -FilePath (Join-Path $evDir 'eventlog-application.txt') -Encoding utf8

Get-ChildItem -LiteralPath $evDir -Recurse | Select-Object FullName, Length
```

*(Before posting logs to a public issue or PR, redact any machine names, usernames, or IP addresses you do not want public. The host never logs passwords, clipboard text, or file names.)*

**Evidence checklist per section:**
- **Step 1:** `JerisLinkHost.exe` SHA-256 hash, `staging ok` ACL check output, `os-info.txt`, `query-user.txt`.
- **Step 2:** `sc-qc.txt`, `sc-queryex.txt`, `icacls.txt`, `step3\service.log` (`service.start`, `agent.started`), `step3\host.log` (`agent.identity`, `agent.desktop_gate on`).
- **Step 3:** `step3\service.log` (`agent.exit code=78 ... next_ms=30000`, crash backoff `1000`/`2000`/`4000`/reset `1000`, `service.session_change`, `agent.ended why=session_change gone`, `agent.ended why=service_stop gone`, `service.stopped`), `step3\host.log` (`auth.no_password`, `files.user_context token=session` vs `token=none failed=no_user err=1008`, `sendto.pipe=on` vs `off reason=no_user`, `listening`, and `desktop.gate input_desktop=Winlogon capture=paused input=dropped` for Step 3.4 when a live viewer connects), Step 3.4 viewer observations (or reason for `Not verified`), `eventlog-application.txt` (Step 3.7b exit `1`), and Step 3.7c console output (install refusal message + no service/process/folder left; no event expected).
- **Step 4:** `service-final.log`, `host-final.log` (including `desktop.gate` lines for Steps 4.6 and 4.7), viewer observations, file owner outputs, and `--send-to` exit code.
- **Step 6:** Console confirmation of uninstall (including `removed the JerisLinkHost event source`), registry removal, and staging folder removal.

### Results Table Template

Copy and fill out this table when reporting test results:

```markdown
## H7a Hand-Test Results

- **Date:** YYYY-MM-DD
- **PR / Commit SHA:** PR #102 (`a8c4d55`)
- **`JerisLinkHost.exe` SHA-256:** `<sha256>`
- **Test host OS / build:** Windows 10/11 x64, Build `<build>` (VM / physical: `<type>`, GPU/display: `<gpu-or-headless>`)
- **Accounts tested:** `<test-admin>` (non-built-in local admin), `<test-user>` (standard user)
- **Viewer build:** `<viewer-version-or-sha>` on `<viewer-machine>`

### Automated-Equivalents & Core Service Checks (PASS / FAIL / Not verified)

| Step | Runner | Check | Result (`PASS`/`FAIL`/`Not verified`) | Key Evidence (PIDs, exit codes, log excerpts) |
| --- | --- | --- | --- | --- |
| 1.1 | Bot | Prerequisites & clean state | | |
| 1.2 | Bot | Protected staging folder ACL (`staging ok`), build artifact & dev script unpacked | | |
| 2.1 | Bot | `host-service-dev.ps1 -Install` (`service path ok:`) & `-Status` | | |
| 2.2 | Bot | Service (`LocalSystem`, Session 0), ACL, `agent.identity`, `agent.desktop_gate on` | | |
| 3.1 | Bot | No password -> exit `78`, 30 s retry, nothing listens | | |
| 3.2 | Human | With password -> SYSTEM agent in console session listens | | |
| 3.3 | Human | Kill agent -> backoff `1/2/4 s`, reset to `1 s` after `60 s` | | |
| 3.4 | Human | Sign-out -> sign-in screen (`logon=none`, `token=none`, `sendto.pipe=off`, live viewer desktop gate; `Not verified` if no live viewer) | | |
| 3.5 | Human | Sign-in (`<test-user>`) & user switch (`<test-admin>`) -> agent replaced | | |
| 3.6 | Bot | `Stop-Service` -> agent ends immediately, nothing listens | | |
| 3.7a | Bot | Direct CLI refusals (`--service`, `--agent`) -> exit `64` | | |
| 3.7b | Bot | Refused host options (`--bind 0.0.0.0`, `--probe`) -> exit `1` (`1066`), Event Log, no `service.log` | | |
| 3.7c | Bot | Unsafe install folder -> refused at install (no service, no process, no folder left) | | |
| 4.6 | Human | UAC prompt -> viewer frozen, input dropped, `desktop.gate` Winlogon/Default, auto-recovery | | |
| 4.7 | Human | Lock screen -> viewer frozen, input dropped, `desktop.gate` Winlogon/Default, auto-recovery | | |

### Interactive Viewer Checks (Human Required · Observe and Record)

| Step | Item | Observed Behaviour | Log Excerpts / Notes |
| --- | --- | --- | --- |
| 4.1 | Picture (DDA / GDI capture) | | |
| 4.2 | Input (mouse, keyboard, cursor, Task Manager) | | |
| 4.3 | Clipboard (text both directions) | | |
| 4.4 | Audio (WASAPI loopback) | | |
| 4.5 | File transfer (`Ctrl+V`, send/reveal, `Ctrl+C`, Explorer `Send to`) | | |

### Cleanup (Bot-Runnable · PASS / FAIL)

| Step | Check | Result (`PASS`/`FAIL`) | Notes |
| --- | --- | --- | --- |
| 6.1 | Service uninstalled, event source removed & dev folder removed | | |
| 6.2 | Test password, registry config & staging folder removed | | |
```

---

## 6. Cleanup

### Step 6.1 — Uninstall the Service and Remove Dev Files

Run in elevated PowerShell:

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Uninstall

# Verify service, processes, and install folder are gone
Get-Service -Name JerisLinkHost -ErrorAction SilentlyContinue
Get-Process -Name JerisLinkHost -ErrorAction SilentlyContinue
Test-Path -LiteralPath (Join-Path $env:ProgramFiles 'JerisLinkHostDev')
```

**What to look for:**
- `-Uninstall` stops the service, waits for the service process itself to exit (up to 30 s; throws if it outlives the wait), deletes the `JerisLinkHost` service, prints `removed the JerisLinkHost event source` (removing `HKLM:\SYSTEM\CurrentControlSet\Services\EventLog\Application\JerisLinkHost`), resets inherited ACLs on `JerisLinkHost.exe`, `host.log`, and `service.log` before removing them, and deletes `%ProgramFiles%\JerisLinkHostDev`. It succeeds cleanly even if the service was still `Running` when invoked.
- `Get-Service` and `Get-Process` return nothing.
- `Test-Path` returns `False`.

**PASS / FAIL:**
- **PASS:** `-Uninstall` exits `0` without file-lock or ACL errors and prints `removed the JerisLinkHost event source`, service is deleted, no `JerisLinkHost` process runs, and `%ProgramFiles%\JerisLinkHostDev` is removed.
- **FAIL:** `-Uninstall` throws (e.g., process still running after 30 s or delete failure), service still exists (close `services.msc` if open and retry), process still runs, or `%ProgramFiles%\JerisLinkHostDev` still contains service files.

---

### Step 6.2 — Remove the Test Password, Staging Folder, and Leftover Test Artifacts

Because `--connection-settings` has no "clear password" button and `host-service-dev.ps1 -Uninstall` intentionally leaves registry settings intact, delete the host's registry key and the protected staging folder created in Step 1.2 in elevated PowerShell:

```powershell
# Remove the host password and settings (same key that --ci-host-password clear deletes)
Remove-Item -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Recurse -Force -ErrorAction SilentlyContinue

# Optional: remove the staging ledger key created during file tests
Remove-Item -Path 'HKLM:\SOFTWARE\JerisLinkHost' -Recurse -Force -ErrorAction SilentlyContinue

# Optional: remove the Explorer Send to shortcut if you ran --install-send-to in Step 4.5
Remove-Item -LiteralPath (Join-Path $env:APPDATA 'Microsoft\Windows\SendTo\JerisLink.lnk') -Force -ErrorAction SilentlyContinue

# Remove the protected staging folder created in Step 1.2 (C:\h7a-evidence is separate)
$StageDir = Join-Path $env:ProgramFiles 'JerisLinkHostStage'
Remove-Item -LiteralPath $StageDir -Recurse -Force -ErrorAction SilentlyContinue

# Verify password/settings key and staging folder are gone
[pscustomobject]@{
    RegistryKeyExists = (Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost')
    StageDirExists    = (Test-Path -LiteralPath $StageDir)
} | Format-List
```

*(Note: if you built `JerisLinkHostAuthTest.exe` from source for CI-style testing, `$env:CI='true'; .\JerisLinkHostAuthTest.exe --ci-host-password clear` deletes the exact same `HKLM\SOFTWARE\Jeris\JerisLinkHost` key.)*

**What to look for:**
- `RegistryKeyExists : False` (`HKLM:\SOFTWARE\Jeris\JerisLinkHost` is gone).
- `StageDirExists : False` (`%ProgramFiles%\JerisLinkHostStage` is gone).

**PASS / FAIL:**
- **PASS:** Both `HKLM:\SOFTWARE\Jeris\JerisLinkHost` and `%ProgramFiles%\JerisLinkHostStage` no longer exist (test password, listen settings, and staging folder completely removed).
- **FAIL:** Either `RegistryKeyExists` or `StageDirExists` still returns `True`.
