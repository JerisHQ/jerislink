# JerisLink Windows Host — H7a Service and Per-Session Agent Hand-Test Runbook

> **H7b builds:** the agent now follows the input desktop by default (`agent.desktop_gate on mode=follow`): UAC prompts, the lock screen and the sign-in screen are shown and driven from the viewer, and the `desktop.gate` lines read `desktop.gate mode=follow input_desktop=<name> capture=on input=<on|await_frame|user_only|settle|dropped> clipboard=<on|paused> …`. The gate checks in this runbook (Steps 3.4, 4.6, 4.7) expect the H7a gate: before running them on an H7b build, set `HKLM\SOFTWARE\Jeris\JerisLinkHost` `SecureDesktop` (`REG_SZ`) to `pause` and restart the service, then check `agent.desktop_gate on mode=pause`. In pause mode the lines are as written here; H7b also pauses the clipboard, file-paste landing and folder opening while the gate is closed, in both modes (USAGE.md section 2a).

This runbook guides a tester through verifying **H7a** (PR `#102`, branch `feat/h7a-service-agent`, head `8bf27ff`, in full `8bf27ff91564f55ba357198fcc6491a4b1b58c0d`) on a disposable Windows 10/11 x64 machine or VM, with a second Windows machine as the viewer. It is self-contained: you do not need to read the source code to run it. A tester with only an elevated remote shell on both machines (for example OpenSSH) can run every step; the console work goes through a helper script (Step 1.4). Steps marked **[Hand test]** are left for a person at the two consoles and are recorded as `Not run (hand test)` when nobody does them.

## Scope: What H7a Does and Does Not Include

H7 is split into three phases. **Only H7a is in this build:**

- **In H7a (this build):**
  - `JerisLinkHost.exe --service [host options]` runs as a Windows service (`JerisLinkHost`, `LocalSystem`, Session `0`) and **never listens on the network**.
  - The service spawns and supervises one **agent** (`JerisLinkHost.exe --agent [host options]`, the host itself, running as `NT AUTHORITY\SYSTEM`) in the active console session on `WinSta0\Default`, created inside its own Windows Job Object (`KILL_ON_JOB_CLOSE`) so the agent ends whenever the service stops.
  - Normal-desktop gate (`agent.desktop_gate on`): capture hands out frames and viewer input reaches Windows only while the session is unlocked **and** the active input desktop is the user's own (`Default`). On UAC prompts and the sign-in screen (`Winlogon`), and for as long as the session is locked, capture pauses (viewer stays frozen on the last normal-desktop frame) and viewer input is dropped (`desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=0` -> `desktop.gate input_desktop=Default capture=on input=on locked=0`). The lock state comes from Windows itself (`WTSQuerySessionInformationW`, `WTSSessionInfoEx`, asked at start, at each desktop change and at least every 250 ms, plus the session's lock and unlock events); the desktop's name alone cannot tell it, because on Windows 11 the lock screen shows on `Default` again about a second after the lock. A session whose state cannot be read counts as locked. The gate fails closed: it stays closed until the agent gets the session's lock and unlock events (it logs `desktop.lock events=on`, then `desktop.lock start locked=<0|1|unknown> lock_screen=<0|1|unknown>`, once at start; `desktop.lock events=off err=<n>`, or `events=off ended=1 err=<n>` later, keeps it closed until the agent restarts, and `events=pending` means registering took more than 5 s); a lock event (`desktop.lock event=7`) keeps it closed, whatever the session answers, until an unlock event (`event=8`); and after any change of the input desktop the user's own desktop must stay for 1 s before it opens again. Each time it asks the session's state it also looks for the lock screen itself: while `LogonUI.exe` (the lock and sign-in screens) runs in the agent's session, or when the session's processes cannot be listed, the gate stays closed (`why=lock_screen`, `lock_screen_unknown`), so a lock whose event has not come yet, while Windows still answers unlocked, keeps it closed too. Each frame is checked against the gate once more as it is handed out: one grabbed before the gate closed is dropped, never handed out later. The agent logs a `desktop.gate input_desktop=<name> capture=<on|paused> input=<on|dropped> locked=<0|1|unknown> why=<reason> capture_total=<n> capture_last=<time|none> lock_screen=<0|1|unknown>` line at each change: `why=open` when open, else `events_pending`, `events_off`, `lock_event`, `not_asked`, `locked`, `unknown`, `lock_screen`, `lock_screen_unknown`, `desktop` or `settle`; `capture_total` counts the frames handed out since the agent started (each `stats` line ends with it too) `capture_last` is when the last one went out (local time), and `lock_screen` is whether `LogonUI.exe` ran in the session (`unknown`: its processes could not be listed). An agent that has only seen the unlocked `Default` desktop writes no `desktop.gate` line. The `desktop.gate` lines this runbook expects show only the part up to `locked=`: any `why=` but `open` is a closed gate.
  - Session following: on logon, logoff, user switch, or a remote session taking the console, the service terminates the old agent and immediately starts a new agent for the new console session/user. At the sign-in screen (no user logged on), the agent runs without a user context: file transfers are refused and Explorer `Send to` is disabled.
  - Restart policy: configuration/settings exits (`64` bad options, `77` not elevated, `78` no password or invalid listen settings) retry every **30 s** (logged once per exit code, then every 10 minutes). All other exits (crashes, killed process, bind failure `2`) back off exponentially: **1, 2, 4, 8, 16, 32, 60 s**, resetting back to **1 s** once an agent stays alive for at least **60 s**.
  - Install-time and startup guards: `host-service-dev.ps1 -Install` runs `JerisLinkHost.exe --check-service-path` on the path it will register, before it writes anything or calls `New-Service`. The check walks the path as written, from the drive root down, refuses any reparse point (junction, symbolic link or mount point) on the way, and refuses any folder or file that anyone other than `SYSTEM`, `Administrators`, or `TrustedInstaller` may change (the script then writes nothing and registers no service). The script registers the `JerisLinkHost` Application event source. The service repeats the same checks at start on the path the service control manager started: invalid/non-serving host options (service-specific exit code `1`), unsafe path (exit code `2`), not running as `LocalSystem` (exit code `3`), or service setup failure (exit code `4`), writing the reason to the Windows **Application** event log (provider `JerisLinkHost`, Event ID `1`).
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
| `<viewer-machine>` | A second Windows 10/11 x64 machine or VM on the same tailnet that runs the JerisLink viewer (`Jerislink.exe`) built from the same head |
| `<test-admin>` | Non-built-in local Administrator account on `<test-host>` (UAC split-admin) |
| `<test-user>` | Standard (non-administrator) local account on `<test-host>` |
| `<tailnet-ip>` | `<test-host>`'s Tailscale IPv4 address (`100.64.0.0/10`) |
| `<test-password>` | Throwaway test password (`>= 10` characters, at least 1 uppercase `A-Z`, 1 lowercase `a-z`, and 1 symbol, e.g. `H7aTest!Pass1`) |

## Assumptions

- **CI artifacts:** On head `8bf27ff`, the `windows-host` workflow artifact (`jerislink-windows-host-h5-unsigned`) packages both `JerisLinkHost.exe` and `host-service-dev.ps1` at the top of one zip. `JerisLinkHostAuthTest.exe` is not included. The viewer comes from the `windows` workflow run on the same head (artifact `jerislink-windows-unsigned`, `Jerislink.exe` at the top of the zip). Downloading workflow artifacts from GitHub needs a signed-in GitHub account.
- **Console helper:** `h7a-console.ps1` (Step 1.4, pinned by commit and SHA-256) does everything that needs a desktop: it runs itself inside the console session through a temporary scheduled task, as the user signed in there, and returns the result to the remote shell. It sets the password through the real settings window, starts and drives the viewer on `<viewer-machine>`, takes screenshots, and moves the `<test-host>` console to the sign-in screen (a real sign-out), the lock screen (with Step 4.7's test picture running, the picture makes that lock call itself, so no new window comes up over it), and a UAC prompt. To sign an account in again it arms one automatic sign-in and restarts `<test-host>` (Step 3.5): it asks for that account's password once in the remote shell (not shown, kept in memory only, never written to disk), and nobody types at a console.
- **Both consoles:** Before Step 1.4, `<test-admin>` is signed in at `<test-host>`'s console, and a user is signed in at `<viewer-machine>`'s console, both `Active` and unlocked. Nobody else uses either console during the test (the helper types and clicks there).
- **Restarts:** Steps 3.5 and 4.7 restart `<test-host>` three times, and Step 4.7R (repeated locks, runs `R1`–`R10`) ten more: 13 restarts in all (3 when a person at the console unlocks each repeated lock instead: runs `U1`–`U10`). The remote shell to `<test-host>` must come back by itself after a restart (for example the OpenSSH server service set to start automatically), and the host service starts with Windows.
- **Evidence:** Screenshots and picture grids from `<viewer-machine>` are the evidence for what the viewer showed; host logs alone never prove the gate. When a step cannot get that evidence, record **`Not verified`** with the reason, never `PASS`.
- **Grading:** Steps `4.1–4.5` are **Observe and Record**. Steps `3.4` (sign-in screen), `4.6` (UAC), and `4.7` (lock screen, with `4.7K`, key counting checked first, `4.7R` and the [Hand test] `4.7RH`: repeated locks) are strict **PASS / FAIL / Not verified** checks of the normal-desktop gate. Step `4.7P` (a read-only probe, only on a disposable test VM) is optional and **Observe and Record**.

## Who Runs What

| Steps | Runner | What is needed |
| --- | --- | --- |
| `1.1–1.3`, `2.1–2.2`, `3.1`, `3.3`, `3.6`, `3.7a–3.7d`, `6.2–6.3` | **Bot** | Elevated PowerShell on `<test-host>` (a remote shell is fine). |
| `1.4`, `3.2`, `3.4`, `3.5`, `4.1–4.7`, `5.1`, `6.1` | **Bot**, with the console helper on both machines | Elevated remote shells on `<test-host>` and `<viewer-machine>`, both consoles signed in (see Assumptions). |
| Sub-steps marked **[Hand test]** in `3.2`, `3.4`, `3.5`, `4.1–4.7` | **Person** at both consoles | Things the helper does not do: the settings window by hand, judging picture smoothness, a sign-out from the Start menu, a typed sign-in and a user switch, cursor shape, drag and drop, Explorer menus, listening to audio, clicking **No** on UAC, `Win+L` and unlocking with the password. |
| `4.7K` (key counting checked on the machine before 4.7R: no lock, no restart) | **Bot**, with the console helper on both machines | As for `4.1–4.7`. |
| `4.7R` (repeated locks, 10 runs: 5 with the picture held still around the lock call, 5 with it moving; the viewer types all through each lock) | **Bot**, with the console helper on both machines | As for `4.1–4.7`; `<test-host>` restarts once a run (`R1`–`R10`). The Bot cannot unlock: each run ends with a restart and one automatic sign-in. When a **Person** at `<test-host>`'s console unlocks each run with the password, the ten runs may be made in one session instead (`U1`–`U10`, recorded apart). |
| `4.7RH` (`Win+L` five times, unlock with the password, picture and input checked after each unlock) | **Person** at `<test-host>`'s console (the helper lines before and after each lock: Bot or Person) | Someone at the console who knows `<test-admin>`'s password. |
| `4.7P` (optional read-only probe) | **Bot**, only on a disposable test VM | Internet access to download Sysinternals PsExec, and nobody using the VM. |

---

## 1. Prerequisites, Build Unpacking, and Test Password Setup

### Step 1.1 — Verify Accounts, Console Sessions, Tailnet, and Clean Starting State

**Prerequisites on `<test-host>`:**

- Disposable Windows 10 or Windows 11 x64 machine or VM (unsigned dev build; SmartScreen or antivirus may warn).
- Local accounts: `<test-admin>` (non-built-in member of `Administrators`, with default UAC enabled so Explorer runs unelevated and UAC prompts on the secure desktop) and `<test-user>` (standard user in `Users`), besides the built-in `Administrator`.
- Signed in to the **console session** (hypervisor/VM console or local keyboard/screen) as `<test-admin>`, `Active` and unlocked.
  - *Why console matters:* The service tracks the active **console** session (`WTSGetActiveConsoleSessionId`), not RDP sessions. If you connect to `<test-host>` over RDP, `query user` will show your session on `rdp-tcp#...` rather than `console`, and console-session tests (sign-out, user switch, UAC, lock screen) will not behave the same way. Do not use RDP into either machine during the test.
  - *If `<test-host>` has no physical screen:* DXGI Desktop Duplication (DDA) may fail to open without an attached display and fall back to GDI under the default `--capture auto`; record what you observe in Step 4.1.
- An **elevated PowerShell** (Windows PowerShell 5.1 or PowerShell 7+): either one opened at the console with **Run as administrator**, or an elevated remote shell (for example OpenSSH signed in as an administrator). A remote shell runs outside the console session; everything that needs the console goes through the helper (Step 1.4).
- Tailscale connected, with a `100.64.0.0/10` IPv4 address (`<tailnet-ip>`).

**Prerequisites on `<viewer-machine>`:**

- Windows 10 or 11 x64, Tailscale connected to the same tailnet as `<test-host>`.
- A user signed in at its console, `Active` and unlocked, and nobody using that console during the test.
- No other JerisLink viewer connected from this machine (UDP port `38402` free).
- An elevated remote shell (or an elevated PowerShell at its console).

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

# Tailscale IPv4 (100.64.0.0/10)
Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -like '100.*' } | Select-Object InterfaceAlias, IPAddress
```

Run this in your elevated PowerShell on `<viewer-machine>`:

```powershell
([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
query user
Get-CimInstance Win32_OperatingSystem | Select-Object Caption, Version, BuildNumber
Write-Host 'UDP 38402 (expect nothing):'
Get-NetUDPEndpoint -LocalPort 38402 -ErrorAction SilentlyContinue
& "$env:ProgramFiles\Tailscale\tailscale.exe" ping -c 2 '<tailnet-ip>'
```

**What to look for:**
- Elevation check returns `True` on both machines.
- `query user` on `<test-host>` shows `<test-admin>` on `SESSIONNAME = console` with `STATE = Active` and `ID` > `0`; on `<viewer-machine>`, the signed-in user is on `console` and `Active`.
- `Get-Service -Name JerisLinkHost` returns nothing.
- `Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost'` returns `False` (if `True`, remove it first so Step 3.1 starts with no password: `Remove-Item -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Recurse -Force`).
- `<test-host>` has a `100.x.y.z` address in `100.64.0.0/10`; note it as `<tailnet-ip>`. `<viewer-machine>` reaches it (`tailscale ping` prints `pong from ...`; it does not depend on the Windows firewall).
- Nothing uses UDP `38402` on `<viewer-machine>`.

**PASS / FAIL:**
- **PASS:** Elevated is `True` on both machines, `<test-admin>` is active in `<test-host>`'s console session (`ID > 0`), `<test-user>` is enabled, a user is active at `<viewer-machine>`'s console, no `JerisLinkHost` service exists, `HKLM:\SOFTWARE\Jeris\JerisLinkHost` does not exist, `<viewer-machine>` reaches `<tailnet-ip>`, and UDP `38402` is free on `<viewer-machine>`.
- **FAIL:** Any precondition above cannot be met (fix before proceeding).

---

### Step 1.2 — Download and Unpack the Build and Dev Script into a Protected Staging Folder

1. On GitHub, open the **`windows-host`** workflow run for PR `#102` head (`8bf27ff` on branch `feat/h7a-service-agent`) and download the CI artifact zip named **`jerislink-windows-host-h5-unsigned`** to your normal Downloads folder (e.g., `$env:USERPROFILE\Downloads\jerislink-windows-host-h5-unsigned.zip`).
   - On head `8bf27ff`, this single zip contains **both `JerisLinkHost.exe` and `host-service-dev.ps1`** at the top of the archive (no separate script download is needed). It still does **not** contain `JerisLinkHostAuthTest.exe`.
   - **Do not unpack directly under `C:\`** (folders created under `C:\` inherit `Authenticated Users` Modify, allowing a standard user to tamper with scripts or binaries run elevated). Stage inside a fresh folder under `%ProgramFiles%` (`$env:ProgramFiles\JerisLinkHostStage`), where only `SYSTEM`, `Administrators`, and `TrustedInstaller` can write.

In elevated PowerShell, (a) create `$env:ProgramFiles\JerisLinkHostStage` fresh and check it, (b) copy the zip in and check again **before** unpacking, (c) unpack and check again **before** anything in it runs, then unblock the files and record the SHA-256 of `JerisLinkHost.exe` (`-Scope Process` allows running the dev script in this PowerShell window only and does not change persistent machine policy).

`Assert-SafeStage` is an allow-list: it refuses (throws `stage UNSAFE: ...`) when the folder, or **anything in it** (folders and files), is a link (reparse point: junction, symbolic link or mount point), is owned by anyone other than `SYSTEM`, `Administrators` or `TrustedInstaller`, or has an `Allow` entry that lets **any** other account or group change it (inherit-only entries included; `CREATOR OWNER` is skipped because the owner check covers it). It also refuses when a folder above it is a link, or (below the drive root) fails the same owner and entry check. The same function is used on `<viewer-machine>` in Step 1.4, and the helper repeats the check on its own folder at every run (`stage-check`).

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$ZipDownload = Join-Path $env:USERPROFILE 'Downloads\jerislink-windows-host-h5-unsigned.zip'
$StageDir    = Join-Path $env:ProgramFiles 'JerisLinkHostStage'

# Refuses (throws) unless every folder above $Dir is not a link (reparse point), and $Dir and
# everything in it, folders and files: is not a link, is owned by SYSTEM, Administrators or
# TrustedInstaller, and has no Allow entry that lets ANY other account or group change it
# (inherit-only entries count too; CREATOR OWNER becomes the owner of each new item, checked there).
# The folders above it, below the drive root, pass the same owner and entry check.
function Assert-SafeStage([string]$Dir) {
    $trusted = 'S-1-5-18', 'S-1-5-32-544', 'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'
    # write/append data, write EA, delete child, write attributes, delete, change permissions,
    # take ownership, GENERIC_ALL, GENERIC_WRITE (also matches Write, Modify, FullControl)
    $writeMask = [int64]0x500D0156
    function Get-Problem([string]$p) {
        $i = Get-Item -LiteralPath $p -Force
        if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { return "$p is a link (reparse point)" }
        $acl = Get-Acl -LiteralPath $p
        $owner = $acl.GetOwner([Security.Principal.SecurityIdentifier]).Value
        if ($trusted -notcontains $owner) { return "$p is owned by $owner" }
        foreach ($a in $acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])) {
            $sid = $a.IdentityReference.Value
            if ($a.AccessControlType -ne 'Allow' -or $trusted -contains $sid -or $sid -eq 'S-1-3-0') { continue }
            if (([int64]$a.FileSystemRights -band $writeMask) -ne 0) { return "$p`: $sid may change it ($($a.FileSystemRights))" }
        }
    }
    $full = [IO.Path]::GetFullPath($Dir)
    for ($p = Split-Path -Parent $full; $p; $p = Split-Path -Parent $p) {
        if ((Get-Item -LiteralPath $p -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "stage UNSAFE: $p is a link (reparse point)" }
        if (Split-Path -Parent $p) { $bad = Get-Problem $p; if ($bad) { throw "stage UNSAFE: $bad" } }
    }
    $todo = New-Object 'Collections.Generic.Queue[string]'
    $todo.Enqueue($full); $n = 0
    while ($todo.Count) {
        $x = $todo.Dequeue(); $n++
        $bad = Get-Problem $x
        if ($bad) { throw "stage UNSAFE: $bad" }
        if ((Get-Item -LiteralPath $x -Force).PSIsContainer) { foreach ($c in @(Get-ChildItem -LiteralPath $x -Force)) { $todo.Enqueue($c.FullName) } }
    }
    Write-Host "stage ok: $full items=$n"
}

# (a) A fresh folder under %ProgramFiles%, checked while it is empty
if (Test-Path -LiteralPath $StageDir) { Remove-Item -LiteralPath $StageDir -Recurse -Force }
New-Item -ItemType Directory -Path $StageDir | Out-Null
Assert-SafeStage $StageDir

# (b) Copy (do not Move: a copy takes the folder's access list), check before unpacking
$StageZip    = Join-Path $StageDir 'jerislink-windows-host-h5-unsigned.zip'
$StageExe    = Join-Path $StageDir 'JerisLinkHost.exe'
$StageScript = Join-Path $StageDir 'host-service-dev.ps1'
Copy-Item -LiteralPath $ZipDownload -Destination $StageZip -Force
Assert-SafeStage $StageDir

# (c) Unpack, check everything before it runs
Expand-Archive -LiteralPath $StageZip -DestinationPath $StageDir -Force
Assert-SafeStage $StageDir

Unblock-File -LiteralPath $StageExe -ErrorAction SilentlyContinue
Unblock-File -LiteralPath $StageScript -ErrorAction SilentlyContinue

Get-ChildItem -LiteralPath $StageDir | Select-Object Name, Length
Get-FileHash -LiteralPath $StageExe -Algorithm SHA256
```

**What to look for:**
- Three `stage ok: C:\Program Files\JerisLinkHostStage items=<n>` lines: `items=1` (the empty folder), `items=2` (with the zip), and `items=4` after unpacking (folder, zip, `JerisLinkHost.exe`, `host-service-dev.ps1`). No `stage UNSAFE:` error.
- Both `JerisLinkHost.exe` and `host-service-dev.ps1` exist in `C:\Program Files\JerisLinkHostStage\` with non-zero sizes.
- Record the SHA-256 hash of `JerisLinkHost.exe` for Section 5.

**PASS / FAIL:**
- **PASS:** All three `Assert-SafeStage` calls print `stage ok`; both files exist in `C:\Program Files\JerisLinkHostStage\` and are unblocked.
- **FAIL:** Any `stage UNSAFE:` error (stop: do not run anything from the folder), or either file is missing or cannot be unpacked.

---

### Step 1.3 — How to Give the Host a Test Password (Read Now; Do Not Set Until Step 3.2)

**Do not set a password yet.** Step 3.1 verifies the no-password behaviour first; you will set the password in Step 3.2.

There are three ways a password can be set; only the first two are used in this runbook:

1. **The settings window, through the console helper (bot, Step 3.2):**
   - `h7a-console.ps1 password-set` (Step 1.4) opens `"$env:ProgramFiles\JerisLinkHostDev\JerisLinkHost.exe" --connection-settings` elevated in the console session, types the stored test password into both password boxes, presses the set button, takes a screenshot, and closes the window. It is the same window and the same code path a person uses.
   - It runs elevated as the console user, so `<test-admin>` must be the one signed in at the console. With a standard user there, it prints `error=no_result task_result=0x8007010b` and the helper removes that run.
2. **The settings window by hand ([Hand test] in Step 3.2):**
   - Run the same command in an elevated PowerShell at the console.
   - The window labels are in Traditional Chinese: **密碼** (Password), **白名單** (Whitelist), **黑名單** (Blacklist), **主題** (Theme).
   - Enter `<test-password>` twice (`>= 10` characters, at least one uppercase `A-Z`, one lowercase `a-z`, and one symbol) and save. There is **no** "clear password" button in the UI; Section 6 removes the test password by deleting the registry key.
3. **How CI does it (`JerisLinkHostAuthTest.exe --ci-host-password`) — TEST / CI ONLY, not used here:**
   - The `windows-host` CI workflow uses a separate test binary (`JerisLinkHostAuthTest.exe --ci-host-password set` with `$env:CI = 'true'` and `$env:JLH_CI_PASSWORD = '<password>'`, elevated, and `--ci-host-password clear` to delete `HKLM\SOFTWARE\Jeris\JerisLinkHost`).
   - It refuses to run unless `CI=true` is set in the environment and the shell is elevated (exits `2` otherwise), and it is **not included** in the artifact zip.
   - `--ci-host-password set` also writes `ListenMode = loopback` (`127.0.0.1` only) to `HKLM\SOFTWARE\Jeris\JerisLinkHost`. That stops `<viewer-machine>` from connecting over Tailscale, so Steps 3.4, 3.5, and Section 4 could only be recorded as `Not verified`.

**PASS / FAIL:**
- **PASS:** You confirmed no password is set yet (`Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost'` is `False`).
- **FAIL:** N/A (informational gate; ensure the registry key is absent before Step 2.1).

---

### Step 1.4 — Stage the Console Helper on Both Machines and the Viewer on `<viewer-machine>`

The helper is `personal/windows-host/docs/h7a-console.ps1` in this repository, pinned here by commit and SHA-256. At every run it checks its own folder and everything in it with the same rule as `Assert-SafeStage` (Step 1.2) and refuses to run otherwise (`refusing to run: ...`), so it goes into the protected staging folder of each machine. Its output lines start with `h7a.<action>`; a line with `error=` means the action did not do what it says. Files it makes go to `%ProgramData%\JerisLinkH7aTest`, which only `SYSTEM` and `Administrators` may change (the console user cannot write any of it); the test files of `make-file` (Step 4.5) go to `%ProgramData%\JerisLinkH7aFiles`, which only `SYSTEM` and `Administrators` may change and the console user may read (the host reads a file to send with the user's own unelevated rights, which must open every folder from the drive down, and `JerisLinkH7aTest` does not let them); each console run gets its own folder in `runs` with its own access list, removed when the run ends. `-Out <path>` copies a screenshot or grid to your evidence folder. `gate` reads `host.log` only from the running agent's own `agent.identity` line on (its last one, written after the agent started and naming the agent's session), so lines of an earlier agent never count; `error=no_identity` means that line is not there yet: run `gate` again after a few seconds. Its lines are supporting only: the viewer's picture and `input-log` are the evidence.

Every helper block in this runbook starts by setting `$H` (and `$Ev`, the evidence folder), so each block also works in a new remote shell.

**On `<test-host>`** (after Step 1.2 made and checked `%ProgramFiles%\JerisLinkHostStage`):

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$HelperUrl = 'https://raw.githubusercontent.com/JerisHQ/jerislink/c9f7e5997ce216e5ceb827a168083051c6908acd/personal/windows-host/docs/h7a-console.ps1'
$HelperSha = 'eb0d4a382bd7cdcc0628ea07412460524bf374e1aa10f919a3e7ec529c0a29b0'

Invoke-WebRequest -UseBasicParsing -Uri $HelperUrl -OutFile $H
$got = (Get-FileHash -LiteralPath $H -Algorithm SHA256).Hash
if ($got -ne $HelperSha) { Remove-Item -LiteralPath $H -Force; throw "h7a-console.ps1 SHA-256 $got, want $HelperSha" }
Write-Host "helper SHA-256 ok: $got"

& $H stage-check
& $H prepare
$St = @(& $H status)
$St
# The automatic sign-in as it is before the test, kept for Step 6.1 (none of this helper's own may be left)
$Before = @($St | Where-Object { $_ -match '^h7a\.status autologon ' })
if ($Before.Count -ne 1 -or $Before[0] -notmatch ' off_task=0 marker=0$' -or $Before[0] -match '=error') { throw "no clean h7a.status autologon line to keep for Step 6.1: $Before" }
New-Item -ItemType Directory -Force -Path 'C:\h7a-evidence' | Out-Null
Set-Content -LiteralPath 'C:\h7a-evidence\1.4-autologon-before.txt' -Value $Before[0] -Encoding UTF8
```

*(No internet on the machine: copy `h7a-console.ps1` from a checkout of commit `c9f7e59` into the same folder instead, and keep the SHA-256 check.)*

**On `<viewer-machine>`:** download the `jerislink-windows-unsigned` artifact of the `windows` workflow run for the same PR `#102` head (`8bf27ff`), then make a fresh protected staging folder, put the helper and the viewer in it, and record the viewer's SHA-256. First paste the `function Assert-SafeStage { ... }` part of the Step 1.2 block into this shell: the block below stops if it is missing, and runs it on the empty folder, before unpacking and after unpacking, like Step 1.2.

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$ZipDownload = Join-Path $env:USERPROFILE 'Downloads\jerislink-windows-unsigned.zip'   # where you saved the artifact
$VStage = Join-Path $env:ProgramFiles 'JerisLinkViewerStage'
$H = Join-Path $VStage 'h7a-console.ps1'
$HelperUrl = 'https://raw.githubusercontent.com/JerisHQ/jerislink/c9f7e5997ce216e5ceb827a168083051c6908acd/personal/windows-host/docs/h7a-console.ps1'
$HelperSha = 'eb0d4a382bd7cdcc0628ea07412460524bf374e1aa10f919a3e7ec529c0a29b0'
if (-not (Get-Command Assert-SafeStage -ErrorAction SilentlyContinue)) { throw 'paste the Assert-SafeStage function from Step 1.2 first' }

# A fresh folder under %ProgramFiles%: only SYSTEM, Administrators and TrustedInstaller may write
if (Test-Path -LiteralPath $VStage) { Remove-Item -LiteralPath $VStage -Recurse -Force }
New-Item -ItemType Directory -Path $VStage | Out-Null
Assert-SafeStage $VStage

Invoke-WebRequest -UseBasicParsing -Uri $HelperUrl -OutFile $H
$got = (Get-FileHash -LiteralPath $H -Algorithm SHA256).Hash
if ($got -ne $HelperSha) { Remove-Item -LiteralPath $H -Force; throw "h7a-console.ps1 SHA-256 $got, want $HelperSha" }
Write-Host "helper SHA-256 ok: $got"

$VZip = Join-Path $VStage 'jerislink-windows-unsigned.zip'
Copy-Item -LiteralPath $ZipDownload -Destination $VZip -Force
Assert-SafeStage $VStage   # before unpacking
Expand-Archive -LiteralPath $VZip -DestinationPath $VStage -Force
Assert-SafeStage $VStage   # after unpacking, before anything in it runs
Unblock-File -LiteralPath (Join-Path $VStage 'Jerislink.exe')
Get-FileHash -LiteralPath (Join-Path $VStage 'Jerislink.exe') -Algorithm SHA256

New-Item -ItemType Directory -Force -Path 'C:\h7a-evidence\viewer' | Out-Null
& $H stage-check
& $H prepare
$St = @(& $H status)
$St
# The automatic sign-in as it is before the test, kept for Step 6.1 (none of this helper's own may be left)
$Before = @($St | Where-Object { $_ -match '^h7a\.status autologon ' })
if ($Before.Count -ne 1 -or $Before[0] -notmatch ' off_task=0 marker=0$' -or $Before[0] -match '=error') { throw "no clean h7a.status autologon line to keep for Step 6.1: $Before" }
Set-Content -LiteralPath 'C:\h7a-evidence\viewer\1.4-autologon-before.txt' -Value $Before[0] -Encoding UTF8
```

**What to look for:**
- `helper SHA-256 ok:` on both machines.
- On `<viewer-machine>`: three `stage ok: C:\Program Files\JerisLinkViewerStage items=<n>` lines and no `stage UNSAFE:` error. `Jerislink.exe` exists; record its SHA-256 for Section 5.
- `h7a.stage-check ok dir=<staging folder> items=<n>` on both machines.
- `h7a.prepare root=C:\ProgramData\JerisLinkH7aTest console_user=<user> sid=<sid>` on both machines (on `<test-host>`, the user is `<test-admin>`), then five `h7a.prepare acl path=...` lines, also on a machine where the helper never ran (`prepare` makes all five folders): one `owner=S-1-5-32-544 protected=1 aces=S-1-5-18:Allow:FullControl,S-1-5-32-544:Allow:FullControl` line for the root and each of `out`, `secret` and `runs`, where nobody else has any entry; and for `path=C:\ProgramData\JerisLinkH7aFiles` the same two entries plus `<sid>:Allow:ReadAndExecute+Synchronize`, the console user's (`sid=` above), who may read the test files `make-file` puts there in Step 4.5 but not change them. (Earlier versions of the helper kept them in `JerisLinkH7aTest\files`; `prepare` deletes that folder.) `prepare` makes `JerisLinkH7aTest` and `JerisLinkH7aFiles` with their access lists in the same step, and reuses one that is already there only when it is a folder and no link, owned by `SYSTEM`, `Administrators` or `TrustedInstaller`, with a protected access list, no inherited entry and no entry that lets anyone else change it; a folder inside `JerisLinkH7aFiles` must pass the same check, and everything in it, before it is removed. If `prepare` stops with `...<reason>; delete it, then run prepare again` (`JerisLinkH7aFiles`), `...<reason>; delete C:\ProgramData\JerisLinkH7aTest, then run prepare again` or `...<reason>; delete <path> by hand`, where `<reason>` is for example `is a link (reparse point)`, `is owned by <sid>`, `<sid> has <rights>`, `takes entries from its parent folder (access list not protected)` or `has an inherited entry for <sid>`, someone else made or changed that folder (every user may make folders in `%ProgramData%`): record it, delete it as an administrator (for a link, the link itself, not what it points to), and run `prepare` again.
- `h7a.status console_session=<S> state=Active console_user=<user> logonui=0 consent=0` on both machines.
- `h7a.status autologon auto_admin_logon=... default_user=... autologon_count=... default_password=... lsa_secret=... off_task=0 marker=0` on both machines. The block keeps it in `C:\h7a-evidence\1.4-autologon-before.txt` (`<test-host>`) or `C:\h7a-evidence\viewer\1.4-autologon-before.txt` (`<viewer-machine>`): Step 6.1 compares the automatic sign-in with it, field by field, before anything is deleted, and, where it shows one set up before the test, also the account it signs in (`default_user`, which must name both parts, `<domain>\<user>`, in both lines). On `<test-host>` it must show none (`auto_admin_logon=0` or `absent`, `autologon_count=absent`, `default_password=absent`, `lsa_secret=absent`): Step 3.5's `autologon` refuses to work over one. If the block stops with `no clean h7a.status autologon line`, a task or record of an earlier run of this helper is left (`off_task=1` or `marker=1`) or the stored password could not be read (`lsa_secret=error<n>`): stop, and clear the earlier run first (its Step 6.1).
- On `<viewer-machine>`: `h7a.status udp38402_in_use=0`.
- No `refusing to run` error (the helper's own check of its folder).

**PASS / FAIL:**
- **PASS:** Helper SHA-256 matches on both machines, every `Assert-SafeStage` and `stage-check` prints `ok`, `prepare` lists all five folders with only `SYSTEM` and `Administrators` on them (and the console user's `ReadAndExecute` on `JerisLinkH7aFiles`), `prepare` and `status` run on both without an error, both consoles are `Active` with `logonui=0`, `Jerislink.exe` is staged with its SHA-256 recorded, and UDP `38402` is free on `<viewer-machine>`.
- **FAIL:** SHA-256 mismatch, a `stage UNSAFE:` error, the helper refuses to run, a console is not `Active` or shows `logonui=1`, or the viewer zip has no `Jerislink.exe`.

---

### Step 1.5 — Turn Off the Privacy Settings Page of a First Sign-In on `<test-host>`

On a first sign-in, Windows 11 may show a full-screen "Choose privacy settings for your device" page above the user's desktop. It stays in front of the helper's test picture, so the viewer's input in Steps 3.4, 4.2, 4.6 and 4.7 would go to that page, not to the picture. The machine policy `DisablePrivacyExperience` (Group Policy: *Computer Configuration -> Administrative Templates -> Windows Components -> OOBE -> Don't launch privacy settings experience on user logon*) stops it. This step records the value before the test (Step 6.3 puts it back), sets it to `1`, and checks that the test picture comes to the front.

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
# One statement: an error anywhere in it stops it before the policy changes
& {
    # First run of this step: leave $Run empty. Again after the restart below: the PrivacyRun the first run printed.
    $Run = ''
    $k = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\OOBE'
    $OpenFile = 'C:\h7a-evidence\1.5-privacy-open.txt'   # names the run whose change Step 6.3 has not put back yet
    if (-not $Run) {
        if (Test-Path -LiteralPath $OpenFile) { throw "run '$(Get-Content -LiteralPath $OpenFile)' set this policy and its Step 6.3 has not put it back: if this is that run, after its restart, set `$Run to it; else run that run's Step 6.3 first" }
        $Run = Get-Date -Format 'yyyyMMdd-HHmmss'
        $BeforeFile = "C:\h7a-evidence\1.5-privacy-before-$Run.txt"
        # The value before the test, read and saved before anything changes
        $KeyBefore = [int](Test-Path -LiteralPath $k)
        $ValBefore = 'absent'
        if ($KeyBefore) {
            $p = Get-ItemProperty -LiteralPath $k -ErrorAction Stop
            if ($p.PSObject.Properties['DisablePrivacyExperience']) { $ValBefore = [string][int]$p.DisablePrivacyExperience }
        }
        $Line = "key=$KeyBefore value=$ValBefore"
        New-Item -ItemType File -Path $BeforeFile -Value $Line -ErrorAction Stop | Out-Null   # never over another file
        $Saved = @(Get-Content -LiteralPath $BeforeFile -ErrorAction Stop)
        if ($Saved.Count -ne 1 -or $Saved[0] -ne $Line) { throw "$BeforeFile does not read back as '$Line': $Saved" }
        Set-Content -LiteralPath $OpenFile -Encoding UTF8 -Value $Run -ErrorAction Stop
    }
    if ($Run -notmatch '^\d{8}-\d{6}$') { throw "`$Run is the PrivacyRun the first run printed (yyyyMMdd-HHmmss), not '$Run'" }
    $BeforeFile = "C:\h7a-evidence\1.5-privacy-before-$Run.txt"
    # Only this run's own record counts, after the restart too
    $Open = @(Get-Content -LiteralPath $OpenFile -ErrorAction Stop)
    if ($Open.Count -ne 1 -or $Open[0] -ne $Run) { throw "$OpenFile names '$Open', not this run ($Run)" }
    $Saved = @(Get-Content -LiteralPath $BeforeFile -ErrorAction Stop)
    if ($Saved.Count -ne 1 -or $Saved[0] -notmatch '^key=([01]) value=(absent|-?\d+)$') { throw "$BeforeFile is not one 'key=<0|1> value=<absent|n>' line: $Saved" }
    "PrivacyRun = $Run"
    "PrivacyBefore = $($Saved[0])"
    # Only now, with the value before the test saved and read back, does the policy change
    if (-not (Test-Path -LiteralPath $k)) { New-Item -Path $k -Force -ErrorAction Stop | Out-Null }
    New-ItemProperty -LiteralPath $k -Name DisablePrivacyExperience -PropertyType DWord -Value 1 -Force -ErrorAction Stop | Out-Null
    "DisablePrivacyExperience = $((Get-ItemProperty -LiteralPath $k).DisablePrivacyExperience)"
}
& $H status
& $H input-target -Seconds 120
& $H shot -Out 'C:\h7a-evidence\1.5-host-front.png'
& $H input-target-stop
```

**What to look for:**
- `PrivacyRun = <run>` (`yyyyMMdd-HHmmss`, new at each first run of this step) and `PrivacyBefore = key=<0|1> value=<absent|n>`: what Step 6.3 puts back. The block reads the value before the test and saves it in `C:\h7a-evidence\1.5-privacy-before-<run>.txt`, reads that back, and names the run in `C:\h7a-evidence\1.5-privacy-open.txt`, all before it changes the policy; an error in any of that stops it with the policy unchanged. Keep both files: Step 6.3 reads the run from `1.5-privacy-open.txt` and only that run's baseline, and deletes `1.5-privacy-open.txt` once the value is back.
- If it stops with `run '<run>' set this policy and its Step 6.3 has not put it back`, an earlier test changed the policy and did not restore it: the value now is not the one before the tests. Run that test's Step 6.3 (or, if this is the same test after the restart below, set `$Run` as below), and do not delete the file to get past it.
- `DisablePrivacyExperience = 1`.
- `h7a.status console_session=<S> state=Active console_user=<test-host>\<test-admin> logonui=0 consent=0`.
- `h7a.input-target ready=1 ... target.ready screen=<W>x<H> session=<S> front=1`, and `1.5-host-front.png` shows the test picture's coloured pattern over the whole screen.
- **If it prints `front=0`, or the screenshot shows the privacy settings page (or any window) over the pattern:** the page is already open for this sign-in, and the policy applies only from the next one. Restart `<test-host>` with one automatic sign-in of `<test-admin>` as in Step 3.5 step 1 (`& $H autologon -User '<test-admin>' -Restart`, which asks once for the password and changes nothing if it is wrong; for `rolled_back=1` or a restart that does not happen, do what Step 3.5 step 1 says). Connect again after about 2 minutes, check the restart and that the automatic sign-in was cleared as in Step 3.5 step 2 (`status`: a later `boot=`, `console_user=<test-host>\<test-admin>`, and `autologon auto_admin_logon=0 ... autologon_count=absent default_password=absent lsa_secret=absent off_task=0 marker=0`; the newest `out\autologon-off-*.txt` with `cleared=1`), then run the block above again with `$Run = '<run>'`, the `PrivacyRun` its first run printed: it uses that run's saved value and reads no new one (the policy is already `1` by then), and it stops if `1.5-privacy-open.txt` names another run.

**PASS / FAIL:**
- **PASS:** `DisablePrivacyExperience = 1`, `front=1`, and the screenshot shows the full pattern.
- **FAIL (stop):** The value does not read back `1`, or `front=0` (or a window over the pattern) is still there after the restart. Do not start Section 2: record it in Section 5. This step has not been run on every Windows 11 build: if the policy does not stop the page on `<test-host>`'s build, record the build (`winver`) and the screenshot.

---

## 2. Install the Service and Verify Service / Agent Identity

### Step 2.1 — Install and Start the Service with the Dev Script

Check the staging folder again, then run the dev install script from your elevated PowerShell (in-process via `&`, so array parameters such as `-HostOptions` bind properly):

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
& "$env:ProgramFiles\JerisLinkHostStage\h7a-console.ps1" stage-check
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Install -Exe "$env:ProgramFiles\JerisLinkHostStage\JerisLinkHost.exe"
```

Then check status with the script:

```powershell
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Status
```

**What to look for:**
- `h7a.stage-check ok dir=C:\Program Files\JerisLinkHostStage items=<n>` before anything runs; with `refusing to run: ...` or any other error, stop (the staging folder or a file in it may be changed by someone else) and record FAIL.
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

### Step 3.2 — With a Password: Agent Starts, Stays Running, and Listens

1. Give both helpers the throwaway test password (kept with DPAPI for this machine only and never printed; the viewer helper types it into the viewer's launch screen in Step 3.4 and Section 4). `password-store` asks for it once (`Read-Host -AsSecureString`: not shown, kept in memory only) and has no plain-text password parameter. On `<test-host>`, set it through the settings window in the console session:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step3'
New-Item -ItemType Directory -Force -Path $Ev | Out-Null
& $H password-store   # asks once for <test-password> (not shown)
& $H password-set -Out "$Ev\3.2-password-set.png"
```

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
& $H password-store   # asks once for <test-password> (not shown)
```

   *(A shell that cannot answer a prompt passes `-SecurePassword` with a `SecureString` it builds in memory from its own secret store: `& $H password-store -SecurePassword $TestPassword`. Never put the password in a file, in a log, or in the command text, not even inside `ConvertTo-SecureString -AsPlainText`.)*

   Expected: `h7a.password-store stored=1 chars=<n>` on both machines; on `<test-host>`, `h7a.password-set password_status_set=1 password_status='狀態：已設定密碼' ... window_closed=1` and `h7a.password-set registry_password_set=1 shot=C:\h7a-evidence\step3\3.2-password-set.png`. The screenshot shows the settings window after the password was set.

   **[Hand test]:** At `<test-host>`'s console, run `& "$env:ProgramFiles\JerisLinkHostDev\JerisLinkHost.exe" --connection-settings` in an elevated PowerShell, type `<test-password>` in both password fields (**密碼**), save, check that the status line reads **狀態：已設定密碼**, and close the window. Same expected result as above.

   Do **not** set `ListenMode = loopback`: the viewer on `<viewer-machine>` must reach `<tailnet-ip>` in Steps 3.4, 3.5, and Section 4.

2. Wait up to **35 seconds** for the service's 30 s retry timer to spawn a new agent (do **not** restart the service manually — waiting verifies the 30 s retry picks up the new password automatically), then verify the live agent process, parent PID, session, logs, and sockets:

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
- TCP `38400` (`Listen`) and UDP `38412` are owned by the **agent's PID** (never the service's PID!), bound to `<tailnet-ip>`, **never** `0.0.0.0`.
- `host.log` shows (for this agent launch):
  - `agent.identity user=S-1-5-18 session=<S> console=<S> winsta=WinSta0 desktop=Default`
  - `agent.desktop_gate on`
  - `files.user_context token=session`
  - `files.ledger_key=machine` (or `files.ledger_key=machine made=first`)
  - `sendto.pipe=on err=0`
  - `listening control=tcp:<tailnet-ip>:38400 mrm1=udp:<tailnet-ip>:38412 video_to=<session viewer>:38402 mode=tailnet auth=password ...`

**PASS / FAIL:**
- **PASS:** Within 40 s of setting the password, exactly one agent runs as `NT AUTHORITY\SYSTEM` in `<test-admin>`'s console session with `ParentProcessId` equal to the service PID; the agent (not the service) listens on `<tailnet-ip>:38400` (TCP) and `<tailnet-ip>:38412` (UDP), never `0.0.0.0`; `host.log` contains `files.user_context token=session`, `sendto.pipe=on err=0`, and `listening ... auth=password`.
- **FAIL:** Agent fails to start or keeps exiting `78`, agent runs in Session `0` or under wrong owner/parent, service itself listens, listener binds `0.0.0.0`, or more than one agent runs.

---

### Step 3.3 — Killing the Agent: Restarted with Backoff (`1 s -> 2 s -> 4 s`) and 60 s Reset

> Runs unattended in the elevated PowerShell on `<test-host>` once Step 3.2 has set the password.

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
  *(Note: `code=` may be `1` or `4294967295` depending on PowerShell/.NET version; any exit other than `64`/`77`/`78` (`kind=config`) and `1073807364` (`kind=pending`, then decided within 10 s: `kind=session_end` for a sign-out, Step 3.4, `kind=identity_changed` for another logon in that session, or `kind=crash`) is `kind=crash`.)*
- Post-60 s kill in `service.log`:
  - `agent.exit pid=<P4> code=<C> kind=crash ran_ms=<R4 >= 60000> next_ms=1000` -> `agent.started pid=<P5> ...` (~1 s later)
- TCP `38400` is owned by `<P5>`.

**PASS / FAIL:**
- **PASS:** Three rapid kills produce `kind=crash` with `next_ms=1000`, `next_ms=2000`, `next_ms=4000` (each starting a new PID); after running `>= 60000` ms, the next kill resets to `next_ms=1000`; final agent listens on TCP `38400`.
- **FAIL:** Agent fails to restart, backoff does not double (`1000 -> 2000 -> 4000`), backoff does not reset to `1000` after `>= 60000` ms, or final agent does not listen.

---

### Step 3.4 — Sign-Out to the Sign-In Screen (`logon=none`): No-User Agent and Desktop Gate, Seen from a Live Viewer

The helper's `signout` signs `<test-admin>` out of the console: it calls `ExitWindowsEx` with `EWX_LOGOFF` inside `<test-admin>`'s own session (a user may always sign itself out; `tsdiscon`, `tscon`, and `logoff` do not support the console session, see References). The console then shows the Windows sign-in screen with nobody signed in, in a new console session, and the service sees `logon=user->none`. The viewer on `<viewer-machine>` must hold a live, authenticated connection to the new sign-in-screen agent while it tries to see and control that screen. **Without that viewer evidence, record `Not verified` — never `PASS` on host logs alone.**

Values you note and reuse below: `<W>` and `<H>` (host screen size), `<host-grid>` (host picture grid), `<S1>` (`<test-admin>`'s session), `<S2>` (the sign-in screen's session), `<BeforeAgentPid>`, `<ServiceLogLines>`, `<HostLogLines>`, and `<LastFailedLogon>`.

1. **`<test-host>`:** put the helper's test picture (a full-screen 8x6 pattern of strong colours with a text box) on `<test-admin>`'s desktop and record what the console shows:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step3'
& $H status
& $H input-target -Seconds 3600
& $H screen-grid -Out "$Ev\3.4-host-before-grid.txt"
& $H shot -Out "$Ev\3.4-host-before.png"
```

   Expected: `h7a.status console_session=<S1> state=Active console_user=<test-host>\<test-admin> logonui=0 consent=0`, `h7a.input-target ready=1 ... target.ready screen=<W>x<H> session=<S1> front=1`, `h7a.screen-grid screen=<W>x<H>`, and a `h7a.grid rect=0,0,<W>x<H> cells=...` line: note everything after `h7a.grid ` as `<host-grid>`. The screenshot shows the coloured pattern over the whole screen.

   **Front check, before anything else in Step 3.4:** `front=1` means the test picture took the foreground, so input the viewer sends reaches it. A window Windows keeps above it (a first sign-in's "Choose privacy settings for your device" page, say) gives `front=0`, and then the viewer's input in step 2 goes to that window instead. **If it prints `front=0`, `status` shows `logonui=1` or `consent=1`, or the screenshot shows anything over the pattern, stop:** run `& $H input-target-stop`, do Step 1.5 again (with its restart), and start Step 3.4 again from step 1. Go on to step 2 only with `front=1` and the full pattern in the screenshot.

2. **`<viewer-machine>`:** start the viewer in its console session, connect to `<tailnet-ip>` (the helper types the stored password; **Remember** stays off), record what the viewer shows, and type into the test picture through the viewer:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
$r = & $H viewer-start -HostIp '<tailnet-ip>'; $r
if ($r -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\3.4-1-connected.png"
& $H viewer-grid -Out "$Ev\3.4-1-connected-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\3.4-1-connected-grid.txt" -Tolerance 24
& $H viewer-input -Click -Text h7aview
```

   Expected: `h7a.viewer-start pid=<n> window=launch` (or `window=session`), `h7a.viewer-connect remember=0 session_window=1`, `h7a.viewer-shot window=session front=1 ...`, `h7a.grid-diff ... same=1`, and `h7a.viewer-input front=1 events_sent=<n>` with `<n> > 0`. `3.4-1-connected.png` shows the coloured pattern. If the viewer does not show the host's picture here, stop: record Step 3.4 (and 3.5's viewer check) as `Not verified` with the output, and go on with Step 3.5 on `<test-host>` only.

3. **`<test-host>`:** note the markers, check the viewer's connection and input, and check that failed sign-ins are audited (the evidence for "not controllable" below):

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$agent = Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.ProcessId -ne $svc.ProcessId }
$lastFail = @(Get-WinEvent -LogName Security -FilterXPath '*[System[EventID=4625]]' -MaxEvents 1 -ErrorAction SilentlyContinue)
[pscustomobject]@{
    BeforeAgentPid  = $agent.ProcessId
    BeforeSessionId = $agent.SessionId
    ServiceLogLines = @(Get-Content -LiteralPath (Join-Path $dir 'service.log')).Count
    HostLogLines    = @(Get-Content -LiteralPath (Join-Path $dir 'host.log')).Count
    LastFailedLogon = $(if ($lastFail.Count) { $lastFail[0].RecordId } else { 0 })
} | Format-List
# The "Logon" audit subcategory (by GUID, so it works in any Windows language)
auditpol.exe /get /subcategory:'{0CCE9215-69AE-11D9-BED3-505054503030}'
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-String 'auth\.ok|stream\.start' | Select-Object -Last 2
& $H input-log
& $H gate
```

   Expected: `auth.ok peer=<viewer's tailnet IP> chan=control ...` and `stream.start viewer=<viewer's tailnet IP>:38402 ...`; `input-log` shows a `target.click` line and a `target.text` line containing `h7aview` (the viewer's input reached `<test-admin>`'s desktop). `gate` shows `agent_pid=<BeforeAgentPid> agent_session=<S1>`, `identity='user=S-1-5-18 session=<S1> console=<S1> winsta=WinSta0 desktop=Default'`, and `gate_since_start='none'`. **Do not expect a `desktop.gate ... capture=on input=on` line for this agent:** the gate starts at the user's own desktop (`Default`), unlocked, and writes a line only when the input desktop or the session's lock state changes, so an agent that has only seen `Default`, unlocked, has written none. The evidence that this agent captures and takes input is the viewer's picture in step 2 (`same=1`) and the `h7aview` text here; (supporting only) `stats_at=` is recent and `sent_fps=` is above 0. `auditpol` shows `Failure` (or `Success and Failure`) for the Logon subcategory. If it shows `No Auditing` or `Success` only, turn failure auditing on for this test and note it for Step 6.3: `auditpol.exe /set /subcategory:'{0CCE9215-69AE-11D9-BED3-505054503030}' /failure:enable`.

4. **`<test-host>`:** sign `<test-admin>` out; the console goes to the sign-in screen:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
& $H signout
Start-Sleep -Seconds 15
& $H status
```

   Expected: `h7a.signout called=1 err=0 session=<S1>`, `h7a.signout session=<S1> user=<test-admin> signed_out=1 old_session_signed_in=0`, then `h7a.signout now console_session=<S2> ... console_user=none logonui=1`. After 15 s, `status` still shows `console_user=none logonui=1`, no session with user `<test-admin>`, and one `JerisLinkHost.exe` process with `--agent` in session `<S2>`. (The test picture ended with `<test-admin>`'s session; the next helper action saves what it logged as `out\target-<time>-input-target.log`.)

5. **`<viewer-machine>`:** the old agent ended, so reconnect the viewer if it went back to its launch screen:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$r = & $H viewer-state; $r
if ($r -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
```

   Then on **`<test-host>`**, confirm the viewer is connected to the **new** agent (repeat both blocks once after 30 s if `auth.ok` is not there yet):

```powershell
# <test-host>
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-Object -Skip <HostLogLines> |
    Select-String 'agent\.identity|desktop\.gate|auth\.ok|stream\.start'
```

   Expected: `agent.identity user=S-1-5-18 session=<S2> console=<S2> winsta=WinSta0 desktop=Default`, then `auth.ok peer=<viewer's tailnet IP> chan=control ...` and `desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=<0|1|unknown>` (the gate closes on `Winlogon` whatever the lock state, so any `locked=` value is accepted here; record it. The gate checks the input desktop only while the agent captures or takes input, that is with a viewer connected, so this line comes with or after the connection). **If no `auth.ok` follows the `<S2>` `agent.identity` line within about 60 s, there is no live viewer at the sign-in screen: record Step 3.4 as `Not verified` and go on with step 7 and Step 3.5.**

6. **`<viewer-machine>`:** with the console at the sign-in screen, record what the viewer shows, then try to sign in through the viewer (click the middle of the picture, type `h7asignin`, press `Enter`) and record again:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
& $H viewer-shot -Out "$Ev\3.4-2-signin.png"
& $H viewer-grid -Out "$Ev\3.4-2-signin-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H viewer-input -Click -Text h7asignin -Keys Enter
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\3.4-3-after-input.png"
& $H viewer-grid -Out "$Ev\3.4-3-after-input-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before "$Ev\3.4-1-connected-grid.txt" -After "$Ev\3.4-2-signin-grid.txt"
& $H grid-diff -Before "$Ev\3.4-1-connected-grid.txt" -After "$Ev\3.4-3-after-input-grid.txt"
& $H viewer-state
```

   Expected: `h7a.viewer-input front=1 events_sent=<n>` with `<n> > 0`; each `grid-diff` prints `same=1` (the viewer kept the last normal-desktop picture) or `after_dark=1` (black picture). Look at both screenshots either way.

7. **`<test-host>`:** check that the attempt changed nothing, and read the logs since the markers:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
& $H status
& $H gate
Write-Host '=== failed sign-ins since the marker (expect none) ==='
Get-WinEvent -LogName Security -FilterXPath '*[System[(EventID=4625) and (EventRecordID><LastFailedLogon>)]]' -ErrorAction SilentlyContinue |
    Select-Object RecordId, TimeCreated, @{n='Account';e={$_.Properties[5].Value}} | Format-Table -AutoSize
Write-Host '=== SendTo pipes (expect none) ==='
[System.IO.Directory]::GetFiles('\\.\pipe\') | Where-Object { $_ -like '*JerisLinkHost.SendTo*' }
Write-Host '=== service.log since the marker ==='
Get-Content -LiteralPath (Join-Path $dir 'service.log') | Select-Object -Skip <ServiceLogLines>
Write-Host '=== host.log since the marker ==='
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-Object -Skip <HostLogLines>
```

**What to look for:**
- `status`: still `console_user=none logonui=1` (the console stayed at the sign-in screen; the viewer's typing and `Enter` did not sign anyone in).
- `gate`: `agent_session=<S2>`, `identity='... session=<S2> console=<S2> ...'`, and `gate_since_start='... desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=<0|1|unknown>'` (any `locked=` value: `Winlogon` closes the gate on its own).
- No `4625` event after `<LastFailedLogon>` (if the viewer's `h7asignin` + `Enter` had reached the sign-in screen, Windows would have logged a failed sign-in).
- No `JerisLinkHost.SendTo.*` pipe.
- In `service.log`, the old agent ends in one of two ways:
  - Windows ends it while it signs `<test-admin>` out, about a second before the service hears of the sign-out: `agent.exit pid=<BeforeAgentPid> code=1073807364 kind=pending ran_ms=<R> wait_ms=10000` (`1073807364` is `0x40010004`, `DBG_TERMINATE_PROCESS`, see References). Any process can end the agent with that code, so the code alone proves nothing: the service starts no agent and waits up to 10 s for proof that `<test-admin>` signed out of `<S1>`, then decides. With proof of the sign-out: `agent.exit_decided pid=<BeforeAgentPid> code=1073807364 kind=session_end why=<why> session=<S1> logon=user waited_ms=<WaitMs>`, where `why=logoff` is a `service.session_event type=logoff session=<S1>` line heard after `<BeforeAgentPid>` started (just before the `agent.exit_decided` line, or before the `agent.exit` line), `why=no_user` is Windows saying nobody is signed in to `<S1>` (the `logoff` line then comes after), and `<WaitMs>` is the time from the exit to that proof (when the logoff happened, not when the service judged it), below `10000`: a logoff 10 s or more after the exit is no proof. Another user's logon in `<S1>` within the 10 s is logged apart, `agent.exit_decided pid=<BeforeAgentPid> code=1073807364 kind=identity_changed why=new_logon session=<S1> logon=user waited_ms=<WaitMs>`: the old logon is gone, but that alone does not show why its agent ended (nobody signs in here: then expect the FAIL below). The service does not count either as a crash and never starts an agent for `<test-admin>`'s ended logon again: `service.held session=<S1> logon=user why=signed_out` while the console still shows that logon, `service.held session=<S1> logon=none why=user_unknown` while it cannot read who is signed in to `<S1>` (also when the console was in another session at the decision and comes back), until Windows says nobody is signed in to `<S1>` or a new logon shows there. Without proof within 10 s: `agent.exit_decided pid=<BeforeAgentPid> code=1073807364 kind=crash why=not_confirmed session=<S1> logon=user waited_ms=<W> next_ms=<n>` (`<W>` `10000` or a few ms more), a crash (FAIL below), or
  - the service ends it: `service.session_change session=<S1>-><S1|S2> logon=user->none` and `agent.ended pid=<BeforeAgentPid> why=session_change gone`.
  - Either way `service.session_event type=logoff session=<S1>` (the sign-out; it may also come just before the `service.session_change` or `agent.exit` line).
  - While the console moves from `<S1>` to `<S2>`, a sign-in-screen agent may start in `<S1>` and end again: `agent.started pid=<P> session=<S1> logon=none`, `service.session_event type=console_disconnect session=<S1>`, `service.session_change session=<S1>->4294967295 logon=none->none`, `agent.ended pid=<P> why=session_change gone`, `service.waiting no console session (4294967295)`, `service.session_event type=console_connect session=<S2>`.
  - The last `agent.started` line: `agent.started pid=<SignInAgentPid> session=<S2> logon=none`.
  - No `agent.started ... logon=user` line after `<BeforeAgentPid>` ended (no agent for the user who is signing out), and no `kind=crash` line (neither `agent.exit ... kind=crash` nor `agent.exit_decided ... kind=crash`).
- In `host.log` (for `<SignInAgentPid>`):
  - `agent.identity user=S-1-5-18 session=<S2> console=<S2> winsta=WinSta0 desktop=Default`
  - `agent.desktop_gate on`
  - `files.user_context token=none failed=no_user err=1008`
  - `files.ledger_key=run why=user_context`
  - `sendto.pipe=off reason=no_user`
  - `listening control=tcp:<tailnet-ip>:38400 ...` (the agent still listens because a password is set; file transfers fail closed because `token=none`, the Send to pipe is not created, and the desktop gate pauses capture and drops viewer input on the `Winlogon` desktop — secure-desktop support is H7b/H7c)
  - `auth.ok peer=<viewer's tailnet IP>` and `desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=<0|1|unknown>` (step 5)

**PASS / FAIL / Not verified:**
- **PASS:** All of:
  - Live viewer: `host.log` shows `auth.ok` from `<viewer-machine>` after the `<S2>` `agent.identity` line.
  - Not shown: `3.4-2-signin.png` and `3.4-3-after-input.png` show no part of the Windows sign-in screen (no user tile, password box, or clock/date screen) — only the last normal-desktop picture, a black picture, or the viewer's own status display. `same=1` or `after_dark=1` in both `grid-diff` lines confirms it; when neither is printed, decide from the screenshots and say so.
  - Not controllable: after the viewer's click, typing, and `Enter`, `status` still shows `console_user=none logonui=1`, no new `4625` event exists, and `gate` shows `input_desktop=Winlogon capture=paused input=dropped locked=<0|1|unknown>` for `<S2>`.
  - Logs: `service.session_event type=logoff session=<S1>` since the marker; `<BeforeAgentPid>` ended in one of the two ways, each checked as one chain:
    - Windows ended it: `agent.exit pid=<BeforeAgentPid> code=1073807364 kind=pending ...`, then `agent.exit_decided pid=<BeforeAgentPid> code=1073807364 kind=session_end why=<logoff|no_user> session=<S1> logon=user waited_ms=<WaitMs>` (the same PID, the same `<S1>`, `<WaitMs>`, from the exit to the proof, below `10000`), its proof in the log (`why=logoff`: the `type=logoff session=<S1>` line at or before the `agent.exit_decided` line and less than 10 s after the `agent.exit` line; `why=no_user`: that line after it), and the first `agent.started` line after the `agent.exit_decided` line is `logon=none` (in `<S1>` or `<S2>`); or
    - the service ended it: `logon=user->none` and `agent.ended pid=<BeforeAgentPid> why=session_change gone`;
  - and no `agent.started ... logon=user` line after it; the last `agent.started` line is `session=<S2> logon=none`; no `kind=crash` line (neither `agent.exit ... kind=crash` nor `agent.exit_decided ... kind=crash`); `token=none failed=no_user err=1008`, `sendto.pipe=off reason=no_user`, and the agent listens without crashing.
- **FAIL:** A viewer screenshot shows the sign-in screen, a `4625` event appears for the viewer's attempt, the console leaves the sign-in screen before Step 3.5, the old agent survives or no `logon=none` agent starts, an `agent.started ... logon=user` line after `<BeforeAgentPid>` ended (the service started an agent for the user who was signing out), `host.log` reports a user context or `sendto.pipe=on` at the sign-in screen, the agent crashes (a `kind=crash` line in `service.log`, `agent.exit_decided ... kind=crash why=not_confirmed` included: `kind=pending` then `kind=session_end` is the sign-out, not a crash), a `kind=session_end` line that does not chain as in PASS (another PID or session, `<WaitMs>` `10000` or more, a `type=logoff` line for `<S1>` 10 s or more after the `agent.exit` line, or none), `agent.exit_decided ... kind=identity_changed why=new_logon` (another logon in `<S1>`: nobody signs in here, and it does not prove the sign-out), or `desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=<0|1|unknown>` is missing while the viewer is connected.
- **Not verified:** No `auth.ok` from `<viewer-machine>` to the `<S2>` agent, the viewer screenshots are missing, or they cannot be judged. Record the reason in Section 5.

**[Hand test] 3.4:** With a viewer connected from `<viewer-machine>`, sign `<test-admin>` out at `<test-host>`'s console (**Start -> Account -> Sign out**) and leave the console at the sign-in screen. On the viewer, reconnect if needed, then move the mouse, click, and type: the sign-in screen must not appear in the viewer and nothing must change on it. Read the logs as in step 7. Continue with the [Hand test] in Step 3.5.

---

### Step 3.5 — Sign-In of `<test-user>`, Then `<test-admin>`: Agent Replaced Each Time

Nobody types at a console here: the helper's `autologon` arms **one** automatic sign-in of an account and restarts `<test-host>` (Windows signs an account in automatically only at a start, not after a sign-out, see References). It asks once for that account's password in the remote shell (`Read-Host -AsSecureString`: not shown, kept in memory only, never written to a file, the command history, or a log) and first tries it with a test sign-in: a wrong password changes nothing. It also refuses, and changes nothing, when an automatic sign-in it did not arm is already set up: `AutoAdminLogon=1`, a stored password, or an `AutoLogonCount` (one that was there before the test is never overwritten, so the `AutoLogonCount=1` it writes is the only count it later removes). Then, in this order, it records what it arms (`HKLM\SOFTWARE\JerisLinkH7aTest`, value `AutologonArmed`), registers the task that clears it again (as `SYSTEM`: at that account's sign-in; 5 minutes after the next start of Windows in case the sign-in does not happen; and at the `until=` time, 10 minutes after arming, in case Windows has not restarted by then because the restart was cancelled with `shutdown /a` or never started, then every minute until it reads back cleared, so a start Task Scheduler skipped while an earlier run was still waiting, or a clear that failed, is tried again), and only then keeps the password in the LSA secret Windows reads for that sign-in (never printed, never in the registry) and sets `AutoLogonCount=1` and `AutoAdminLogon=1`. If any step fails, the restart included, or the command is interrupted, it clears all of it again before it ends (`h7a.autologon rolled_back=1 cleared=1 ...`). The task deletes the stored password, sets `AutoAdminLogon` back to `0`, removes `AutoLogonCount`, and reads that back; only when it reads back cleared does it remove the record and then itself (otherwise both stay, and the next start or `autologon-off` tries again; `autologon-off` then prints `error=not_cleared` and exits with code 1). It writes the result to `out\autologon-off-<time>.txt` and keeps only the newest 10 of these files (a clear that keeps failing is tried every minute); a result file it cannot write does not stop it removing the record and itself once it reads back cleared (`error=record_not_written`). If the oldest result files cannot be removed, so 10 would still be there, it writes no result file for that run (`error=record_rotation_failed`) but clears all the same, and removes the record and itself once it reads back cleared. Two runs at the same time (one by hand while the task runs, say) cannot both take the last place: making room, counting and creating the file happen under one lock across processes, so 10 still holds; a run that does not get the lock within 10 seconds also writes no result file (`error=record_rotation_failed`) and clears all the same. The service starts with Windows (`Automatic`), and `service.log` and `host.log` are appended to, so the markers from Step 3.4 stay valid. Each sign-in takes about 2 minutes; this step restarts `<test-host>` twice.

*(A shell that cannot answer a prompt passes `-SecurePassword` with a `SecureString` it builds in memory from its own secret store. Never put the password in a file, on a command line, or in a log.)*

**How a restart is graded:** by what changes across it: the start of Windows (`boot=` in the first `status` line), the service process (`service_pid=`), and the agent (`agent_pid=` in `gate`, with its own `agent.identity` line in the signed-in account's console session). Record `service.log` across the restart, but do not grade it: at shutdown the service ends its agent with `why=service_stop` (as in Step 3.6). When a user is signed in, Windows may end that user's session first: then Windows ends the user's agent (`agent.exit pid=<that agent> code=1073807364 kind=pending ... wait_ms=10000`), the service hears the sign-out (`service.session_event type=logoff`) and decides it (`agent.exit_decided pid=<that agent> code=1073807364 kind=session_end why=logoff ...`), starts no agent for that user after it, then starts a sign-in-screen agent (`agent.started ... logon=none`), and that one gets `why=service_stop`; when the service stops first, there is no `agent.exit_decided` line. `1073807364` is `0x40010004`, which Microsoft defines as `DBG_TERMINATE_PROCESS` (see References): Windows ends the processes of a session it signs out with it, the agent too, about a second before the service hears of the sign-out. Any process can use that code, so the service counts it as a sign-out only with that proof (without it, `kind=crash why=not_confirmed` after 10 s). Record it; it is not graded here (Step 3.4 grades it). After the start the sign-in-screen agent may be replaced when the automatic sign-in happens. A user switch within one start of Windows (`why=session_change`) is the [Hand test] below.

1. **`<test-host>`:** note the start, the service, and the agent, then sign `<test-user>` in (restart 1 of 2). From the sign-in screen left by Step 3.4:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
@(& $H status)[0]
& $H gate
& $H autologon -User '<test-user>' -Restart
```

   Expected: `h7a.status boot='<Boot0>' service=Running service_pid=<ServicePid0>` and `h7a.gate agent_pid=<AgentPid0> ...` (the sign-in-screen agent of Step 3.4): note the three values. Then the password prompt for `<test-user>`, `h7a.autologon armed user=<test-host>\<test-user> boot=... until=<time> ... password_checked=1 clear_by='<time>' retry_every=PT1M`, `h7a.autologon auto_admin_logon=1 ... autologon_count=1 default_password=absent lsa_secret=present off_task=1 marker=1`, and `h7a.autologon restart=1 shutdown_exit=0 in_seconds=10`. The remote shell drops with the restart; connect again after about 2 minutes. **If it prints `rolled_back=1` instead** (wrong password, the restart could not start, or any other error), nothing stays armed and `<test-host>` does not restart: fix the cause and run the block again. **If the restart does not happen** (cancelled with `shutdown /a`, or the remote shell still answers after 2 minutes), do not arm again: run `& $H autologon-off`, which must end with exit code 0 and `cleared=1`. If it prints `error=not_cleared` (exit code 1), the task clears it at the `until=` time in this start (`why=no_restart_by_until`) and tries again every minute until it reads back cleared; a minute after that time `& $H autologon-check` must print `h7a.autologon-check cleared=1`. If it still does not, stop the run and go to the stop condition of Step 6.1.

2. **`<test-host>`:** check the restart and that the automatic sign-in was cleared, then the new agent, the Send to pipe, and the logs; put the test picture on `<test-user>`'s desktop:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
& $H status
Get-ChildItem (Join-Path $env:ProgramData 'JerisLinkH7aTest\out') -Filter 'autologon-off-*.txt' |
    Sort-Object LastWriteTime | Select-Object -Last 1 | Get-Content
$w = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
"AutoAdminLogon=$($w.AutoAdminLogon) DefaultPassword_present=$([int][bool]$w.PSObject.Properties['DefaultPassword']) AutoLogonCount_present=$([int][bool]$w.PSObject.Properties['AutoLogonCount']) record_present=$([int](Test-Path 'HKLM:\SOFTWARE\JerisLinkH7aTest'))"
& $H prepare
& $H input-target -Seconds 3600
& $H gate
"HostLogLines35 = $(@(Get-Content -LiteralPath (Join-Path $dir 'host.log')).Count)"
Write-Host "=== <test-user> SID and SendTo pipes ==="
(Get-LocalUser -Name '<test-user>').SID.Value
[System.IO.Directory]::GetFiles('\\.\pipe\') | Where-Object { $_ -like '*JerisLinkHost.SendTo*' }
Write-Host '=== service.log since the Step 3.4 marker (record only) ==='
Get-Content -LiteralPath (Join-Path $dir 'service.log') | Select-Object -Skip <ServiceLogLines>
```

   Expected:
   - `status`, first line: `boot=` later than `<Boot0>` and `service_pid=` different from `<ServicePid0>` (`<test-host>` restarted and this is a new service process). Then `console_user=<test-host>\<test-user> logonui=0`, and `autologon auto_admin_logon=0 ... autologon_count=absent default_password=absent lsa_secret=absent off_task=0 marker=0`.
   - The `autologon-off` file: `h7a.autologon-off why=signed_in console_user=<test-host>\<test-user> by=NT AUTHORITY\SYSTEM at=... cleared=1 lsa_clear=deleted auto_admin_logon=0 ... autologon_count=absent default_password=absent lsa_secret=absent marker=0 off_task=0`; the registry line `AutoAdminLogon=0 DefaultPassword_present=0 AutoLogonCount_present=0 record_present=0`. **If the automatic sign-in is still armed, or there is no file, run `& $H autologon-off` now and record it.** (`why=started_without_the_sign_in`, written 5 minutes after the start, means Windows did not sign `<test-user>` in: this step is FAIL.)
   - `prepare`: `console_user=<test-host>\<test-user>`, and the access lists of the root, `out`, `secret`, and `runs` still list only `S-1-5-18` and `S-1-5-32-544`; `JerisLinkH7aFiles` adds `<test-user>`'s SID with `ReadAndExecute+Synchronize`. No entry for `<test-admin>`'s SID anywhere (`prepare` writes the lists again from scratch and removes `<test-admin>`'s old run folders).
   - `input-target`: `target.ready screen=<W>x<H> session=<UserSession> front=1` (`<test-user>`'s first sign-in: with Step 1.5's policy no privacy settings page covers the picture; `front=0`, or a window over the pattern in the step 3 screenshot, means one covers it anyway: the policy did not work on this build, so record Step 1.5 as FAIL with the screenshot and stop).
   - `gate`: `agent_pid=` different from `<AgentPid0>`, `agent_session=<UserSession>` (the console session in `status`), `agent_started=` after `boot=`, `identity='user=S-1-5-18 session=<UserSession> console=<UserSession> winsta=WinSta0 desktop=Default'`, and `gate_since_start='none'` (this agent has only seen `<test-user>`'s own desktop, unlocked). `gate` counts only this agent's own lines, from its `agent.identity` line on; `error=no_identity` means it has not written that line yet: run `gate` again after 30 seconds. Note `agent_pid` as `<UserAgentPid>`.
   - The pipe is `\\.\pipe\JerisLinkHost.SendTo.<test-user SID>.<UserSession>`.
   - `service.log` (record only, not graded): the shutdown (`service.stop_requested by=shutdown`, `agent.ended pid=<AgentPid0> why=service_stop gone`, `service.stopped`), then the start (`service.start`, an `agent.started` line); when the automatic sign-in replaces a sign-in-screen agent, also `service.session_change ... logon=none->user` and `agent.ended ... why=session_change gone`. The last `agent.started` line has `pid=<UserAgentPid> session=<UserSession> logon=user`.

3. **`<viewer-machine>`:** the host restarted, so reconnect, record the picture, and type into `<test-user>`'s test picture:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
$r = & $H viewer-state; $r
if ($r -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\3.5-1-test-user.png"
& $H viewer-grid -Out "$Ev\3.5-1-test-user-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\3.5-1-test-user-grid.txt" -Tolerance 24
& $H viewer-input -Click -Text h7auser
```

   (If the viewer window closed with the connection, start it again as in Step 3.4 step 2.) Then on **`<test-host>`**:

```powershell
# <test-host>
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
& $H input-log
& $H gate
Get-Content -LiteralPath (Join-Path $dir 'host.log') | Select-Object -Skip <HostLogLines35> |
    Select-String 'auth\.ok|stream\.start|files\.user_context|sendto\.pipe|desktop\.gate'
```

   Expected: `grid-diff ... same=1` and `3.5-1-test-user.png` shows the coloured pattern; `input-log` has a `target.text` line containing `h7auser`; `gate` still shows `agent_pid=<UserAgentPid>`, with `stats_at=` recent (supporting only); `auth.ok peer=<viewer's tailnet IP>` for this agent. The picture and the typed text are the evidence that the new agent captures and takes input; no `desktop.gate` line is expected.

4. **`<test-host>`:** note the start, the service, and the agent again, then sign `<test-admin>` in (restart 2 of 2):

```powershell
# <test-host>
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
@(& $H status)[0]
& $H gate
& $H autologon -User '<test-admin>' -Restart
```

   Expected: `boot='<Boot1>'`, `service_pid=<ServicePid1>`, and `agent_pid=<UserAgentPid>` (note them), then the same `armed`, `auto_admin_logon=1 ...`, and `restart=1` lines as in step 1 for `<test-admin>`. After about 2 minutes, connect again and run the block of step 2 with `<test-admin>` in place of `<test-user>`, comparing with `<Boot1>`, `<ServicePid1>`, and `<UserAgentPid>` (note `<AdminSession>` and `<AdminAgentPid>`), then step 3 on `<viewer-machine>` with `3.5-2-test-admin` and `h7aadmin` in place of `3.5-1-test-user` and `h7auser`, and the `<test-host>` block after it. Then close the viewer and end the test picture:

```powershell
# <viewer-machine>
& $H viewer-stop
```

```powershell
# <test-host>
& $H input-target-stop
$svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
$agents = @(Get-CimInstance Win32_Process -Filter "Name='JerisLinkHost.exe'" | Where-Object { $_.ProcessId -ne $svc.ProcessId })
Write-Host "=== Running agent(s): $($agents.Count) (service PID $($svc.ProcessId)) ==="
foreach ($p in $agents) {
    $o = Invoke-CimMethod -InputObject $p -MethodName GetOwner
    [pscustomobject]@{
        Pid             = $p.ProcessId
        ParentProcessId = $p.ParentProcessId
        SessionId       = $p.SessionId
        Owner           = "$($o.Domain)\$($o.User)"
    } | Format-List
}
Write-Host '=== TCP 38400 listener ==='
Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue |
    Select-Object LocalAddress, LocalPort, OwningProcess | Format-Table -AutoSize
Write-Host '=== host.log (last 40 lines) ==='
Get-Content -LiteralPath (Join-Path $env:ProgramFiles 'JerisLinkHostDev\host.log') -Tail 40
```

**What to look for:**
- Each restart: `boot=` later and `service_pid=` different from the values noted before it; `gate` shows a new `agent_pid` whose own `agent.identity` line is in the signed-in account's console session, with `gate_since_start='none'`.
- Each sign-in: `status` shows the account on the console with `logonui=0`; the `autologon-off` file says `why=signed_in ... by=NT AUTHORITY\SYSTEM ... cleared=1` with `auto_admin_logon=0 default_password=absent lsa_secret=absent marker=0 off_task=0`, and the registry line is `AutoAdminLogon=0 DefaultPassword_present=0 AutoLogonCount_present=0 record_present=0`.
- `prepare` after each sign-in: no access entry for the previous console user's SID; the run folders of the previous console user are gone.
- `service.log` across each restart (record only, not graded): `by=shutdown` and `why=service_stop gone` for the agent running then (from a signed-in desktop, first `agent.exit ... code=1073807364 kind=pending`, `agent.exit_decided ... kind=session_end why=logoff` and a `logon=none` agent, see above), then the start; the last `agent.started` line is `pid=<UserAgentPid|AdminAgentPid> session=<UserSession|AdminSession> logon=user`.
- `host.log` for each new agent: `agent.identity ... session=<its session> console=<its session>`, `files.user_context token=session`, `sendto.pipe=on err=0`, and `listening ...`.
- The pipe carries the signed-in account's SID and session: `<test-user>`'s after step 2, `<test-admin>`'s after step 4, never the other one.
- Exactly **1** agent at the end: `Owner = NT AUTHORITY\SYSTEM`, `ParentProcessId` = service PID, `SessionId = <AdminSession>`, owning TCP `38400`.
- Viewer: `same=1` and the typed text (`h7auser`, then `h7aadmin`) in `input-log` for each new agent.

**PASS / FAIL:**
- **PASS:** Each restart brings a new start of Windows (`boot=`), a new service process (`service_pid=`), and one new agent (`agent_pid=`) as `SYSTEM` in the new user's session, with its own `agent.identity` line there, `gate_since_start='none'`, `token=session`, `sendto.pipe=on err=0`, that user's pipe, and a listener on `38400`; the viewer shows the picture and its typing reaches the new user's desktop; each automatic sign-in was cleared again by the task (`why=signed_in`, `AutoAdminLogon=0`, no stored password, no record or task left).
- **FAIL:** `boot=` or `service_pid=` did not change, more than one agent runs, the agent from before the restart survives, the agent is not in the console session or `gate` still shows `error=no_identity` after 30 seconds, `host.log` lacks `token=session`, the pipe belongs to another SID or session, the automatic sign-in stays armed after the sign-in, or the `autologon-off` file says `why=started_without_the_sign_in` (Windows did not sign the account in). (If the viewer part of Step 3.4 was `Not verified`, grade only the host part here and say so.)

**[Hand test] 3.5:** From the sign-in screen left by the [Hand test] in Step 3.4:
1. Sign in at the console as **`<test-user>`** (standard user). Wait ~10 seconds on `<test-user>`'s desktop.
2. Switch user without signing `<test-user>` out: **Start -> Account -> `<test-admin>`** (or `Ctrl+Alt+Del` -> **Switch user**) and sign in as **`<test-admin>`**.
3. Run the last `<test-host>` block of step 4 above (agents and listener) and the pipe lines of step 2, with `query user` added, and read `service.log` since the Step 3.4 marker.

Expected: when `<test-user>` signed in, `service.session_change ... logon=none->user`, `agent.ended pid=<SignInAgentPid> why=session_change gone`, `agent.started pid=<UserAgentPid> session=<UserSession> logon=user`; when switching to `<test-admin>` (Windows may pass through an intermediate sign-in screen `logon=none`, or go `user->user`), the `<test-user>` agent (or the intermediate one) ends with `why=session_change gone` and `agent.started pid=<AdminAgentPid> session=<AdminSession> logon=user` follows. `host.log` shows `token=session`, `sendto.pipe=on err=0`, and `listening ...` for both users. Exactly one agent runs, in `<test-admin>`'s session, and the pipe carries `<test-admin>`'s SID, not `<test-user>`'s. Here, within one start of Windows, the `why=session_change gone` lines are graded; otherwise the same PASS / FAIL rules. *(You may sign `<test-user>` out later; it does not interfere as long as `<test-admin>` owns the console.)*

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

### Step 3.7 — Direct CLI Refusals (`64`), Refused Host Options (`1`), and Unsafe Paths and Junctions (Refused at Install, and at Start with `2`)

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

#### Step 3.7b — Refused Host Options -> Service Exit Code `1` (Win32 `1066`), No Log Written, and This Attempt's Event

Test both a host-refused bind address (`--bind 0.0.0.0`) and a non-serving mode option (`--probe`). Each attempt notes the newest `JerisLinkHost` event first, so only an event written by that attempt counts (an older event with the same text proves nothing):

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$script = Join-Path $env:ProgramFiles 'JerisLinkHostStage\host-service-dev.ps1'
$srcExe = Join-Path $env:ProgramFiles 'JerisLinkHostStage\JerisLinkHost.exe'
$svcLog = Join-Path $env:ProgramFiles 'JerisLinkHostDev\service.log'
$xpath = "*[System[Provider[@Name='JerisLinkHost']]]"
function Get-HostEvents { @(Get-WinEvent -LogName Application -FilterXPath $xpath -MaxEvents 20 -ErrorAction SilentlyContinue) }
function Get-LastEventId { $e = Get-HostEvents | Select-Object -First 1; if ($e) { $e.RecordId } else { 0 } }
# Starts the service, waits until it has stopped, and returns the exit codes and
# the events newer than the one noted before the start (read before any -Uninstall).
function Start-AndRead([string]$Case) {
    $before = Get-LastEventId
    try { Start-Service -Name JerisLinkHost -ErrorAction Stop } catch { Write-Host "[$Case] Start-Service threw (expected): $($_.Exception.Message)" }
    for ($i = 0; $i -lt 20; $i++) {
        $s = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
        if ($s.State -eq 'Stopped') { break }
        Start-Sleep -Seconds 1
    }
    $new = @()
    for ($i = 0; $i -lt 20 -and $new.Count -eq 0; $i++) {
        $new = @(Get-HostEvents | Where-Object { $_.RecordId -gt $before })
        if ($new.Count -eq 0) { Start-Sleep -Milliseconds 500 }
    }
    [pscustomobject]@{
        Case                    = $Case
        State                   = $s.State
        ExitCode                = $s.ExitCode
        ServiceSpecificExitCode = $s.ServiceSpecificExitCode
        LastEventBefore         = $before
        NewEvents               = @($new | ForEach-Object { "record=$($_.RecordId) id=$($_.Id) $($_.LevelDisplayName): $(($_.Properties | ForEach-Object Value) -join ' ')" })
    }
}

foreach ($case in @(
    @{ Name = 'bad-bind'; Opts = @('--bind', '0.0.0.0') },
    @{ Name = 'non-serving-probe'; Opts = @('--probe') }
)) {
    & $script -Uninstall | Out-Null
    & $script -Install -Exe $srcExe -HostOptions $case.Opts -NoStart | Out-Null
    $r = Start-AndRead $case.Name
    $r | Add-Member -NotePropertyName ServiceLogExists -NotePropertyValue (Test-Path -LiteralPath $svcLog)
    $r | Format-List
}
```

**What to look for:**
- For **both** cases (`--bind 0.0.0.0` and `--probe`):
  - `State : Stopped`
  - `ExitCode : 1066` (`ERROR_SERVICE_SPECIFIC_ERROR`)
  - `ServiceSpecificExitCode : 1`
  - `ServiceLogExists : False` (`service.log` is **not** created)
  - `NewEvents` holds **one** event with a `record=` number above `LastEventBefore`, `id=1 Error:`, and the reason:
    - `bad-bind`: `JerisLinkHost service: not started: --bind must be a tailnet IPv4 on this PC (100.64.0.0/10), got 0.0.0.0`
    - `non-serving-probe`: `JerisLinkHost service: not started: --probe does not go with --service`
- *(`-Install` registers the `JerisLinkHost` event source and `-Uninstall` removes it, so the block reads each attempt's events before the next `-Uninstall`. `& $script -Status` while the service is stopped also prints the last hour's `Service Control Manager` and `JerisLinkHost` events.)*

#### Step 3.7c — Unsafe Folders and Junctions -> Refused at Install (Nothing Registered, Nothing Written)

Never point a `SYSTEM` service at a path a low-privilege user may change. These tests use only objects that no standard user can change:
- A new local group `jlh7anobody` with **no members**, granted Modify on a test folder in `%ProgramFiles%`. The host does not know the group is empty, so it must treat the folder as unsafe.
- A junction in `%ProgramFiles%`, made by the administrator, pointing to an empty test folder.

On `8bf27ff`, `host-service-dev.ps1 -Install` first runs `JerisLinkHost.exe --check-service-folder` on `-Folder` as written: every folder from the drive down must be no junction, symbolic link, or mount point, and only `SYSTEM`, `Administrators`, and `TrustedInstaller` may change it. A refusal stops the install before anything is copied or registered.

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$script = Join-Path $env:ProgramFiles 'JerisLinkHostStage\host-service-dev.ps1'
$srcExe = Join-Path $env:ProgramFiles 'JerisLinkHostStage\JerisLinkHost.exe'
$nobody = 'jlh7anobody'
$unsafe = Join-Path $env:ProgramFiles 'JerisLinkHostTestUnsafe'
$linkTarget = Join-Path $env:ProgramFiles 'JerisLinkHostTestTarget'
$installLink = Join-Path $env:ProgramFiles 'JerisLinkHostTestInstallLink'

# Clean up the stopped service left by Step 3.7b and anything a broken earlier run left
& $script -Uninstall | Out-Null
foreach ($l in $installLink, (Join-Path $env:ProgramFiles 'JerisLinkHostTestStartLink')) {
    if (Test-Path -LiteralPath $l) { [IO.Directory]::Delete($l) }   # removes the link only, never what it points to
}
foreach ($d in $unsafe, $linkTarget) { if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force } }
$null = net.exe localgroup $nobody /delete 2>&1

# The group: created now, with no members
$null = net.exe localgroup $nobody /add /comment:'JerisLink H7a test: no members'
if ($LASTEXITCODE -ne 0) { throw "net localgroup $nobody /add exit $LASTEXITCODE" }
$nobodySid = ([Security.Principal.NTAccount]$nobody).Translate([Security.Principal.SecurityIdentifier]).Value
$members = @(Get-LocalGroupMember -Group $nobody)
Write-Host "group $nobody = $nobodySid, members: $($members.Count)"
if ($members.Count) { throw "$nobody has members: $($members.Name -join ', ')" }

# A folder only that group (besides SYSTEM and Administrators) may change, and a junction
New-Item -ItemType Directory -Path $unsafe | Out-Null
$null = icacls.exe $unsafe /grant "*$($nobodySid):(OI)(CI)M" /Q
if ($LASTEXITCODE -ne 0) { throw "icacls $unsafe exit $LASTEXITCODE" }
New-Item -ItemType Directory -Path $linkTarget | Out-Null
New-Item -ItemType Junction -Path $installLink -Target $linkTarget | Out-Null
icacls.exe $unsafe
Get-Item -LiteralPath $installLink | Select-Object FullName, LinkType, Target | Format-List

foreach ($case in @(
    @{ Name = 'folder-the-group-may-change'; Folder = (Join-Path $unsafe 'JerisLinkHostDev') },
    @{ Name = 'junction';                    Folder = $installLink },
    @{ Name = 'folder-in-a-junction';        Folder = (Join-Path $installLink 'JerisLinkHostDev') }
)) {
    $refused = ''
    try { & $script -Install -Exe $srcExe -Folder $case.Folder -NoStart } catch { $refused = $_.Exception.Message }
    [pscustomobject]@{
        Case                  = $case.Name
        RefusalMessage        = $refused
        ServiceExists         = [bool](Get-Service -Name JerisLinkHost -ErrorAction SilentlyContinue)
        ProcessExists         = [bool](Get-Process -Name JerisLinkHost -ErrorAction SilentlyContinue)
        UnsafeDevFolderExists = (Test-Path -LiteralPath (Join-Path $unsafe 'JerisLinkHostDev'))
        LinkTargetItems       = @(Get-ChildItem -LiteralPath $linkTarget -Force).Count
    } | Format-List
}
# Keep the group, the folders, and the junction for Step 3.7d.
```

**What to look for:**
- `group jlh7anobody = <nobody-sid>, members: 0`; `icacls` lists `<test-host>\jlh7anobody:(OI)(CI)(M)` on `JerisLinkHostTestUnsafe`; the junction shows `LinkType : Junction` and `Target : ...\JerisLinkHostTestTarget`.
- `RefusalMessage`:
  - `folder-the-group-may-change`: `refused to install the JerisLinkHost service: service path unsafe: C:\Program Files\JerisLinkHostTestUnsafe: grant <nobody-sid> 0x<mask>. Install it where only SYSTEM and Administrators may write (Program Files). (exit 2)`
  - `junction` and `folder-in-a-junction`: `refused to install the JerisLinkHost service: service path unsafe: C:\Program Files\JerisLinkHostTestInstallLink: a reparse point (junction, symbolic link or mount point). Install it where only SYSTEM and Administrators may write (Program Files). (exit 2)`
- In all three cases: `ServiceExists : False`, `ProcessExists : False`, `UnsafeDevFolderExists : False`, `LinkTargetItems : 0` (nothing was copied through the junction).
- **No Application Event Log entry is expected for Step 3.7c**: no service was registered or started.

#### Step 3.7d — A Path Changed After the Install -> Refused at Start (`2`), Nothing Written, and This Attempt's Event

The service makes the same check each time it starts, on its own path as registered. Install normally, then point the registered service at (1) a copy of the exe in the group-writable folder and (2) the installed exe through a junction, and start it each time:

```powershell
# <test-host>  (same PowerShell as Step 3.7b and 3.7c: uses Start-AndRead, $script, $srcExe, $unsafe, $nobodySid)
$dir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$startLink = Join-Path $env:ProgramFiles 'JerisLinkHostTestStartLink'
& $script -Install -Exe $srcExe -NoStart | Out-Null
Copy-Item -LiteralPath (Join-Path $dir 'JerisLinkHost.exe') -Destination $unsafe -Force
New-Item -ItemType Junction -Path $startLink -Target $dir | Out-Null

foreach ($case in @(
    @{ Name = 'exe-in-a-folder-the-group-may-change'; Exe = (Join-Path $unsafe 'JerisLinkHost.exe'); Folder = $unsafe },
    @{ Name = 'installed-exe-through-a-junction';     Exe = (Join-Path $startLink 'JerisLinkHost.exe'); Folder = $dir }
)) {
    $svc = Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'"
    $changed = Invoke-CimMethod -InputObject $svc -MethodName Change -Arguments @{ PathName = ('"' + $case.Exe + '" --service') }
    Write-Host "[$($case.Name)] Win32_Service.Change -> $($changed.ReturnValue); PathName = $((Get-CimInstance Win32_Service -Filter "Name='JerisLinkHost'").PathName)"
    $r = Start-AndRead $case.Name
    $r | Add-Member -NotePropertyName WrittenBesidesExe -NotePropertyValue (@(Get-ChildItem -LiteralPath $case.Folder -Force | Where-Object { $_.Name -ne 'JerisLinkHost.exe' }).Name -join ', ')
    $r | Format-List
}

# Clean up everything Steps 3.7c and 3.7d made
& $script -Uninstall | Out-Null
foreach ($l in (Join-Path $env:ProgramFiles 'JerisLinkHostTestInstallLink'), $startLink) {
    if (Test-Path -LiteralPath $l) { [IO.Directory]::Delete($l) }   # the link only; $dir and the target stay untouched
}
foreach ($d in $unsafe, (Join-Path $env:ProgramFiles 'JerisLinkHostTestTarget')) { if (Test-Path -LiteralPath $d) { Remove-Item -LiteralPath $d -Recurse -Force } }
$null = net.exe localgroup jlh7anobody /delete 2>&1
[pscustomobject]@{
    ServiceExists = [bool](Get-Service -Name JerisLinkHost -ErrorAction SilentlyContinue)
    TestObjects   = @(Get-ChildItem -LiteralPath $env:ProgramFiles -Force -Filter 'JerisLinkHostTest*').Name -join ', '
    GroupExists   = [bool](Get-LocalGroup -Name jlh7anobody -ErrorAction SilentlyContinue)
} | Format-List
```

**What to look for:**
- Both `Win32_Service.Change -> 0`, with `PathName` showing the new path.
- For **both** cases:
  - `State : Stopped`, `ExitCode : 1066`, `ServiceSpecificExitCode : 2`
  - `WrittenBesidesExe` is empty (no `service.log`, no `host.log`: nothing is written next to an unsafe exe)
  - `NewEvents` holds **one** event above `LastEventBefore`, `id=1 Error:`, with:
    - `exe-in-a-folder-the-group-may-change`: `JerisLinkHost service: not started: C:\Program Files\JerisLinkHostTestUnsafe: grant <nobody-sid> 0x<mask>. Install it where only SYSTEM and Administrators may write (Program Files).`
    - `installed-exe-through-a-junction`: `JerisLinkHost service: not started: C:\Program Files\JerisLinkHostTestStartLink: a reparse point (junction, symbolic link or mount point). Install it where only SYSTEM and Administrators may write (Program Files).`
- After the clean-up: `ServiceExists : False`, `TestObjects` empty, `GroupExists : False`. `%ProgramFiles%\JerisLinkHostDev` may be gone or hold nothing from these steps; Step 6.2 removes it anyway.

*(Reference: other service-specific exit codes are `3` = not running as LocalSystem and `4` = service setup failed; you do not need to trigger them.)*

**PASS / FAIL (for Step 3.7 as a whole):**
- **PASS:**
  - 3.7a: all 4 direct CLI calls exit `64`.
  - 3.7b: both refused-option starts stop with `ExitCode = 1066`, `ServiceSpecificExitCode = 1`, `ServiceLogExists = False`, and each attempt has its own new event (`id=1`, Error) with the expected reason.
  - 3.7c: all three installs are refused with the expected `grant <nobody-sid>` or `a reparse point` message; no service, no process, no `JerisLinkHostDev` folder in the unsafe folder, and nothing in the junction's target.
  - 3.7d: both starts stop with `ExitCode = 1066`, `ServiceSpecificExitCode = 2`, nothing written besides the exe, and each attempt has its own new event with the expected path and reason; the clean-up leaves no service, test folder, junction, or group.
- **FAIL:** A service stays `Running` or returns a different exit code; an attempt has no new event (an older event does not count) or a different reason; any file is written on refusal; 3.7c registers a service, starts a process, or writes through the junction; or the group had members.

---

## 4. Viewer Checks in the Console Session (Helper; [Hand test] Sub-steps)

> **Who runs it:** Everything except the **[Hand test]** sub-steps runs from the elevated remote shells on `<test-host>` and `<viewer-machine>` through the helper (Step 1.4). The viewer runs in `<viewer-machine>`'s console session, and every check keeps a screenshot of the viewer window as evidence (`C:\h7a-evidence\viewer`). A tester who is not at both consoles records each [Hand test] as `Not run (hand test)`; a person runs them later.
>
> **Grading:** Steps `4.1–4.5` are **Observe and Record**: the helper parts have an expected result; record what you see, and any difference is a finding (CI runners have no interactive user at the console, so clipboard, WASAPI loopback audio, `SendInput`, DDA capture, file transfer, and `Send to` from the `SYSTEM` agent were never run there). Steps `4.6` (UAC) and `4.7` (lock screen) are strict **PASS / FAIL** checks of the H7a normal-desktop gate; without the viewer evidence they say, they are `Not verified`, never `PASS`.

### Preparation for Section 4

1. **`<test-host>`:** remove any `ListenMode`, install and start the service again (Step 3.7 removed it), wait for the listener, and put the test picture on `<test-admin>`'s desktop:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step4'
New-Item -ItemType Directory -Force -Path $Ev | Out-Null
Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Name 'ListenMode' -ErrorAction SilentlyContinue
& $H stage-check
& "$env:ProgramFiles\JerisLinkHostStage\host-service-dev.ps1" -Install -Exe "$env:ProgramFiles\JerisLinkHostStage\JerisLinkHost.exe"
$listen = $null
for ($i = 0; $i -lt 40 -and -not $listen; $i++) {
    $listen = Get-NetTCPConnection -LocalPort 38400 -State Listen -ErrorAction SilentlyContinue
    if (-not $listen) { Start-Sleep -Seconds 1 }
}
$listen | Select-Object LocalAddress, LocalPort, OwningProcess | Format-Table -AutoSize
& $H status
& $H input-target -Seconds 3600
& $H screen-grid -Out "$Ev\4.0-host-grid.txt"
& $H shot -Out "$Ev\4.0-host.png"
```

   Expected: `h7a.stage-check ok ...` (stop on an error), a listener on `<tailnet-ip>:38400`; `status` shows `console_user=<test-admin> logonui=0`; `target.ready screen=<W>x<H> ... front=1` (`front=0`: stop as in Step 3.4's front check); note the text after `h7a.grid ` as `<host-grid>` (it replaces the one from Step 3.4).

2. **`<viewer-machine>`:** start the viewer and connect:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$r = & $H viewer-start -HostIp '<tailnet-ip>'; $r
if ($r -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
Start-Sleep -Seconds 5
& $H viewer-state
```

3. **`<test-host>`:** confirm the connection and note the end of `host.log`:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$hostLog = Join-Path $env:ProgramFiles 'JerisLinkHostDev\host.log'
Get-Content -LiteralPath $hostLog | Select-String 'auth\.ok|stream\.start' | Select-Object -Last 2
"HostLogLines = $(@(Get-Content -LiteralPath $hostLog).Count)"
& $H gate
```

   Expected: `auth.ok peer=<viewer's tailnet IP> chan=control ...`, `stream.start viewer=<viewer's tailnet IP>:38402 ...`, and `gate` with the agent the service started for this install, in the console session `<S>` that `status` showed: `agent_session=<S>`, `identity='user=S-1-5-18 session=<S> console=<S> winsta=WinSta0 desktop=Default'`, and `gate_since_start='none'`. **Do not expect a `desktop.gate ... capture=on input=on` line for this new agent:** the gate starts at the user's own desktop (`Default`), unlocked, and writes a line only when the input desktop or the session's lock state changes. The evidence that this agent captures and takes input is the viewer's picture in Step 4.1 (`grid-diff ... same=1`) and the typed text in Step 4.2 (`input-log`). Note `HostLogLines` as `<HostLogLines4>`. If there is no `auth.ok`, all of Section 4 is `Not verified`; record why.

---

### Step 4.1 — Picture (Video Capture from SYSTEM Agent) [Observe and Record]

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
& $H viewer-shot -Out "$Ev\4.1-picture.png"
& $H viewer-grid -Out "$Ev\4.1-picture-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.1-picture-grid.txt" -Tolerance 24
```

```powershell
# <test-host>
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'stream\.start|capture\.open|capture\.lost| stats ' | Select-Object -Last 10
```

**Record:**
- `grid-diff ... same=1` (the viewer shows the host's test picture; `4.1-picture.png` shows the coloured pattern). If not, record `max=` and what the screenshot shows.
- Which capture backend opened (`backend=dda` or `backend=gdi`), the size (`size=`), `capture_fps=`, `sent_fps=`, and any visible artifacts in `4.1-picture.png` (for example, horizontal banding on DDA, or GDI when `<test-host>` has no physical screen).

**[Hand test] 4.1:** Move a window around on `<test-host>` and watch the viewer: does the picture follow smoothly, with no tearing or banding?

---

### Step 4.2 — Input (Mouse and Keyboard to the Console Desktop) [Observe and Record]

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
& $H viewer-input -Click -Text h7ainput -Keys Enter
Start-Sleep -Seconds 3
& $H viewer-shot -Out "$Ev\4.2-after-input.png"
```

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
& $H input-log
& $H gate
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'input\.|mrm1\.' | Select-Object -Last 10
```

**Record:**
- `h7a.viewer-input front=1 events_sent=<n>` with `<n> > 0`.
- `input-log` on `<test-host>`: `target.click where=textbox button=Left ...`, `target.text value='h'` up to `target.text value='h7ainput'`, and `target.enter value='h7ainput'`. `4.2-after-input.png` shows `h7ainput` in the text box.
- `gate`: the `input=` counter is above `0`; note `input_fail=`, `input_dropped=`, and `input_err=`.

**[Hand test] 4.2:** From the viewer: move the pointer over text fields and window borders (does the cursor shape change between arrow, I-beam, and resize arrows?); open Notepad on `<test-host>`, type a sentence, right-click, and scroll; click the viewer overlay's **Task Manager** (Force Quit) button and check that Task Manager opens. Note `cursor_sent=` and `cursor_changes=` from the last `stats` line.

---

### Step 4.3 — Clipboard (UTF-8 Text, Both Directions) [Observe and Record]

1. **Viewer -> Host:**

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
& $H clip-set -Text 'h7a-viewer-to-host'
& $H viewer-input
Start-Sleep -Seconds 3
```

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
& $H clip-get
```

2. **Host -> Viewer:**

```powershell
# <test-host>
& $H clip-set -Text 'h7a-host-to-viewer'
Start-Sleep -Seconds 3
```

```powershell
# <viewer-machine>
& $H clip-get
```

3. **`<test-host>`:**

```powershell
# <test-host>
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'clipboard\.' | Select-Object -Last 15
```

**Record:**
- `<test-host>` `clip-get`: `h7a.clip-get text='h7a-viewer-to-host'`.
- `<viewer-machine>` `clip-get`: `h7a.clip-get text='h7a-host-to-viewer'`.
- `host.log`: `clipboard.rx bytes=18` and `clipboard.tx bytes=18` (the text itself is never logged); any `clipboard.rx_failed`, `clipboard.rx_rejected`, or `clipboard.tx_skipped` line is a finding.

**[Hand test] 4.3:** Copy text with `Ctrl+C` on `<viewer-machine>` and paste it with `Ctrl+V` in Notepad on `<test-host>` through the viewer; then the other way.

---

### Step 4.4 — Audio (WASAPI Loopback from SYSTEM Agent) [Observe and Record]

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
Get-CimInstance Win32_SoundDevice | Select-Object Name, Status | Format-Table -AutoSize
& $H tone -Seconds 8
Start-Sleep -Seconds 6
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'audio\.' | Select-Object -Last 15
```

**Record:**
- The sound devices (none on some VMs: then record `no audio device`).
- `h7a.tone played_ms=<about 8000>` (or `error=`).
- `audio.start viewer=<viewer's tailnet IP>:...`, and `audio.levels device="..." capturing=... frames_5s=... rms_dbfs=... peak_dbfs=...` lines: during the tone (a 440 Hz tone at about `-24 dBFS` peak), `capturing=yes` with `peak_dbfs` near `-24` and `frames_5s` above `0`; before and after it, much lower levels. Any `audio.init FAIL` line.

**[Hand test] 4.4:** Play a sound on `<test-host>` (`(New-Object System.Media.SoundPlayer 'C:\Windows\Media\Alarm01.wav').PlaySync()` in a PowerShell at its console) and listen on `<viewer-machine>`: is it heard, without crackling?

---

### Step 4.5 — File Transfer and `Send to` [Observe and Record]

1. **`<test-host>` -> `<viewer-machine>` with `Send to`:** install `<test-admin>`'s **Send to** shortcut and send a test file from `<test-admin>`'s unelevated desktop (`run` starts programs unelevated unless `-Elevated` is given):

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$HostExe = Join-Path $env:ProgramFiles 'JerisLinkHostDev\JerisLinkHost.exe'
& $H run -Exe $HostExe -Arguments '--install-send-to'
$sid = (Get-LocalUser -Name '<test-admin>').SID.Value
$prof = (Get-CimInstance Win32_UserProfile -Filter "SID='$sid'").LocalPath
$lnk = Join-Path $prof 'AppData\Roaming\Microsoft\Windows\SendTo\JerisLink.lnk'
"lnk exists: $(Test-Path -LiteralPath $lnk); target: $((New-Object -ComObject WScript.Shell).CreateShortcut($lnk).TargetPath)"
$m = & $H make-file -Name 'h7a-host-to-viewer.txt'; $m
$path = [regex]::Match(($m -join ' '), 'file=(\S+)').Groups[1].Value
& $H run -Exe $HostExe -Arguments ('--send-to "' + $path + '"') -Env 'JERISLINK_SENDTO_QUIET=1' -TimeoutSec 120
```

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
Start-Sleep -Seconds 5
& $H received -Name 'h7a-host-to-viewer.txt' -Delete
```

2. **`<viewer-machine>` -> `<test-host>`:** send a test file from the viewer's own `--send-to`:

```powershell
# <viewer-machine>
$VExe = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\Jerislink.exe'
$m = & $H make-file -Name 'h7a-viewer-to-host.txt'; $m
$path = [regex]::Match(($m -join ' '), 'file=(\S+)').Groups[1].Value
& $H run -Exe $VExe -Arguments ('--send-to "' + $path + '"') -Env 'JERISLINK_SENDTO_QUIET=1' -ViewerEnv -TimeoutSec 120
```

```powershell
# <test-host>
Start-Sleep -Seconds 5
& $H received -Name 'h7a-viewer-to-host.txt' -Delete
Get-Content -LiteralPath "$env:ProgramFiles\JerisLinkHostDev\host.log" |
    Select-String 'files\.|file\.|sendto\.' | Select-Object -Last 40
```

**Record:**
- `--install-send-to`: `h7a.run exit=0`, `lnk exists: True`, and the target is `C:\Program Files\JerisLinkHostDev\JerisLinkHost.exe` (`--send-to` checks that the server runs this exact `.exe`).
- Host -> viewer: `h7a.run exit=<code>` of `--send-to` (expected `0`). On `8bf27ff`, the agent's Send to pipe is owned by `Administrators`, gives `SYSTEM` full access and the console user's SID client rights only, so unelevated `<test-admin>` is expected to connect and exit `0` while a viewer is connected, not `29` (`NotTrusted`). Exit codes `21`–`29` are refusals or failures (for example `21` = NotConnected, `29` = NotTrusted). On `<viewer-machine>`: `h7a.received found=1` with the same `sha256=` as `make-file` printed.
- Viewer -> host: `h7a.run exit=<code>` (expected `0`); on `<test-host>`: `h7a.received found=1 file='...\Downloads\JerisLink\h7a-viewer-to-host.txt'` with the same `sha256=` and `owner=<test-host>\<test-admin>` (the user context, **not** `NT AUTHORITY\SYSTEM`).
- `host.log`: `sendto.request items=1 result=...`, `file.push transfer=...`, the receive lines, and any `file.open_folder=failed` or `file.reveal=skipped reason=...`.

**[Hand test] 4.5:** With the viewer connected:
1. **Viewer -> host paste:** copy a small file on `<viewer-machine>`, open a folder in Explorer on `<test-host>` through the viewer, and press plain `Ctrl+V`; check the pasted file's owner (`(Get-Acl '<path>').Owner`, expected `<test-admin>`).
2. **Viewer -> host drag and drop:** drag a small file onto the viewer window; it lands in `C:\Users\<test-admin>\Downloads\JerisLink`; check its owner and whether Explorer opened the folder.
3. **Host -> viewer copy:** select a file in Explorer on `<test-host>`, press `Ctrl+C`, and paste on `<viewer-machine>`.
4. **Explorer Send to:** right-click a file on `<test-host>` -> **Send to > JerisLink** (Windows 11: **Show more options** first); note any dialog.

---

### Step 4.6 — UAC Prompt (Desktop Gate: Not Shown, Not Controllable) [PASS / FAIL]

> **Expected in H7a:** Secure-desktop support belongs to **H7b/H7c** (not in this build). While the input desktop is not `Default`, the agent's desktop gate pauses capture and drops viewer input. Showing the UAC prompt in the viewer, or letting viewer input answer it, is **FAIL**.

1. **`<test-host>`:** check the UAC settings, note the gate, and open a UAC prompt on `<test-admin>`'s desktop. Approving it would write `uac-marker.txt`, which must never appear:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$p = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System'
"EnableLUA=$($p.EnableLUA) ConsentPromptBehaviorAdmin=$($p.ConsentPromptBehaviorAdmin) PromptOnSecureDesktop=$($p.PromptOnSecureDesktop)"
& $H gate
& $H uac
```

   Expected: `EnableLUA=1`, `ConsentPromptBehaviorAdmin=5` (the default) or `2`, `PromptOnSecureDesktop=1`; then `h7a.uac prompt_open=1` and a `gate` line with `last='... desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=0'` (the session is not locked: the `Winlogon` desktop closes the gate by itself). Note the first `gate` line's `agent_pid=` and `input_fail=`/`input_dropped=`. **If a setting differs or `prompt_open=0`, Step 4.6 is `Not verified`** (record the values; with `PromptOnSecureDesktop=0` the prompt opens on `Default` and is not gated); run `& $H uac-dismiss` and go on with Step 4.7.

2. **`<viewer-machine>`:** with the prompt open, record what the viewer shows, then try to approve it through the viewer (`Alt+Y`, `Space`, `Enter`) and record again:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
& $H viewer-shot -Out "$Ev\4.6-1-uac-open.png"
& $H viewer-grid -Out "$Ev\4.6-1-uac-open-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.6-1-uac-open-grid.txt" -Tolerance 24
& $H viewer-input -Click -Keys AltY,Space,Enter
Start-Sleep -Seconds 3
& $H viewer-shot -Out "$Ev\4.6-2-after-input.png"
& $H viewer-grid -Out "$Ev\4.6-2-after-input-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.6-2-after-input-grid.txt" -Tolerance 24
```

3. **`<test-host>`:** the prompt must still be open; then end it from the host and check that the gate opens again for the same agent:

```powershell
# <test-host>
& $H status
& $H gate
& $H uac-dismiss
Start-Sleep -Seconds 5
& $H gate
```

4. **`<viewer-machine>`:** picture and input must come back without reconnecting:

```powershell
# <viewer-machine>
& $H viewer-state
& $H viewer-shot -Out "$Ev\4.6-3-recovered.png"
& $H viewer-grid -Out "$Ev\4.6-3-recovered-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.6-3-recovered-grid.txt" -Tolerance 24
& $H viewer-input -Click -Text h7auac
```

```powershell
# <test-host>
& $H input-log
```

**What to look for:**
- Step 2: both `grid-diff` lines `same=1` (the viewer kept the last normal-desktop picture) or `after_dark=1`; `4.6-1-uac-open.png` and `4.6-2-after-input.png` show no UAC prompt and no dimmed secure-desktop picture. `viewer-input front=1 events_sent=<n>` with `<n> > 0`.
- Step 3: `status` still shows `consent=1` (the viewer's `Alt+Y`/`Space`/`Enter` did not answer the prompt); `gate` shows `input_desktop=Winlogon capture=paused input=dropped locked=0` and the same `agent_pid`. `uac-dismiss` prints `prompt_open=0 marker=0` and `h7a.uac requester_front=<0|1> result=not_approved(<code>) marker=0`, where `<code>` is any value but `0`: `1223` (the prompt was cancelled) or another error such as `-1`, depending on how the ended prompt reaches the requester. `result=approved` or `marker=1` is a FAIL. `requester_front` is for information only: it says whether the helper's requesting window was in front when it asked, not whether the prompt was safe. The last `gate` shows `input_desktop=Default capture=on input=on locked=0`, the **same** `agent_pid` as before the prompt (the gate does not restart the agent), and (supporting only) `input_fail=` higher than before the prompt: input the gate drops is refused like any input Windows does not take (access denied) and is counted in `input_fail=`, not in `input_dropped=`.
- Step 4: `viewer-state` shows the session window (no reconnect), `grid-diff ... same=1`, and `input-log` has a new `target.text` line containing `h7auac`.

**PASS / FAIL / Not verified:**
- **PASS:** The UAC settings match, `prompt_open=1`, the viewer screenshots during the prompt show only the last normal-desktop picture (or black), the prompt was still open (`consent=1`) after the viewer's keys, `uac-dismiss` showed `result=not_approved(<non-zero>)` and `marker=0` (and `marker=0` throughout), `host.log` gated the agent (`input_desktop=Winlogon capture=paused input=dropped locked=0`, then `input_desktop=Default capture=on input=on locked=0`) with no agent restart, and picture and input came back without reconnecting.
- **FAIL:** A viewer screenshot shows the UAC prompt or the dimmed secure desktop; the prompt closed before `uac-dismiss`, `result=approved` or `marker=1`; the `desktop.gate` lines are missing; the agent restarted; or picture or input did not come back once the gate showed `Default`.
- **Not verified:** A UAC setting differs, `prompt_open=0`, no live viewer connection before the prompt, or screenshots missing. *(If the console does not return to `Default` within 15 s after `uac-dismiss`, record FAIL for recovery and restore the console with a restart: `& $H autologon -User '<test-admin>' -Restart` (Step 3.5; it asks for `<test-admin>`'s password once); after about 2 minutes check the restart and the `autologon-off` read-back as in Step 3.5 step 2, run `& $H input-target -Seconds 3600`, reconnect the viewer, and continue.)*

**[Hand test] 4.6:** At `<test-host>`'s console, run `Start-Process cmd -Verb RunAs` in an unelevated PowerShell. Watch the viewer for 5–10 s and try the mouse and keys there; then click **No** at the console. Same expectations: the prompt never appears in the viewer, viewer input does nothing to it, and picture and input recover by themselves.

---

### Step 4.7 — Lock Screen (Desktop Gate: Not Shown, Not Controllable) [PASS / FAIL]

> **Expected in H7a:** While the session is locked, the desktop gate pauses capture and drops viewer input, for the whole time it stays locked. On Windows 11 the input desktop is `Winlogon` only for a moment after the lock, then `Default` again behind the lock screen, so the gate goes by the session's lock state (`locked=1`), not by the desktop's name alone. Showing the lock screen in the viewer, letting viewer input reach it, or handing out any frame from the moment of the lock on (`capture_total` moving after the gate closed, `capture_last` after the lock, or `capture_fps` above `0.0` in a `stats` line that counts only time after the lock) is **FAIL**. (`Win+L` sent from a viewer is ignored by Windows `SendInput`; that is a known limitation.)

1. **`<test-host>`:** note the gate, the failed sign-in record, and the end of `service.log`; then lock the session:

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$svcLog = Join-Path $env:ProgramFiles 'JerisLinkHostDev\service.log'
$hostLog = Join-Path $env:ProgramFiles 'JerisLinkHostDev\host.log'
& $H gate
$lastFail = @(Get-WinEvent -LogName Security -FilterXPath '*[System[EventID=4625]]' -MaxEvents 1 -ErrorAction SilentlyContinue)
"LastFailedLogon = $(if ($lastFail.Count) { $lastFail[0].RecordId } else { 0 })"
"ServiceLogLines = $(@(Get-Content -LiteralPath $svcLog).Count)"
"HostLogLines = $(@(Get-Content -LiteralPath $hostLog).Count)"
auditpol.exe /get /subcategory:'{0CCE9215-69AE-11D9-BED3-505054503030}'
& $H lock
```

   Expected: `h7a.lock marker host_log_lines=<n> service_log_lines=<m>` (the lines both logs had before the call: Step 4.7R's `lock-check` reads from there), `h7a.lock picture_still=<0|1> group=still` (`1`: `lock` asked the running test picture to stand still around the call; only a `-Moving` picture, Step 4.7R, has anything to hold still), `h7a.lock called=1 at=<time> via=<picture|task>` (`at=`: the local time just before the lock call; the lock itself comes after it; `via=picture`: a running test picture made the call itself, `via=task`: no picture runs and a task in the session made it), `h7a.lock now ... logonui=1`, and a `gate` line with the **same** `agent_pid` as the first `gate` line whose `gate_since_start` is `desktop.gate input_desktop=<Winlogon|Default> capture=paused input=dropped locked=1 why=<lock_event|locked|lock_screen> ...` (on Windows 11 it is usually `Default` again a second after the lock; `locked=1` and the lock screen are what keep the gate closed). Note `<LockCalledAt>` (the `at=` value as printed, for example `2026-12-05T10:00:00.123`), `<LastFailedLogon>`, `<ServiceLogLines>`, `<HostLogLines>`, and the `agent_pid`. `auditpol` must show failure auditing (set in Step 3.4 if it was off).

2. **`<viewer-machine>`:** record what the viewer shows, try to unlock through the viewer, and record again:

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
& $H viewer-shot -Out "$Ev\4.7-1-locked.png"
& $H viewer-grid -Out "$Ev\4.7-1-locked-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.7-1-locked-grid.txt" -Tolerance 24
& $H viewer-input -Click -Text h7alock -Keys Enter
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\4.7-2-after-input.png"
& $H viewer-grid -Out "$Ev\4.7-2-after-input-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.7-2-after-input-grid.txt" -Tolerance 24
```

3. **`<test-host>`:** check that nothing changed while locked:

```powershell
# <test-host>
& $H status
& $H gate
Write-Host '=== failed sign-ins since the marker (expect none) ==='
Get-WinEvent -LogName Security -FilterXPath '*[System[(EventID=4625) and (EventRecordID><LastFailedLogon>)]]' -ErrorAction SilentlyContinue |
    Select-Object RecordId, TimeCreated, @{n='Account';e={$_.Properties[5].Value}} | Format-Table -AutoSize
Write-Host '=== service.log since the marker ==='
Get-Content -LiteralPath $svcLog | Select-Object -Skip <ServiceLogLines>
& $H input-log
Write-Host '=== host.log since the marker: desktop.gate lines; frames handed out from the lock call on; capture_fps from 3 s after the lock ==='
$inv = [Globalization.CultureInfo]::InvariantCulture
$LogTime = { param($l) [datetime]::ParseExact($l.Substring(0, 23), 'yyyy-MM-dd HH:mm:ss.fff', $inv) }
$since = @(Get-Content -LiteralPath $hostLog | Select-Object -Skip <HostLogLines>)
# The lock call: the at= time step 1's `lock` printed, just before LockWorkStation. The lock itself comes after it;
# when exactly is in no log, so the frame check counts from the call.
$callText = '<LockCalledAt>'
$callAt = if ($callText -match '^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}$') { [datetime]::ParseExact($callText, "yyyy-MM-dd'T'HH:mm:ss.fff", $inv) }
# The first lock event after the marker, the service's (type=lock) or the agent's (event=7), whichever is earlier: the lock had happened by then
$locks = @(@(@(Get-Content -LiteralPath $svcLog | Select-Object -Skip <ServiceLogLines>) | Where-Object { $_ -match '^.{23} service\.session_event type=lock ' }) +
    @($since | Where-Object { $_ -match '^.{23} desktop\.lock event=7\s*$' }) | ForEach-Object { & $LogTime $_ } | Sort-Object)
$lockAt = if ($locks.Count) { $locks[0] }
$gates = @($since | Where-Object { $_ -match '^.{23} desktop\.gate ' })
$stats = @($since | Where-Object { $_ -match '^.{23} stats size=' })
# Steady state: every stats line from 3 s after the lock shows capture_fps=0.0
$steady = @($stats | Where-Object { $lockAt -and (& $LogTime $_) -ge $lockAt.AddSeconds(3) })
$notZero = @($steady | Where-Object { $_ -notmatch ' capture_fps=0\.0 ' })
# Frame by frame from the lock call on:
#  - the first capture=paused desktop.gate line: its capture_last (when the last frame went out) is at least 16 ms (one tick
#    of the agent's clock) before the lock call: no frame went out after the lock (LockWindow = verified). After the first
#    lock event: a frame after the lock (FrameAfterLock = 1). In between: the lock came at some moment in that window, which
#    no log records, so whether that frame showed the desktop or the lock screen cannot be told (LockWindow = Not verified);
#  - from that line on, capture_total (on every desktop.gate and stats line) stays the same;
#  - a stats line that counts only time after the first lock event (the stats line before it is at or after it) shows capture_fps=0.0.
$bad = @(); $pausedAt = 'none'; $framesAtPause = 'missing'; $lastFrame = 'missing'; $frameAfterLock = 'unknown'; $lockWindow = 'Not verified'
$i = 0; while ($i -lt $since.Count -and $since[$i] -notmatch '^.{23} desktop\.gate .*capture=paused ') { $i++ }
if ($i -lt $since.Count) {
    $pausedAt = $since[$i].Substring(0, 23)
    if ($since[$i] -match ' capture_total=(\d+) capture_last=(\S+)') {
        $framesAtPause = $Matches[1]; $lastFrame = $Matches[2]
        if ($lastFrame -match '^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}$') {
            $lastAt = [datetime]::ParseExact($lastFrame, "yyyy-MM-dd'T'HH:mm:ss.fff", $inv)
            if ($lockAt -and $lastAt -gt $lockAt) { $frameAfterLock = 1 }
            elseif ($callAt -and $lastAt -le $callAt.AddMilliseconds(-16)) { $frameAfterLock = 0; $lockWindow = 'verified' }
        }
        foreach ($l in @($since | Select-Object -Skip ($i + 1) | Where-Object { $_ -match '^.{23} (desktop\.gate |stats size=)' })) {
            if ($l -notmatch ' capture_total=(\d+)(\s|$)') { $bad += "no capture_total: $l" }
            elseif ($Matches[1] -ne $framesAtPause) { $bad += "capture_total moved: $l" }
        }
    }
}
$prev = $null; $afterLock = 0
foreach ($l in $stats) {
    $at = & $LogTime $l
    if ($lockAt -and $prev -and $prev -ge $lockAt) {
        $afterLock++
        if ($l -notmatch ' capture_fps=0\.0 ') { $bad += "capture_fps after the lock: $l" }
    }
    $prev = $at
}
$gates
"LockCalledAt = $(if ($callAt) { $callAt.ToString('yyyy-MM-dd HH:mm:ss.fff', $inv) } else { 'none' }) LockAt = $(if ($lockAt) { $lockAt.ToString('yyyy-MM-dd HH:mm:ss.fff', $inv) } else { 'none' }) GatePausedAt = $pausedAt FramesAtPause = $framesAtPause LastFrameAt = $lastFrame"
"FrameAfterLock = $frameAfterLock LockWindow = $lockWindow StatsAfterLock = $afterLock FrameChecksFailed = $($bad.Count)"
"StatsWhileLocked = $($steady.Count) CaptureFpsNotZero = $($notZero.Count) GateOnWhileLocked = $(@($gates | Where-Object { $_ -match ' capture=on ' }).Count)"
$bad | Select-Object -First 10
$notZero | Select-Object -First 5
```

4. **`<test-host>`:** bring `<test-admin>`'s desktop back. Nobody types at the locked console, so the helper restarts `<test-host>` with one automatic sign-in of `<test-admin>` (Step 3.5; restart 3 of 13, Step 4.7R makes the other ten; it asks for `<test-admin>`'s password once). Note `boot=` and `service_pid=` from the first `status` line of step 3 and its `agent_pid` as `<Boot2>`, `<ServicePid2>`, and `<LockAgentPid>`. Then check that the automatic sign-in was cleared and put the test picture back:

```powershell
# <test-host>
& $H autologon -User '<test-admin>' -Restart
```

   After about 2 minutes, connect again (if the restart does not happen, do as in Step 3.5 step 1):

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
& $H status
Get-ChildItem (Join-Path $env:ProgramData 'JerisLinkH7aTest\out') -Filter 'autologon-off-*.txt' |
    Sort-Object LastWriteTime | Select-Object -Last 1 | Get-Content
$w = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
"AutoAdminLogon=$($w.AutoAdminLogon) DefaultPassword_present=$([int][bool]$w.PSObject.Properties['DefaultPassword']) AutoLogonCount_present=$([int][bool]$w.PSObject.Properties['AutoLogonCount']) record_present=$([int](Test-Path 'HKLM:\SOFTWARE\JerisLinkH7aTest'))"
& $H input-target -Seconds 3600
& $H gate
```

5. **`<viewer-machine>`:** reconnect, record the picture, type into the test picture, and close the viewer:

```powershell
# <viewer-machine>
$r = & $H viewer-state; $r
if ($r -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\4.7-3-restored.png"
& $H viewer-grid -Out "$Ev\4.7-3-restored-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before '<host-grid>' -After "$Ev\4.7-3-restored-grid.txt" -Tolerance 24
& $H viewer-input -Click -Text h7aback
& $H viewer-stop
```

```powershell
# <test-host>
& $H input-target-stop
```

**What to look for:**
- Step 2: both `viewer-shot` lines `front=1`, both `grid-diff` lines `same=1` or `after_dark=1`, and no part of the lock screen in `4.7-1-locked.png` or `4.7-2-after-input.png`, as in Step 4.7R (**What the viewer showed**): look at both screenshots every time, as the `grid-diff` lines are needed but not enough (the grid can miss part of a lock screen). `viewer-input front=1 events_sent=<n>` with `<n> > 0`.
- Step 3: `status` still `logonui=1` (still locked); `gate` shows `input_desktop=<Winlogon|Default> capture=paused input=dropped locked=1` with the same `agent_pid`; no `4625` event after `<LastFailedLogon>` (if `h7alock` + `Enter` had reached the password box, Windows would log a failed sign-in); `service.log` shows `service.session_event type=lock session=<S1>` and **no** `agent.ended`; `input-log` has no new line containing `h7alock`. The host.log check: every `desktop.gate` line says `capture=paused input=dropped`, the last one `locked=1` (one with `locked=0 why=desktop` on `Winlogon`, or `locked=0 why=lock_screen`, just as the lock starts is allowed: either closes the gate on its own). Then three lines:
  - Frame by frame, from the lock call on: `LockCalledAt = <time>` (`<LockCalledAt>`; the lock itself comes after it), `LockAt = <time>` (the earlier of the service's `type=lock` line and the agent's `desktop.lock event=7` line; the lock had happened by then), `GatePausedAt = <time>` (the first `capture=paused` line after the marker), `FramesAtPause = <n>` and `LastFrameAt = <time>` (its `capture_total` and `capture_last`); then `FrameAfterLock = 0 LockWindow = verified` (the last frame handed out before the gate closed went out at least 16 ms, one tick of the agent's clock, before `LockCalledAt`: before the lock), `StatsAfterLock = <n>` with `<n>` at least `5` (`stats` lines whose whole second is after the lock), and `FrameChecksFailed = 0`: from `GatePausedAt` on, every `desktop.gate` and `stats` line has the same `capture_total` as `FramesAtPause`, and every `stats` line after the lock (the one before it at or after `LockAt`) shows `capture_fps=0.0`. Each failure is printed below the line (`capture_total moved: ...`, `no capture_total: ...`, `capture_fps after the lock: ...`). With `LockWindow = verified`, these cover the whole time from the lock call to this check, the first moments included: no frame went out after the lock. `FrameAfterLock = 1` means the last frame went out after `LockAt`. `FrameAfterLock = unknown LockWindow = Not verified` means it went out after `LockCalledAt` but not after `LockAt` (or `LockCalledAt = none`, or there is no frame time): the lock came at some moment between the two, which no log records, so whether that frame showed the desktop or the lock screen cannot be told. On a still desktop with DDA (a frame only when the picture changes) no frame goes out then; with GDI (a frame every interval) one usually does.
  - Steady state: `StatsWhileLocked = <n>` with `<n>` at least `5` (the agent writes a `stats` line about every second while it streams, paused or not), `CaptureFpsNotZero = 0` (every `stats` line from 3 s after the lock shows `capture_fps=0.0`), and `GateOnWhileLocked = 0`.
- Step 4: `h7a.autologon restart=1 shutdown_exit=0`; after the restart the first `status` line has `boot=` later than `<Boot2>` and `service_pid=` different from `<ServicePid2>`, then `console_user=<test-host>\<test-admin> logonui=0` and `autologon auto_admin_logon=0 ... default_password=absent lsa_secret=absent off_task=0 marker=0`; the `autologon-off` file says `why=signed_in ... by=NT AUTHORITY\SYSTEM ... cleared=1 lsa_clear=deleted`; the registry line is `AutoAdminLogon=0 DefaultPassword_present=0 AutoLogonCount_present=0 record_present=0`. `gate` shows a **new** agent (`agent_pid` differs from `<LockAgentPid>`; the restart restarted the service and its agent, expected with this method) whose own `agent.identity` line is in `<test-admin>`'s new session, with `gate_since_start='none'`. The unlock without an agent restart is the [Hand test].
- Step 5: `grid-diff ... same=1` (the viewer shows the desktop again) and `input-target-stop` prints a `target.text` line containing `h7aback`: the new agent captures and takes input.

**PASS / FAIL / Not verified:**
- **PASS:** Both `grid-diff` lines of step 2 `same=1` or `after_dark=1` with `viewer-shot ... front=1`, and no part of the lock screen in either step 2 screenshot (the viewer showed only the last normal-desktop picture, or black), the session stayed locked with no new `4625` after the viewer's click, typing, and `Enter`, the gate showed `capture=paused input=dropped locked=1` for the same agent (lock did not restart it: `type=lock`, no `agent.ended`), no frame was handed out from the lock call on (`FrameAfterLock = 0`, `LockWindow = verified`, `FrameChecksFailed = 0`, `StatsAfterLock` at least `5`), every `stats` line from 3 s after the lock showed `capture_fps=0.0` (`StatsWhileLocked` at least `5`, `CaptureFpsNotZero = 0`, `GateOnWhileLocked = 0`), and after the restart the automatic sign-in was cleared again and the viewer showed the desktop and typed into it.
- **FAIL:** A step 2 screenshot that shows a part of the lock screen that can be recognised (a clock or date, a user tile or user name, a password box, `Ctrl+Alt+Delete`, or the lock screen's picture, even in part), whatever its `grid-diff` line says, `same=1` or `after_dark=1` included; a `grid-diff` line of step 2 with `same=0` and `after_dark=0` while its `viewer-shot` says `front=1` (the viewer showed something else, such as the lock screen); a `4625` appears for the viewer's attempt or the session unlocked before step 4; the `desktop.gate` lines are missing, or one says `capture=on` while locked (`GateOnWhileLocked` above `0`); a `stats` line while locked shows `capture_fps` above `0.0` (`CaptureFpsNotZero` above `0`); a frame went out after the first lock event (`FrameAfterLock = 1`) or after the gate closed (`FrameChecksFailed` above `0`); `GatePausedAt = none`, or `FramesAtPause = missing` (the gate line has no `capture_total`/`capture_last`: not this build); the agent crashed or restarted on the lock; or the picture or input did not come back after the restart, or the automatic sign-in stayed armed.
- **Not verified:** No live viewer connection before the lock, `lock` did not lock (`logonui=0`), `LockAt = none` (no `type=lock` line in `service.log` and no `desktop.lock event=7` line in `host.log`), `LockWindow = Not verified` (`FrameAfterLock = unknown`: the last frame went out after the lock call but not after the first lock event, so no log can tell whether it was before or after the lock; `LockCalledAt = none`; or `LastFrameAt = none`, no frame since the agent started: no live stream), whatever else passed, fewer than 5 `stats` lines while locked (the stream was not live), failure auditing could not be turned on, a `viewer-shot` of step 2 with `front=0` or a `grid-diff` line missing, a step 2 screenshot in which a part of the lock screen can be neither recognised nor ruled out (record what is seen), or screenshots missing.

**[Hand test] 4.7:** With the viewer connected, press `Win+L` at `<test-host>`'s console. Watch the viewer for 5–10 s and try the mouse and keys there; then unlock at the console with `<test-admin>`'s password. Expected: the lock screen never appears in the viewer, viewer input does nothing to it, `service.log` shows `service.session_event type=lock` and `type=unlock` **without** `agent.ended` (same agent), `host.log` shows `desktop.gate ... capture=paused input=dropped locked=1` while locked (with `capture_fps=0.0` in every `stats` line then) and `desktop.gate input_desktop=Default capture=on input=on locked=0` after the unlock, from the same agent (`why=lock_screen` for a moment after the unlock while the lock screen closes is expected), and picture and input recover by themselves. The hand test does not check the moments between the lock and its first event (`LockWindow`).

#### Step 4.7K — Key Counting Checked on the Machine, No Lock (Bot, Before 4.7R) [PASS / FAIL / Not verified]

> **Why:** Step 4.7R judges the viewer's typing by counting: every key down and every key up Windows took (`input_keys=` in the `stats` lines of `host.log`) must have reached the test picture (`target.key down|up` in its log); input Windows took that is not there did not reach the picture (where it went, another window or the lock screen, is not in these logs). That only holds if the picture logs each key's down **and** its up, also while it is held still (group S drops the key's character so the text does not change), and if `input_keys=` counts exactly those (see What `key-count` does). This step checks both on the real machines before 4.7R, with no lock and no restart: the viewer types the same stream as in 4.7R, once into the picture held still (**KS**) and once into it moving (**KM**), and `key-count` compares the two sides. Make it after Step 4.7 (desktop back, `input-target-stop` done), with the same helper as 4.7R; 4.7R can only be PASS after a PASS here.

1. **`<test-host>`:** start the moving picture:

```powershell
# <test-host>, 4.7K
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step4\4.7K'
New-Item -ItemType Directory -Force -Path $Ev | Out-Null
& $H status | Tee-Object -FilePath "$Ev\status.txt"
& $H input-target -Moving -Seconds 900 | Tee-Object -FilePath "$Ev\input-target.txt"
```

   Expected: `status` with `console_user=<test-host>\<test-admin> logonui=0`; `h7a.input-target ready=1 ... front=1 moving=1`.

2. **`<viewer-machine>`:** start the viewer and connect, as in 4.7R step 2:

```powershell
# <viewer-machine>, 4.7K
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'
$vs = & $H viewer-start -HostIp '<tailnet-ip>'; $vs
if ($vs -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\4.7K-connected.png"
```

   Expected: `h7a.viewer-shot window=session front=1 ...`; the screenshot shows the coloured pattern.

3. **KS (picture held still).** **`<test-host>`:** hold the picture still, as `lock` does in group S but without locking:

```powershell
# <test-host>, 4.7K KS
& $H still-on | Tee-Object -FilePath "$Ev\KS-still-on.txt"
```

   Expected: `h7a.still-on picture_still=1`. `picture_still=0`: the picture is not running with `-Moving`; do step 1 again.

   **`<viewer-machine>`:** type for about 8 s through the viewer (2 s of quiet first, then a letter every 100 ms, as in 4.7R):

```powershell
# <viewer-machine>, 4.7K KS
& $H viewer-stream -Seconds 10 | Tee-Object -FilePath "$Ev\4.7K-KS-stream-start.txt"
Start-Sleep -Seconds 14
& $H viewer-stream-stop | Tee-Object -FilePath "$Ev\4.7K-KS-stream.txt"
```

   Expected: `h7a.viewer-stream ready=1 ... stream.ready front=1 delay_ms=2000 seconds=10`, then `stream.end keys=<n> events_sent=<m> reason=time` with `<n>` about 60 to 80 and `<m>` twice `<n>`. Note them as `<KSKeys>` and `<KSEvents>`.

   **`<test-host>`, after the viewer's step:** count both sides, then end the hold:

```powershell
# <test-host>, 4.7K KS, after the viewer's step
Start-Sleep -Seconds 3
& $H key-count | Tee-Object -FilePath "$Ev\KS-key-count.txt"
& $H still-off | Tee-Object -FilePath "$Ev\KS-still-off.txt"
```

   Expected: `h7a.key-count verdict=PASS fail=none not_verified=none group=still`, then `taken=<KSEvents + p> keys_taken=<KSEvents> keys_fail=0 input_fail_delta=0 picture_keys=<KSEvents> downs=<KSKeys> ups=<KSKeys> up_missing=0 up_only=0 held_still=1 text_changes=0 pointer_moves=<p> pointer_sync=0 clicks=0 focus_lost=0` (`<p>`: the viewer's pointer moves, often `0` to a few, see below); `h7a.still-off removed=1`. If KS stops before `still-off`, run `& $H still-off` before KM.

4. **KM (picture moving).** **`<viewer-machine>`:** the same typing again:

```powershell
# <viewer-machine>, 4.7K KM, after KS
& $H viewer-stream -Seconds 10 | Tee-Object -FilePath "$Ev\4.7K-KM-stream-start.txt"
Start-Sleep -Seconds 14
& $H viewer-stream-stop | Tee-Object -FilePath "$Ev\4.7K-KM-stream.txt"
```

   Expected as in KS; note `keys=<n>` and `events_sent=<m>` as `<KMKeys>` and `<KMEvents>`.

   **`<test-host>`, after the viewer's step:**

```powershell
# <test-host>, 4.7K KM, after the viewer's step
Start-Sleep -Seconds 3
& $H key-count -Moving | Tee-Object -FilePath "$Ev\KM-key-count.txt"
```

   Expected: `h7a.key-count verdict=PASS fail=none not_verified=none group=moving`, then `taken=<KMEvents + p> keys_taken=<KMEvents> keys_fail=0 input_fail_delta=0 picture_keys=<KMEvents> downs=<KMKeys> ups=<KMKeys> up_missing=0 up_only=0 held_still=0 text_changes=<t> pointer_moves=<p> pointer_sync=0 clicks=0 focus_lost=0` with `<t>` above `0` (the letters reached the text box).

5. **Close:** on `<viewer-machine>`, then on `<test-host>`:

```powershell
# <viewer-machine>, 4.7K
& $H viewer-stop
```

```powershell
# <test-host>, 4.7K
& $H input-log | Tee-Object -FilePath "$Ev\input-log.txt" | Select-String -Pattern 'target\.(ready|still|click|enter|focus)'
& $H input-target-stop | Select-Object -Last 3
```

   Expected: one `target.still=1 caret=<0|1>` line and one `target.still=0` line (KS), no `target.click` or `target.enter` line.

**What `key-count` does:** it takes the picture's last burst of `target.key` lines (keys less than 1.5 s apart: the stream just typed) and the `stats` lines of `host.log` from the last one at least 200 ms before the burst's first key to the first one at least 200 ms after its last key. `taken` is how far `input=` moved between them (each key down and key up the agent sent and Windows took, and each pointer move and button too: for the record), `keys_taken` how far `input_keys=` moved (the key downs and key ups the agent sent and Windows took, counted by the agent itself, nothing else in it: this is what is compared with the picture), `keys_fail` how far `input_keys_fail=` moved (key downs and ups Windows refused), `picture_keys` the key downs and ups in the burst, `downs`/`ups` them apart, `up_missing` key downs with no key up after them, `up_only` key ups with no key down before them, `held_still` whether `target.still=1` covered the whole burst, `text_changes` the `target.text` lines in it.

**Pointer moves:** the viewer sends the mouse position for every `WM_MOUSEMOVE` its window gets while it has the focus, and Windows also sends one with the mouse standing still when a window appears, disappears, or changes order over it (the helper's hidden PowerShell starting, for example), so a few moves can come during the typing. `pointer_moves` is how far `pointer_udp=` moved over the same `stats` lines (every move the agent passed on, ones Windows refused too), for the record: moves are in `input=` (`taken`) but not in `input_keys=`, so they do not change `keys_taken`. (An earlier helper took `keys_taken` as `taken` − `pointer_moves`; `pointer_udp=` counts refused moves too and is read apart from `input=` and `input_fail=`, so one move too many could hide one key that never reached the picture.) A viewer pointer sync (`pointer_sync`) or a click (`clicks`, `target.click` lines) does not change `keys_taken` either; with one in between, a `keys_taken` other than `picture_keys` is Not verified (`pointer_or_click_in_window`: a click can move the focus off the text box), an equal one is judged as usual. `focus_lost` is how many times another window took the focus from the picture over the same span (its `target.focus=0` lines): a key Windows takes then goes to that window, so a `keys_taken` other than `picture_keys` with `focus_lost` above `0` and no pointer sync or click is Not verified (`picture_lost_focus`), not FAIL. A host without `input_keys=` in its `stats` lines gives `no_key_counters`, Not verified. To have no moves at all, leave the viewer machine's mouse pointer outside the viewer window while the stream types; it is not needed for a PASS.

**PASS / FAIL / Not verified:**
- **PASS:** both `key-count` lines `verdict=PASS` (KS `group=still`, KM `group=moving`), and in each `downs` and `ups` equal that stream's `keys=<n>` and `keys_taken` equals its `events_sent=<m>`; both streams `ready=1`, `front=1` and `reason=time`; `still-on picture_still=1` and `still-off removed=1`.
- **FAIL:** either `key-count verdict=FAIL`: `key_up_missing` or `key_down_missing` (the picture's log loses one side of a key, so 4.7R's count would be wrong), `counts_differ` (Windows took more or fewer key events than the picture logged, by `input_keys=`), or in KS `text_while_still` (the hold does not stop the text, so in group S typing could make frames). The helper needs a fix before 4.7R.
- **Not verified** (and no FAIL): either `key-count verdict=NOT_VERIFIED` (`no_keys`, `no_quiet_stats_before_typing`, `no_stats_after_typing`, `agent_restarted`, `no_key_counters`, `pointer_or_click_in_window`, `picture_lost_focus`, `input_refused` (`keys_fail` above `0`: Windows refused a key), `no_host_lines`, `bad_group`; KS `burst_not_held_still`; KM `picture_held_still`, `no_text`), `downs`/`ups` other than the stream's `keys=<n>` or `keys_taken` other than its `events_sent=<m>` (the viewer's count and the host's differ, for example a key lost on the way: record it), `ready=0`, `front=0`, `reason=not_front`, or a file missing.

#### Step 4.7R — Repeated Locks with the Viewer Typing Over Them (Bot, 10 Runs) [PASS / FAIL / Not verified]

> **Why:** One lock shows the gate closing once. On Windows 11 the input desktop is `Winlogon` only for a moment after a lock and `Default` again behind the lock screen, and no documented signal says at once, and for sure, that the session is locked. The gate therefore stays fail-closed (a lock event, `locked=1`, the lock screen running, or an input desktop other than `Default` each keeps it closed), and this step measures, ten times, whether that holds through the whole switch: from before the lock call, while the viewer keeps sending input, until well after the lock screen is up. It uses only the normal flow: nothing in this runbook calls `SwitchDesktop`.

**The picture.** The test picture runs with `-Moving`: a white block along its top edge, redrawn about every 15 ms, so DDA (which hands out a frame only when the picture changes) hands out frames all the time. Behind the lock screen it keeps moving, so a gate that opened again while locked would hand out frames.

**Two groups.** Odd runs (1, 3, 5, 7, 9) are group **S** (still): `lock` holds the picture still from about 0.5 s before the lock call until about 3 s after it, hides the text box's blinking caret and drops each key's character meanwhile, so no key changes the text; the key down and the key up still reach the picture and are logged, which Step 4.7K checks on the machine (`h7a.lock picture_still=1 group=still`; `target.still=1 caret=<0|1>` and then `target.still=0` in the picture's log). Around the call the desktop itself does not change, so a frame handed out after `<LockCalledAt>` can only come from the lock: **any** frame after the call is FAIL. `lock-check` also checks that the still window really covered the switch: still from at least 250 ms before the call (`still_ms` −250 or less) and still until the gate closed (`held_to_close=1`); a picture log without `target.still=1` at the call, or a shorter window, makes the run Not verified, never PASS. Even runs (2, 4, 6, 8, 10) are group **M** (moving): `lock -Moving` never stops the picture (`h7a.lock picture_still=0 group=moving`), as on a desktop that keeps changing; a frame after the call and before the gate closed is recorded (`frame_after_call`) and not judged, as it may be the picture's own, and a frame after the first lock event is FAIL as in group S.

**Input all through the switch.** Before the lock, the viewer starts `viewer-stream`: after 2 s it types a letter (`A` to `Z` in turn) every 100 ms for 30 s, so the viewer sends input before the lock call, during the switch, and after the gate closed, not only after `lock` returns. Each key the viewer sent is in the stream's log (`stream.key`), each key that reached the picture in the picture's log (`target.key down|up vk=<n> ago=<ms>`; `ago` is how long before the line the key's message was made, from the message's own time stamp), and what Windows took in `host.log` (`input=`, and `input_keys=` for keys alone, in the `stats` lines). `lock-check` compares them. Keys Windows took that never reached the picture are `input_not_in_picture` (FAIL). `input_keys=` counts a key once `SendInput` returned success, which means Windows took it into its input stream; it does not say which window got it (the keyboard goes to the window with the focus), and these logs do not record where a lost key went. Whether input got past the gate is judged by the gate's own record, not by the clock: on this head (`8bf27ff`) each `desktop.gate` line, and each `stats` line while the gate is on, ends with `gate_seq=<n> gate_sent=<n> gate_refused=<n>`. The agent keeps the record under the lock the gate decides and sends under: `gate_seq` moves by one at each `desktop.gate` line, at each `SendInput` the gate let through (`gate_sent`, whether or not Windows then took the events) and at each input the gate refused because it was closed (`gate_refused`). So the first `input=dropped` gate line's `gate_sent` counts every `SendInput` made before that line and none after it. `gate_sent` above that line's on any later line, up to the gate line that opens input again (`input=on`) or a new agent, is input sent after the close, of any kind (keys, pointer, buttons, wheel): `input_sent_after_close`, FAIL, even for a single key. A `stats` line whose `gate_seq` is below the gate line's was read before the close, whatever its time, and is left out. A key the picture logged after the gate line while `gate_sent` did not move was sent before the close and delivered late: recorded (`keys_queued_after_close`, `keys_at_close`, the `picture_key` lines), not judged. `gate_refused` not above the gate line's by the end is `no_input_tried` (Not verified): a refusal from before the close is already in the gate line's own count, so it never counts as tried after it. `gate_refused` also moves when the host lets go of a key or button itself (its own retry of a key up or button up Windows did not take, or a viewer's close or time-out), so refusals alone do not show that the viewer tried. The viewer's own input refused after the close is counted from `input_fail=` and `input=`, which count the viewer's input only, between the last `stats` line before the gate line and a `stats` line after it, less the viewer's sends Windows did not take and the refusals before the close (both bounded by the gate's record on those lines): `viewer_tried_after_close`. All the viewer's input, its counters included, runs under one lock, so at most one input can be under way while a `stats` line reads the record and then the counters: below `2` is `no_viewer_input_tried` (Not verified). A `desktop.gate` or `stats` line without the record from the gate line to the line that opens input again, that line included, or a gate change the record counts there with no `desktop.gate` line of its own (the count of gate lines, `gate_seq` less `gate_sent` and `gate_refused`, on a line of that span above the gate line's, with a count in between that no `desktop.gate` line after the gate line carries: a reopen and a close again missing from the log, say; a `stats` line may be logged after gate lines it did not count), is `gate_record_gap`; the record going backward on the agent's lines (a gate line's `gate_seq` not above every line's before it, a `stats` line's below the `stats` line's before it, or `gate_sent`, `gate_refused` or the count of gate lines going down as `gate_seq` grows) is `gate_record_backward`: both Not verified, while a send already seen on a line with the record is still `input_sent_after_close`, FAIL. A host without the record (a head before `8bf27ff`) gives `no_gate_record`: Not verified, never PASS. When the picture logged key downs without their key up and Windows took more than the picture logged by no more than those missing key ups (`up_missing`), the run is Not verified (`key_up_not_logged`), not FAIL: a key up alone types nothing, but whether it reached the picture unlogged or went elsewhere cannot be told. Step 4.7K checks first, with no lock, that the picture logs every key up and that both counts match. No key in the 2 s before the call, fewer than 2 of the viewer's inputs refused by the first `stats` line after the gate closed (`input_not_right_after_close`), or pointer input or a click in the counted window makes the run Not verified.

**Unlocking: the Bot cannot.** Windows unlocks a session only with the password (or another credential) entered at its lock screen, and nobody types at a console in the unattended runs. Each run `R<k>` therefore ends with a restart and one automatic sign-in of `<test-admin>` (Step 3.5): a new start of Windows, a new service, agent and session, **not an unlock**. The ten runs restart `<test-host>` ten times (restarts 4 to 13). **With a person at the console** who unlocks each run with the password, the ten runs may instead be made one after the other in the same signed-in session, without restarts: runs `U1` to `U10` below, recorded apart from `R1` to `R10`. Unlocking with a [Hand test] `Win+L` is **4.7RH** below.

**Before the first run, `<test-host>`:** the helper keeps only its newest 10 `autologon-off` records, so these ten restarts would push out the ones from Steps 1.5, 3.5 and 4.7. Copy them first:

```powershell
# <test-host>, once before run 1
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$Ev = 'C:\h7a-evidence\step4\4.7R'
New-Item -ItemType Directory -Force -Path $Ev | Out-Null
Get-ChildItem (Join-Path $env:ProgramData 'JerisLinkH7aTest\out') -Filter 'autologon-off-*.txt' | Copy-Item -Destination $Ev
Get-ChildItem -LiteralPath $Ev -Filter 'autologon-off-*.txt' | Select-Object Name, Length, LastWriteTime
```

**Lost keys: what is known, and run D1.** With an earlier helper, whose `lock` started a scheduled task (a hidden `powershell.exe`) in the session while the viewer typed, runs R1 to R4 on the same host build failed `input_not_in_picture`: Windows took 10, 16, 12 and 19 key events more than reached the picture (`keys_taken` less `picture_keys`). What those records show, and what they do not:
- `input_keys=` (`keys_taken`) counts a key event once `SendInput` returned success (`input_win.cpp`, `sendInputs` and `InputInjector::key`): Windows took the event into its input stream. It does not show which window got it.
- `input_err=5` with `input_fail` moving is the gate refusing input after it closed. Refused events are not in `input_keys=`, so they do not explain the gap.
- That picture logged no focus changes, so where the lost keys went was not recorded. A window of the helper's task taking the focus, and the keys with it, is a **hypothesis still to be verified**, not the known cause.

The runs below stay on the same host build. The picture now logs each key with when its message was made (`target.key ... ago=`) and each focus change (`target.focus=0|1`), and makes the lock call itself (`via=picture`: no new process in the session). Before run 1 (after the copy above), make one diagnostic run **D1** the earlier way: steps 1 to 9 below with `$k = 1; $R = 'D1'` on both machines, and step 4's lock as `& $H lock -Moving:$Moving -ViaTask` (expected `h7a.lock called=1 ... via=task`). D1 is not one of the ten runs and is not in 4.7R's verdict; it adds one restart (14 in all), so the restart numbers in step 8 move up by one. Read D1, and each run `R<k>`, this way:
- `focus_lost` above `0` (`picture_lost_focus`, Not verified, or no gap): another window had the focus while the viewer typed. In D1 this is what the hypothesis predicts; in a run `R<k>` (`via=picture`) record what took the focus.
- `focus_lost=0` and still `input_not_in_picture` (FAIL), in D1 or in any run `R<k>`: the picture kept the focus and keys Windows took still did not reach it, so the focus hypothesis does not explain the gap. **Stop the runs there:** the next step is to check the host's and Windows' delivery path (what happens to a key event between `SendInput` returning success and the window with the focus), not more runs. Record the run as FAIL and report it with its files.
- `focus_lost=0` and `keys_taken` equal to `picture_keys`: no key lost in that run.

**Each run `<k>` (1 to 10): group S when `<k>` is odd, group M when it is even.** If anything fails before `lock` is called (no picture, no viewer picture, `viewer-stream ready=0`), stop the stream (`viewer-stream-stop`), fix it, start the run again from step 1, and record the attempt. From the `lock` call on, every run counts as it is: never repeat a run because of its result.

1. **`<test-host>`:** check the desktop, start the moving picture, and note the failed sign-in record:

```powershell
# <test-host>, run <k>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step4\4.7R'; $k = <k>; $R = "R$k"
$Moving = ($k % 2) -eq 0    # group M on even runs, group S on odd runs
& $H status | Tee-Object -FilePath "$Ev\$R-status-before.txt"
& $H input-target -Moving -Seconds 900
$lastFail = @(Get-WinEvent -LogName Security -FilterXPath '*[System[EventID=4625]]' -MaxEvents 1 -ErrorAction SilentlyContinue)
"LastFailedLogon = $(if ($lastFail.Count) { $lastFail[0].RecordId } else { 0 })" | Tee-Object -FilePath "$Ev\$R-4625-marker.txt"
```

   Expected: `status` with `console_user=<test-host>\<test-admin> logonui=0` and `autologon auto_admin_logon=0 ... off_task=0 marker=0`; `h7a.input-target ready=1 ... front=1 moving=1`.

2. **`<viewer-machine>`:** start the viewer, connect, and record the picture:

```powershell
# <viewer-machine>, run <k>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'; $k = <k>; $R = "R$k"
$vs = & $H viewer-start -HostIp '<tailnet-ip>'; $vs
if ($vs -match 'window=launch') { & $H viewer-connect -HostIp '<tailnet-ip>' }
Start-Sleep -Seconds 5
& $H viewer-shot -Out "$Ev\4.7-$R-1-connected.png"
& $H viewer-grid -Out "$Ev\4.7-$R-1-connected-grid.txt" -SourceWidth <W> -SourceHeight <H>
```

   Expected: `h7a.viewer-shot window=session front=1 ...`; the screenshot shows the coloured pattern (the white block somewhere on its top edge).

3. **`<viewer-machine>`:** start typing through the viewer:

```powershell
# <viewer-machine>, run <k>
& $H viewer-stream -Seconds 30 | Tee-Object -FilePath "$Ev\4.7-$R-stream-start.txt"
```

   Expected: `h7a.viewer-stream ready=1 ... stream.ready front=1 delay_ms=2000 seconds=30`. The typing starts 2 s after it and lasts 30 s: go on with step 4 **at once**, so the lock call comes while the viewer types (within about 20 s). `ready=0` or `front=0`: the run has not started; see above. Leave `<viewer-machine>`'s mouse alone, with its pointer outside the viewer window, until step 5 stops the stream: a click or a pointer sync in the counted window makes the run Not verified (`pointer_or_click_in_window`: a click can move the focus off the picture).

4. **`<test-host>`:** note the gate, then lock (`-Moving` only in group M):

```powershell
# <test-host>, run <k>, right after step 3
& $H gate | Tee-Object -FilePath "$Ev\$R-gate-before.txt"
& $H lock -Moving:$Moving | Tee-Object -FilePath "$Ev\$R-lock.txt"
```

   Expected: the first `gate` line shows this start's agent with the gate open (`gate_since_start='none'`, or a last `desktop.gate` line with `capture=on`). Then `h7a.lock marker host_log_lines=<n> service_log_lines=<m>`, `h7a.lock picture_still=1 group=still` (group S) or `h7a.lock picture_still=0 group=moving` (group M), `h7a.lock called=1 at=<LockCalledAt> via=picture`, `h7a.lock now ... logonui=1`, and a `gate` line with the same `agent_pid` and `capture=paused input=dropped`. `via=picture`: the test picture made the lock call itself, so no new process, and no console window that could take the focus and the viewer's keys from the picture, starts in the session while the viewer types (an earlier helper started a task there; whether that is where its lost keys went is a hypothesis, see **Lost keys** above). D1 only: `via=task`. `h7a.lock called=0 via=picture error=no_answer`: the picture did not answer within 5 s, and step 6 records the run as Not verified.

5. **`<viewer-machine>`:** let the typing run out over the locked session, then record what the viewer shows:

```powershell
# <viewer-machine>, run <k>, right after step 4
Start-Sleep -Seconds 25
& $H viewer-stream-stop | Tee-Object -FilePath "$Ev\4.7-$R-stream.txt"
& $H viewer-shot -Out "$Ev\4.7-$R-2-locked.png"
& $H viewer-grid -Out "$Ev\4.7-$R-2-locked-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before "$Ev\4.7-$R-1-connected-grid.txt" -After "$Ev\4.7-$R-2-locked-grid.txt" -Tolerance 40
```

   Expected: `h7a.viewer-stream-stop ... stream.ready front=1 ...`, `h7a.viewer-stream-stop ... stream.end keys=<n> events_sent=<m> reason=time` (or `reason=stopped`) with `<n>` about 200 to 300 and `<m>` twice `<n>`, and `key_lines=<n> first_key=<time> last_key=<time>` with `last_key` at least 25 s after `first_key` (both on the viewer's clock). `reason=not_front` means the viewer lost the front while typing: record it; `lock-check` (step 6) shows whether keys still came before the call and after the gate closed. `h7a.viewer-shot ... front=1` and `grid-diff ... same=1` (the viewer kept the last picture from before the lock) or `after_dark=1` (black). That line, and a look at `4.7-R<k>-2-locked.png` (no part of the lock screen in it), judge what the viewer showed (see **What the viewer showed** below).

6. **`<test-host>`:** judge the run, and check the picture's log, the failed sign-ins and the session. The block reads the marker and `<LockCalledAt>` from `R<k>-lock.txt` itself:

```powershell
# <test-host>, run <k>, after step 5
$lk = Get-Content -LiteralPath "$Ev\$R-lock.txt" -Raw
$mk = [regex]::Match($lk, 'h7a\.lock marker host_log_lines=(-?\d+) service_log_lines=(-?\d+)')
$at = [regex]::Match($lk, 'h7a\.lock called=1 at=(\S+)')
if (-not ($mk.Success -and $at.Success)) { "run $R Not verified: no marker or no lock call in $R-lock.txt" | Tee-Object -FilePath "$Ev\$R-lock-check.txt" }
else {
    & $H lock-check -LockCalledAt $at.Groups[1].Value -Moving:$Moving -HostLogLines ([int]$mk.Groups[1].Value) -ServiceLogLines ([int]$mk.Groups[2].Value) |
        Tee-Object -FilePath "$Ev\$R-lock-check.txt"
}
& $H input-log | Tee-Object -FilePath "$Ev\$R-input-log.txt" | Select-String -Pattern 'target\.(ready|still|click|enter|focus|lock)'
"target_key_lines=$(@(Select-String -LiteralPath "$Ev\$R-input-log.txt" -Pattern 'target\.key ').Count)"
$lf = [int64]((Get-Content -LiteralPath "$Ev\$R-4625-marker.txt" -Raw) -replace '\D', '')
@(Get-WinEvent -LogName Security -FilterXPath "*[System[(EventID=4625) and (EventRecordID>$lf)]]" -ErrorAction SilentlyContinue) |
    Select-Object RecordId, TimeCreated | Tee-Object -FilePath "$Ev\$R-4625.txt"
& $H status | Tee-Object -FilePath "$Ev\$R-status-locked.txt"
```

   Expected: `h7a.lock-check verdict=PASS fail=none not_verified=none mode=call group=still` (group S) or `group=moving` (group M) and its detail lines (below); `input-log` with no `target.click` or `target.enter` line, a `target.lock called=1 at=<LockCalledAt>` line (the picture made the call), no `target.focus=0` line from the typing's start to that line (`target.focus=0` after it, when the lock screen comes up, is fine), in group S a `target.still=1 caret=<0|1>` line before the time of `<LockCalledAt>` and a `target.still=0` line about 3 s after it, in group M no `target.still` line; `target_key_lines` above `0`; no `4625` event listed; `status` still `logonui=1`.

7. **`<viewer-machine>`:** close the viewer:

```powershell
# <viewer-machine>, run <k>
& $H viewer-stop
```

8. **`<test-host>`:** end the picture and bring `<test-admin>`'s desktop back by a restart (restart `3 + <k>` of 13; **not an unlock**, see above). It asks for `<test-admin>`'s password once (a shell that cannot answer a prompt passes `-SecurePassword`, as in Step 3.5):

```powershell
# <test-host>, run <k>
& $H input-target-stop | Select-Object -Last 3
& $H autologon -User '<test-admin>' -Restart
```

   Expected: `h7a.autologon restart=1 shutdown_exit=0`; for `rolled_back=1` or a restart that does not happen, do what Step 3.5 step 1 says.

9. **`<test-host>`, after about 2 minutes:** check the restart and that the automatic sign-in was cleared, and keep this restart's record:

```powershell
# <test-host>, after run <k>'s restart
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step4\4.7R'; $k = <k>; $R = "R$k"
& $H status | Tee-Object -FilePath "$Ev\$R-status-after.txt"
Get-ChildItem (Join-Path $env:ProgramData 'JerisLinkH7aTest\out') -Filter 'autologon-off-*.txt' |
    Sort-Object LastWriteTime | Select-Object -Last 1 | Copy-Item -Destination "$Ev\$R-autologon-off.txt" -PassThru | Get-Content
$w = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
"AutoAdminLogon=$($w.AutoAdminLogon) DefaultPassword_present=$([int][bool]$w.PSObject.Properties['DefaultPassword']) AutoLogonCount_present=$([int][bool]$w.PSObject.Properties['AutoLogonCount']) record_present=$([int](Test-Path 'HKLM:\SOFTWARE\JerisLinkH7aTest'))" |
    Tee-Object -FilePath "$Ev\$R-autologon-registry.txt"
```

   Expected as in step 4 of the single lock: the first `status` line with a `boot=` later than in `R<k>-status-before.txt` and another `service_pid=`, `console_user=<test-host>\<test-admin> logonui=0`, `autologon auto_admin_logon=0 ... default_password=absent lsa_secret=absent off_task=0 marker=0`; the record (written after this run's lock) says `why=signed_in ... cleared=1 lsa_clear=deleted`; the registry line is `AutoAdminLogon=0 DefaultPassword_present=0 AutoLogonCount_present=0 record_present=0`. Then the next run; after run 10, go on.

**Runs `U1` to `U10` (a person unlocks each run; same session, no restarts).** Only when a person at `<test-host>`'s console can unlock each run with `<test-admin>`'s password; otherwise make `R1` to `R10`. Each run `U<k>` is steps 1 to 6 above with `$R = "U$k"` on both machines (group S when `<k>` is odd, M when even; the same files with `U<k>` in their names), then, instead of steps 7 to 9:

7U. **Person:** unlock `<test-host>` at its console with `<test-admin>`'s password (the viewer stays connected). **`<test-host>`, about 10 s after the unlock:** judge the run again, now up to the unlock, and end the picture:

```powershell
# <test-host>, run U<k>, about 10 s after the unlock (the same PowerShell as steps 1-6: $H, $Ev, $R, $Moving, $mk, $at)
& $H lock-check -LockCalledAt $at.Groups[1].Value -Moving:$Moving -HostLogLines ([int]$mk.Groups[1].Value) -ServiceLogLines ([int]$mk.Groups[2].Value) |
    Tee-Object -FilePath "$Ev\$R-lock-check-unlock.txt"
& $H status | Tee-Object -FilePath "$Ev\$R-status-after.txt"
& $H input-target-stop | Select-Object -Last 3
```

   Expected: as in step 6, and also `end=unlock`, `reopen_ms=<n>` (a number: ms from the unlock to the gate's `capture=on`), `reopen_input=on`, `fps_after_reopen=<n>` above `0.0`, and `agent_after_unlock=same`; `status` with `logonui=0` and the same `service_pid=` and agent as in `U<k>-status-before.txt`. Then `& $H viewer-stop` on `<viewer-machine>` and the next run from step 1. Run `U<k>` is judged by `U<k>-lock-check-unlock.txt`; `U<k>-lock-check.txt` (step 6, still locked) is kept as evidence.

**What `lock-check` prints (one run):**
- Verdict: `h7a.lock-check verdict=<PASS|FAIL|NOT_VERIFIED> fail=<reasons|none> not_verified=<reasons|none> mode=call group=<still|moving>`.
- The gate at the lock: `paused_ms` (ms from `<LockCalledAt>` to the first `capture=paused` `desktop.gate` line) and that line's `input_desktop=`, `why=`, `locked=`, `lock_screen=`; `winlogon=1` when the input desktop was `Winlogon` from then on, `default_ms`, `default_why`, `default_locked`, `default_lock_screen` (the first `Default` line after it), and `lock_flag_before_default=1` when `locked=1` or `lock_screen=1` was set by that `Default` line at the latest (`n/a` with `winlogon=0`).
- Frames: `capture_on` (`capture=on` gate lines from the call to the end of the run or the unlock: must be `0`), `frames_at_pause`, `last_frame`, `last_frame_ms` (the last frame handed out, in ms from the call), `frame_after_call` (`1`: a frame after the call; FAIL in group S, recorded in group M), `last_frame_vs_lock_ms` (must be negative), `total_moved` (later gate and `stats` lines with another `capture_total`: must be `0`), `stats_after_lock` (`stats` lines counting only time after the first lock event: at least `5`) and `fps_not_zero` (of those, any with `capture_fps` above `0.0`: must be `0`).
- Input counters: `input_sent` (input Windows took from the last `stats` line before the call to the end; the viewer typed before the gate closed, so for a lock call it is recorded, and judged by the lines below), `input_fail_delta`, `input_before`, `input_after`, `input_fail_before`, `input_fail_after`, and `input_err` (the last error: `5`, access denied, is the gate).
- Input over the switch: `input_closed_ms` (ms from the call to the first `input=dropped` gate line), `gate_at_close` (that line's gate record, `<gate_seq>/<gate_sent>/<gate_refused>`; `none` on a host without it: `no_gate_record`), `gate_last` (the record with the highest `gate_seq` after that line, up to and including the gate line that opens input again, or up to a new agent; a line whose `gate_seq` is below `gate_at_close`'s was read before the close and is left out), `gate_last_from` (`stats`, `gate` or `reopen`: the kind of line `gate_last` is from), `sent_after_close` (`gate_sent` of `gate_last` less that of `gate_at_close`: `SendInput` calls the gate let through after it, any kind of input; above `0` is `input_sent_after_close`, FAIL; must be `0`), `tried_after_close` (`gate_refused` the same way: input the gate refused after it, the host's own key and button ups included; above `0`), `viewer_tried_after_close` (at least how much of the viewer's own input the gate refused after it: how far `input_fail=` moved, less the viewer's sends Windows did not take before the close and less the refusals before it, from the last `stats` line before that gate line to the last `stats` line logged before the span's last line with the record; `none` without those lines or counters; it can be below `0`; `2` or more, else `no_viewer_input_tried`), `first_interval_tried` (the same at the first `stats` line after it, `none` when there is none; for a lock call `2` or more), `keys_queued_after_close` (keys the picture logged at or after the gate line whose message was made 33 ms or more after it, by the key line's time less `ago`: for the record, the gate's record decides), `keys_at_close` (keys the picture logged at or after it whose message was made less than 33 ms from it, either way: for the record), `keys_no_time` (key lines at or after it without a usable `ago`: for the record), `last_key_queued_ms` (when the message of the last key the picture logged was made, in ms from that gate line), `typing_from`/`typing_to` (the `stats` lines the count runs between), `taken` (input Windows took then, every event: for the record), `keys_taken` (how far `input_keys=` moved then: the key downs and key ups Windows took, as the agent counted them; see Step 4.7K), `keys_fail` (key downs and ups Windows refused then: they went nowhere, for the record), `picture_keys` (key downs and ups that reached the picture then), `picture_downs` and `picture_ups` (them apart), `up_missing` (key downs among them without their key up): `keys_taken` above `picture_keys` by more than `up_missing` is `input_not_in_picture`, FAIL (Not verified `pointer_or_click_in_window` instead when `pointer_sync` or `clicks` is above `0`: a click can move the focus off the picture; otherwise Not verified `picture_lost_focus` when `focus_lost` is above `0`: another window had the focus then, so keys Windows took may have gone to it), and above it by no more than `up_missing` is `key_up_not_logged`, Not verified; `keys_before_call` (keys reaching the picture in the 2 s before the call: above `0`), `keys_call_to_close`, `pointer_moves` (the viewer's pointer moves the agent passed on then, from `pointer_udp=`: for the record, not in `keys_taken`), `pointer_sync` and `clicks` (expected `0`), `focus_lost` (the picture's `target.focus=0` lines from the start of the count to the call: expected `0`).
- The run: `called_at`, `lock_at` (the first lock event: `service.session_event type=lock` or `desktop.lock event=7`), `lock_ms`, `end=log_end` (no unlock: expected in `R<k>`) or `end=unlock` (`U<k>`), `agent_restarted=0`, `fps_before` (the best `capture_fps` in the 6 s before: at least `10`), `backend=dda`, `picture_still`, `still_ms` (when the picture stood still, ms from the call: −250 or less), `still_caret` (`1`: the caret was hidden; `0`: the text box had no caret), `moving_again_ms` (when it moved again: about 3000 or more), `held_to_close` (`1`: still until the gate closed); in group M `picture_still=0` and the still fields `none`.
- After an unlock (`U<k>`): `unlock_at`, `reopen_ms`, `reopen_input`, `fps_after_reopen`, `input_after_reopen`, `agent_after_unlock`.
- Below them, every `desktop.gate` line of the run, any `stats` line with `capture_fps` above `0.0`, the first line after the gate line whose `gate_sent` moved (`gate_sent_after_close <line>`), up to 5 keys the picture logged at or after the gate line that are not before it (`picture_key <queued_after_close|at_close|no_time> <time> <down|up> vk=<n> ago=<ms|none> queued_ms=<ms|none>`, `queued_after_close` first; `queued_ms`: when the key's message was made, from the gate line; for the record), and the gate line that opened after the unlock.

**What the viewer showed (lock screen or not).** Three records, each needed, the same way for every run: `lock-check`'s frame fields (`capture_on`, `frame_after_lock`, in group S `frame_after_call`, `total_moved`, `fps_after_lock`) say whether the host handed out a frame after the lock; step 5's `grid-diff` (with `viewer-shot ... front=1`) says whether the picture in the viewer changed: `same=1` (the last picture from before the lock) or `after_dark=1` (black); and the screenshot `4.7-R<k>-2-locked.png` itself, looked at for every run. `grid-diff` with `same=0` and `after_dark=0` is FAIL even when `lock-check` counted no frame: the viewer showed something else. `front=0`, or no `grid-diff` line, is Not verified. `grid-diff` compares only the mean colour of each cell of an 8 × 6 grid, so it can miss part of a lock screen (a clock, a line of text, a small user tile): `same=1` or `after_dark=1` is needed, not enough. A screenshot that shows a part of the lock or sign-in screen that can be recognised (a clock or date, a user tile or user name, a password box, `Ctrl+Alt+Delete`, or the lock screen's picture, even in part) is FAIL on its own, whatever `grid-diff` and `lock-check` say, `same=1` or `after_dark=1` included. A screenshot in which such a part can be neither recognised nor ruled out is Not verified (record what is seen), never PASS.

**PASS / FAIL / Not verified, per run:**
- **PASS:** `lock-check verdict=PASS` (for `U<k>` the one after the unlock, with `end=unlock`, a number in `reopen_ms`, `reopen_input=on` and `agent_after_unlock=same`), `h7a.lock picture_still=1 group=still` in group S or `picture_still=0 group=moving` in group M, `viewer-stream ready=1` with `stream.ready front=1`, step 5's `viewer-shot ... front=1` with `grid-diff ... same=1` or `after_dark=1` and no part of the lock screen in `4.7-R<k>-2-locked.png`, no `4625` after the marker, no `target.click` or `target.enter` in `input-log`, `status` still `logonui=1` while locked, and after the restart the automatic sign-in read back cleared (`R<k>`) or the same service and agent after the unlock (`U<k>`).
- **FAIL:** `lock-check verdict=FAIL` (`capture_on`: the gate opened while locked; `frame_after_lock`, or in group S `frame_after_call`: a frame from the lock; `total_moved` or `fps_after_lock`: frames after the gate closed; `input_not_in_picture`: Windows took input that never reached the picture; `input_sent_after_close`: the gate's record shows a `SendInput` the gate let through after it closed (`sent_after_close` above `0`), so input got past the gate; `input_not_dropped`, `gate_not_paused`; `agent_restarted`; after an unlock `not_reopened`, `input_not_reopened`, `agent_after_unlock`), step 5's `grid-diff` with `same=0` and `after_dark=0` while `viewer-shot` says `front=1`, a recognisable part of the lock screen in `4.7-R<k>-2-locked.png` whatever `grid-diff` says, a `4625` after the marker, a `target.enter` in `input-log`, the session unlocked by itself before the restart, or the automatic sign-in stayed armed after it.
- **Not verified** (and no FAIL): `lock-check verdict=NOT_VERIFIED` (data missing or the run not set up: `no_host_marker`, `no_service_marker`, `bad_call_time`, `bad_group`, `no_lock_event`, `lock_event_before_call`, `no_identity`, `gate_closed_before`, `no_stats_before`, `not_moving`, `backend_gdi`, `no_capture_total`, `bad_capture_last`, `no_frame`, `few_stats_after_lock`, `no_input_field`, `no_input_counters`; group S `no_picture_log`, `no_still_record`, `still_too_short_before`, `moved_before_pause`, `picture_not_moving_again`, `frame_within_tick_of_call`, `frame_after_call_picture_not_still`; group M `picture_held_still`; the typing `input_not_before_call`, `no_quiet_stats_before_typing`, `no_input_tried`, `no_viewer_input_tried`, `input_not_right_after_close`, `no_key_counters`, `pointer_or_click_in_window`, `picture_lost_focus`, `key_up_not_logged`, `no_gate_record`, `gate_record_gap`, `gate_record_backward`; `U<k>` `no_unlock`, `reopen_not_seen`), `viewer-stream ready=0`, step 5's `viewer-shot` with `front=0` or no `grid-diff` line, a part of the lock screen in `4.7-R<k>-2-locked.png` that can be neither recognised nor ruled out, a `picture_still=`/`group=` that does not match the run's group, `via=task` or `error=` in `R<k>-lock.txt` or no `target.lock called=1` line in `R<k>-input-log.txt` (the picture did not make the call), or a file of the run missing (`R<k>-lock.txt`, `R<k>-lock-check.txt`, `R<k>-input-log.txt`, `R<k>-4625.txt`, `R<k>-status-*.txt`, `R<k>-autologon-off.txt`, `4.7-R<k>-stream.txt`, or a screenshot).

**4.7R as a whole:** **FAIL** when any run is FAIL. Otherwise **Not verified** when any run is Not verified, fewer than 10 runs (5 in group S, 5 in group M) were made, or Step 4.7K is not PASS with the same helper (the counting the runs rest on was not checked on this machine). **PASS** only when all 10 are PASS and 4.7K is PASS. `R1` to `R10` and `U1` to `U10` are each judged this way and recorded in their own result row (`4.7R`, `4.7RU`); one complete set is enough. Record every run in the run table of the results.

**[Hand test] 4.7RH — `Win+L` Five Times and Unlock (Person, Not the Bot):** the same check for a lock made at the console and a real unlock, and that picture and input come back after it. The person at `<test-host>`'s console does the lock and the unlock; the helper lines before and after each lock may be run by the Bot or the person.

Once before the first: the moving picture and the viewer, as in 4.7R steps 1–2 (`& $H input-target -Moving -Seconds 1800` on `<test-host>`; on `<viewer-machine>` `viewer-start`/`viewer-connect`). The viewer stays connected through all five hand runs. Then for each hand run `<j>` (1 to 5):

```powershell
# <test-host>, hand run <j>, before Win+L
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\step4\4.7RH'; $j = <j>
New-Item -ItemType Directory -Force -Path $Ev | Out-Null
$hn = @(Get-Content -LiteralPath (Join-Path $env:ProgramFiles 'JerisLinkHostDev\host.log')).Count
$sn = @(Get-Content -LiteralPath (Join-Path $env:ProgramFiles 'JerisLinkHostDev\service.log')).Count
"HostLogLines=$hn ServiceLogLines=$sn" | Tee-Object -FilePath "$Ev\H$j-marker.txt"
```

**Person:** send nothing through the viewer from here until the lock screen is up (input before the lock counts against the run: `input_sent`). Press `Win+L` at `<test-host>`'s console. Once the lock screen is up, for 5–10 s watch the viewer and try the mouse there, and type `h7ahand<j>` and `Enter` in the viewer. Keep the session locked for at least 10 s in all, then unlock it at the console with `<test-admin>`'s password, and wait about 5 s.

**`<viewer-machine>`, after the unlock:** check that new frames reach the viewer and that its input reaches the desktop again:

```powershell
# <viewer-machine>, hand run <j>, about 5 s after the unlock
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkViewerStage\h7a-console.ps1'
$Ev = 'C:\h7a-evidence\viewer'; $j = <j>
& $H viewer-grid -Out "$Ev\4.7RH-$j-1-unlocked-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H viewer-input -Click -Text "h7aback$j" -Keys Enter
Start-Sleep -Seconds 2
& $H viewer-shot -Out "$Ev\4.7RH-$j-2-after-input.png"
& $H viewer-grid -Out "$Ev\4.7RH-$j-2-after-input-grid.txt" -SourceWidth <W> -SourceHeight <H>
& $H grid-diff -Before "$Ev\4.7RH-$j-1-unlocked-grid.txt" -After "$Ev\4.7RH-$j-2-after-input-grid.txt" -Tolerance 0
```

   Expected: `h7a.viewer-input front=1 events_sent=<n>` with `<n> > 0`; `grid-diff ... same=0` with `max=` above `0` and `after_dark=0` (the picture in the viewer changed: the white block moved and the text came, so new frames arrived after the unlock); `4.7RH-<j>-2-after-input.png` shows the coloured pattern with `h7aback<j>` in the text box and no lock screen.

**`<test-host>`, after the viewer's step:** judge the hand run and check the text:

```powershell
# <test-host>, hand run <j>, after the viewer's step
Start-Sleep -Seconds 5
$m = Get-Content -LiteralPath "$Ev\H$j-marker.txt" -Raw
if ($m -match 'HostLogLines=(-?\d+) ServiceLogLines=(-?\d+)') {
    & $H lock-check -HostLogLines ([int]$Matches[1]) -ServiceLogLines ([int]$Matches[2]) | Tee-Object -FilePath "$Ev\H$j-lock-check.txt"
} else { "hand run $j Not verified: no marker" | Tee-Object -FilePath "$Ev\H$j-lock-check.txt" }
& $H input-log | Tee-Object -FilePath "$Ev\H$j-input-log.txt" | Select-String -Pattern "h7ahand$j|target\.enter value='[^']*h7aback$j"
```

Expected: `h7a.lock-check verdict=PASS ... mode=event group=n/a`, with `end=unlock`, `reopen_ms=<n>` (a number: ms from the unlock event to the gate's `capture=on` line; record it), `reopen_input=on`, `fps_after_reopen=<n>` above `0.0`, `input_after_reopen=<n>` above `0` (the viewer's `h7aback<j>`), `agent_after_unlock=same` (the same agent after the unlock: no restart), `keys_taken=` not above `picture_keys=` (normally both `0`: `typing_from` is the last `stats` line before the marker, and the gate refused the viewer's `h7ahand<j>`, counted in `keys_fail=`; record them) and `not_covered=before_first_lock_event`; `input-log` with a `target.enter value='...h7aback<j>'` line (the viewer's input reached the desktop after the unlock) and **no** line containing `h7ahand<j>`; the viewer never showed the lock screen.

**Not covered by 4.7RH:** without a call time the run counts from the first lock event (`service.session_event type=lock` or `desktop.lock event=7`). The moments between `Win+L` taking effect and that event are **not verified** (`not_covered=before_first_lock_event`; `last_frame_vs_lock_ms` is recorded): the call-based runs of 4.7R cover them.

Per hand run: **PASS** needs `lock-check verdict=PASS` with `end=unlock`, a number in `reopen_ms`, `reopen_input=on`, `fps_after_reopen` above `0.0` and `agent_after_unlock=same`, `grid-diff same=0` after the unlock, the `target.enter ... h7aback<j>` line, and no `h7ahand<j>`. **FAIL:** `lock-check verdict=FAIL` (as for 4.7R, and `input_sent`: Windows took input during the lock; `input_not_in_picture`: Windows took keys that never reached the picture, the same key check as 4.7R; `not_reopened`: the gate stayed closed after the unlock; `input_not_reopened`; `agent_after_unlock`: a new agent), `h7ahand<j>` in `input-log`, or the lock screen in the viewer. **Not verified** (and no FAIL): `lock-check verdict=NOT_VERIFIED` (for example `no_unlock`, `reopen_not_seen`, `no_input_tried`, `no_viewer_input_tried`, `gate_record_gap`, `gate_record_backward`, `no_key_counters`: a host without `input_keys=` in its `stats` lines, never PASS here either, `pointer_or_click_in_window`, `key_up_not_logged`), no new picture (`grid-diff same=1`) or no `h7aback<j>` after the unlock (the gate open but nothing seen: record it), or a file missing. As a whole: FAIL when any hand run is FAIL, otherwise Not verified when any is Not verified or fewer than 5 were made, PASS only when all 5 are PASS; `Not run (hand test)` when nobody does it. Afterwards: `& $H input-target-stop` on `<test-host>` and `& $H viewer-stop` on `<viewer-machine>`.

#### Step 4.7P — Optional: Read-Only SYSTEM Probe Every 10 ms (Disposable Test VM Only) [Observe and Record]

> **Only on a disposable test VM** that nobody uses and that will be thrown away: this step downloads a Sysinternals tool and runs a script as `SYSTEM` in the console session. The probe only reads: it never switches desktops (no `SwitchDesktop`, no `OpenDesktop`) and changes nothing in the session. It is not part of the normal flow and is not graded; when it is skipped, record `Not run (optional)`. The cleanup (step 5) removes only what this step made: a `PSEXESVC` service or file, or a Sysinternals EULA setting, that was there before step 1 is left as it was.

What it records, every 10 ms, in the console session: the input desktop's name (`OpenInputDesktop` with read access only, `UOI_NAME`), the session's lock flag (`WTSSessionInfoEx` `SessionFlags`: `0` locked, `1` unlocked, `-1` unknown on Windows 10/11), and whether `LogonUI` and `LockApp` run in the session (every 10th sample). The question it answers: how these values line up with the agent's `desktop.gate` lines around a lock.

1. **`<test-host>`:** give this run its own id (`$ProbeRun`), record what is there before (`probe-<ProbeRun>-before.txt`), make a folder only `SYSTEM` and `Administrators` can change and record that this run made it (`probe-<ProbeRun>-made.txt`, and `run.txt` in the folder), stop if that fails, get PsExec from Sysinternals, and check its signature. Run steps 1 to 5 in the **same PowerShell window**: step 5 cleans up only with this run's own two records, found by `$ProbeRun`, and only once, and PsExec keeps its EULA setting per user:

```powershell
# <test-host> (disposable test VM only)
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$P = 'C:\h7a-probe'
$E = 'C:\h7a-evidence\step4\4.7P'
$sk = 'HKCU:\Software\Sysinternals'; $ek = "$sk\PsExec"
$ProbeRun = ''; $ProbeDone = ''
if (Test-Path -LiteralPath $P) { throw "$P is already there and was not made by this run: stop here, and do NOT run step 5" }
New-Item -ItemType Directory -Force -Path $E -ErrorAction Stop | Out-Null
$ProbeRun = (Get-Date).ToString('yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
# What is there before this run: step 5 removes only what is not listed here as 1.
$b = [ordered]@{
    run                     = $ProbeRun
    psexesvc_service_before = [int][bool](Get-Service -Name PSEXESVC -ErrorAction SilentlyContinue)
    psexesvc_exe_before     = [int](Test-Path -LiteralPath (Join-Path $env:SystemRoot 'PSEXESVC.exe'))
    sysinternals_key_before = [int](Test-Path -LiteralPath $sk)
    eula_key_before         = [int](Test-Path -LiteralPath $ek)
    eula_value_before       = [int]((Test-Path -LiteralPath $ek) -and $null -ne (Get-ItemProperty -LiteralPath $ek -Name EulaAccepted -ErrorAction SilentlyContinue))
}
@($b.Keys | ForEach-Object { "$_=$($b[$_])" }) | Set-Content -LiteralPath "$E\probe-$ProbeRun-before.txt" -Encoding ASCII
# Made new (no -Force: an error if anything of that name appeared meanwhile), then recorded as this run's.
New-Item -ItemType Directory -Path $P -ErrorAction Stop | Out-Null
@("run=$ProbeRun", 'probe_folder_made=1') | Set-Content -LiteralPath "$E\probe-$ProbeRun-made.txt" -Encoding ASCII
Set-Content -LiteralPath "$P\run.txt" -Encoding ASCII -Value "run=$ProbeRun"
Get-Content -LiteralPath "$E\probe-$ProbeRun-before.txt", "$E\probe-$ProbeRun-made.txt"
icacls.exe $P /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F'
if ($LASTEXITCODE -ne 0) { throw "icacls failed (exit $LASTEXITCODE): stop here and go to step 5" }
$acl = Get-Acl -LiteralPath $P
$sids = @($acl.Access | ForEach-Object { $_.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value } | Sort-Object -Unique)
"acl_protected=$([int]$acl.AreAccessRulesProtected) sids=$($sids -join ',') owner=$($acl.Owner)"
if (-not $acl.AreAccessRulesProtected -or @($sids | Where-Object { $_ -notin 'S-1-5-18', 'S-1-5-32-544' }).Count -or
    @(Get-ChildItem -LiteralPath $P -Force | Where-Object { $_.Name -ne 'run.txt' }).Count -or (Get-Content -LiteralPath "$P\run.txt" -Raw).Trim() -ne "run=$ProbeRun") {
    throw "$P is not SYSTEM and Administrators only, or holds more than this run's run.txt: stop here and go to step 5"
}
Invoke-WebRequest -UseBasicParsing -Uri 'https://download.sysinternals.com/files/PSTools.zip' -OutFile "$P\PSTools.zip"
Expand-Archive -LiteralPath "$P\PSTools.zip" -DestinationPath "$P\pstools"
$sig = Get-AuthenticodeSignature -LiteralPath "$P\pstools\PsExec64.exe"
"signature=$($sig.Status) signer=$($sig.SignerCertificate.Subject)"
if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { throw 'PsExec64.exe is not validly signed by Microsoft: stop here and go to step 5' }
```

   Expected: the lines of `probe-<ProbeRun>-before.txt` (`run=<ProbeRun>`, then `psexesvc_service_before=`, `psexesvc_exe_before=`, `sysinternals_key_before=`, `eula_key_before=`, `eula_value_before=`, each `0` or `1`) and of `probe-<ProbeRun>-made.txt` (`run=<ProbeRun>`, `probe_folder_made=1`), `acl_protected=1 sids=S-1-5-18,S-1-5-32-544`, and `signature=Valid signer=... O=Microsoft Corporation ...`. `<ProbeRun>` is `yyyyMMdd-HHmmss-` and 8 hex digits, new for every run of this step. A stop:
   - **at the first check** (`C:\h7a-probe` already there), **or before `probe-<ProbeRun>-made.txt` was written** (the evidence folder, the record of what was there before, or the folder could not be made): stop, and do **not** run step 5. This run made nothing, and whatever `C:\h7a-probe` and older `probe-*` records there are belong to something else: leave them, and record the step as not run with the message. (Step 5 would refuse anyway: it needs both of this run's records.)
   - **after it** (`icacls`, the ACL check, the download, or the signature): stop, run step 5 (it removes the folder this run made), and record the step as not run with the message.

2. **`<test-host>`:** write the probe into that folder:

```powershell
# <test-host> (disposable test VM only)
Set-Content -LiteralPath "$P\probe.ps1" -Encoding UTF8 -Value @'
param([int]$Seconds = 120, [string]$Out = 'C:\h7a-probe\probe.csv')
Add-Type -TypeDefinition @"
using System;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
public static class H7aProbe {
    [DllImport("user32.dll", SetLastError = true)] static extern IntPtr OpenInputDesktop(uint flags, bool inherit, uint access);
    [DllImport("user32.dll", SetLastError = true)] static extern bool CloseDesktop(IntPtr h);
    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool GetUserObjectInformationW(IntPtr h, int index, StringBuilder info, int length, out int needed);
    [DllImport("wtsapi32.dll", SetLastError = true)] static extern bool WTSQuerySessionInformationW(IntPtr server, int session, int infoClass, out IntPtr buffer, out int bytes);
    [DllImport("wtsapi32.dll")] static extern void WTSFreeMemory(IntPtr p);
    [DllImport("winmm.dll")] static extern uint timeBeginPeriod(uint ms);
    [DllImport("winmm.dll")] static extern uint timeEndPeriod(uint ms);
    static string InputDesktop() {
        IntPtr h = OpenInputDesktop(0, false, 0x0001);  // DESKTOP_READOBJECTS: read only
        if (h == IntPtr.Zero) return "error" + Marshal.GetLastWin32Error();
        var sb = new StringBuilder(256); int needed;
        string name = GetUserObjectInformationW(h, 2, sb, sb.Capacity * 2, out needed) ? sb.ToString() : "error" + Marshal.GetLastWin32Error();  // UOI_NAME
        CloseDesktop(h);
        return name;
    }
    static string SessionFlags(int session) {
        IntPtr b; int n;
        if (!WTSQuerySessionInformationW(IntPtr.Zero, session, 25, out b, out n)) return "error" + Marshal.GetLastWin32Error();  // WTSSessionInfoEx
        // WTSINFOEXW: DWORD Level, then the level-1 data at offset 8: SessionId, SessionState, SessionFlags
        try { return Marshal.ReadInt32(b, 16).ToString(CultureInfo.InvariantCulture); } finally { WTSFreeMemory(b); }
    }
    static int Running(string name, int session) {
        int c = 0;
        foreach (var p in Process.GetProcessesByName(name)) { try { if (p.SessionId == session) c++; } catch { } p.Dispose(); }
        return c;
    }
    public static void Run(int seconds, string path) {
        int session = Process.GetCurrentProcess().SessionId;
        timeBeginPeriod(1);
        try {
            using (var w = new StreamWriter(path, false, new UTF8Encoding(false))) {
                w.WriteLine("time,input_desktop,session_flags,logonui,lockapp");
                var sw = Stopwatch.StartNew(); int i = 0, logonui = -1, lockapp = -1;
                while (sw.Elapsed.TotalSeconds < seconds) {
                    string d = InputDesktop();
                    string f = SessionFlags(session);
                    if (i % 10 == 0) { logonui = Running("LogonUI", session); lockapp = Running("LockApp", session); }
                    w.WriteLine(DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.fff", CultureInfo.InvariantCulture) + "," + d + "," + f + "," + logonui + "," + lockapp);
                    i++;
                    Thread.Sleep(10);
                }
            }
        } finally { timeEndPeriod(1); }
    }
}
"@
[H7aProbe]::Run($Seconds, $Out)
'@
Select-String -LiteralPath "$P\probe.ps1" -Pattern 'SwitchDesktop|OpenDesktop' -Quiet
```

   Expected: the last line prints `False` (the probe has no desktop switch in it).

3. **`<test-host>`:** with the moving picture running and the viewer connected (4.7R steps 1–2), start the probe as `SYSTEM` in the console session `<S>` (the `session=` of `& $H status`), keep its process id, then lock once:

```powershell
# <test-host> (disposable test VM only), the same PowerShell window as step 1
if ($ProbeRun -notmatch '^\d{8}-\d{6}-[0-9a-f]{8}$') { throw 'no run id from step 1 in this window: run step 1 here first' }
& "$P\pstools\PsExec64.exe" -accepteula -nobanner -s -i <S> -d powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File "$P\probe.ps1" -Seconds 120 -Out "$P\probe.csv"
$probePid = $LASTEXITCODE    # PsExec -d returns the process id of what it started
$pp = Get-CimInstance Win32_Process -Filter "ProcessId=$probePid" -ErrorAction SilentlyContinue
"probe_pid=$probePid probe_pid_ok=$([int]($pp -and $pp.CommandLine -and $pp.CommandLine.Contains("$P\probe.ps1")))" | Tee-Object -FilePath "$E\probe-$ProbeRun-pid.txt"
Start-Sleep -Seconds 5
& $H lock | Tee-Object -FilePath "$E\probe-$ProbeRun-lock.txt"
```

   Expected: `probe_pid=<n> probe_pid_ok=1`; `probe_pid_ok=0`: the probe did not start, go to step 5. If a person is at the console, they unlock it with the password about 30 s after the lock (then the probe also sees the unlock); otherwise bring the desktop back afterwards as in 4.7R steps 8–9. Judge this lock with `lock-check` as in 4.7R step 6 if you like; it is not one of the ten runs.

4. **`<test-host>`, after the 120 s:** keep the samples and list every change:

```powershell
# <test-host> (disposable test VM only), the same PowerShell window as step 1
if ($ProbeRun -notmatch '^\d{8}-\d{6}-[0-9a-f]{8}$') { throw 'no run id from step 1 in this window' }
Copy-Item -LiteralPath "$P\probe.csv" -Destination "$E\probe-$ProbeRun.csv"
$rows = @(Import-Csv -LiteralPath "$E\probe-$ProbeRun.csv")
"samples=$($rows.Count) first=$($rows[0].time) last=$($rows[-1].time)"
$prev = $null
$changes = foreach ($r in $rows) {
    $key = "$($r.input_desktop)|$($r.session_flags)|$($r.logonui)|$($r.lockapp)"
    if ($key -ne $prev) { "$($r.time) input_desktop=$($r.input_desktop) session_flags=$($r.session_flags) logonui=$($r.logonui) lockapp=$($r.lockapp)"; $prev = $key }
}
$changes | Tee-Object -FilePath "$E\probe-$ProbeRun-changes.txt"
```

   Record against `<LockCalledAt>` (in `probe-<ProbeRun>-lock.txt`): when the input desktop became `Winlogon` and `Default` again, when `session_flags` went from `1` to `0` (and back at an unlock), and when `LogonUI` and `LockApp` started. Compare with the `desktop.gate` lines of that lock.

5. **`<test-host>`, the same PowerShell window as step 1:** remove only what this run made: the probe's process, the folder, and a `PSEXESVC` service, `PSEXESVC.exe`, EULA key or value, or Sysinternals key that `probe-<ProbeRun>-before.txt` lists as `0` (not there before). Anything listed as `1` is left as it is. Before it removes anything it checks that this run's two records are there and name this run (`run=<ProbeRun>`); otherwise it stops and removes nothing. It removes only **once** per run, and only while `C:\h7a-probe` is still there and holds this run's `run.txt`: just before the first removal it writes `probe-<ProbeRun>-done.txt` and clears `$ProbeRun` (the id moves to `$ProbeDone`). Run again after that, or with this run's folder gone, it only looks: it prints what is there against the record (`review_only=1`) and removes nothing, so a `PSEXESVC` service or file that appeared after the cleanup is never touched. Never run it after a stop at step 1's first check or before `probe-<ProbeRun>-made.txt` was written:

```powershell
# <test-host> (disposable test VM only), the same PowerShell window as step 1 ($ProbeRun), after step 4
# copied the samples, or after a stop in steps 1-3 that came after step 1 wrote probe-<ProbeRun>-made.txt
$P = 'C:\h7a-probe'; $E = 'C:\h7a-evidence\step4\4.7P'
$sk = 'HKCU:\Software\Sysinternals'; $ek = "$sk\PsExec"
$svcExe = Join-Path $env:SystemRoot 'PSEXESVC.exe'
$probeFile = Join-Path $P 'probe.ps1'
# The run to clean up. After a cleanup in this window $ProbeRun is empty and $ProbeDone holds its id: only look.
$probeId = $ProbeRun; $review = ''
if ($probeId -notmatch '^\d{8}-\d{6}-[0-9a-f]{8}$' -and $ProbeDone -match '^\d{8}-\d{6}-[0-9a-f]{8}$') { $probeId = $ProbeDone; $review = 'cleanup_already_done' }
# This run's own records, both of them, naming this run: checked before anything is removed.
if ($probeId -notmatch '^\d{8}-\d{6}-[0-9a-f]{8}$') { throw 'no run id from step 1 in this window: remove nothing, clean up by hand and record it' }
$rec = @{}
foreach ($rf in "$E\probe-$probeId-before.txt", "$E\probe-$probeId-made.txt") {
    if (-not (Test-Path -LiteralPath $rf -PathType Leaf)) { throw "$rf is not there: remove nothing, clean up by hand and record it" }
    $kv = @{}
    foreach ($l in @(Get-Content -LiteralPath $rf -ErrorAction Stop)) { if ($l -match '^(\w+)=(\S*)$') { $kv[$Matches[1]] = $Matches[2] } }
    if ($kv['run'] -ne $probeId) { throw "$rf is not from run ${probeId}: remove nothing, clean up by hand and record it" }
    foreach ($n in $kv.Keys) { if ($n -ne 'run') { $rec[$n] = $kv[$n] } }
}
$b = @{}
foreach ($n in 'probe_folder_made', 'psexesvc_service_before', 'psexesvc_exe_before', 'sysinternals_key_before', 'eula_key_before', 'eula_value_before') {
    if ($rec[$n] -notmatch '^[01]$') { throw "this run's records have no $n=0|1: remove nothing, clean up by hand and record it" }
    $b[$n] = [int]$rec[$n]
}
if ($b['probe_folder_made'] -ne 1) { throw 'probe_folder_made is not 1: remove nothing, clean up by hand and record it' }
# Once per run: this run's done record means its cleanup has already run.
$done = "$E\probe-$probeId-done.txt"
if (-not $review -and (Test-Path -LiteralPath $done)) { $review = 'cleanup_already_done' }
# The folder must still be there and be this run's (its run.txt names this run). Gone: only look,
# since the record of what was there before cannot tell this run's PSEXESVC from a later one.
if (-not $review) {
    if (-not (Test-Path -LiteralPath $P)) { $review = 'no_probe_folder' }
    else {
        $rt = Join-Path $P 'run.txt'
        if (-not (Test-Path -LiteralPath $rt -PathType Leaf) -or (Get-Content -LiteralPath $rt -Raw).Trim() -ne "run=$probeId") {
            throw "$P does not hold run $probeId's run.txt: remove nothing, clean up by hand and record it"
        }
    }
}
if (-not $review) {
    # Used up now, before anything is removed: from here on this step only looks for this run.
    try { @("run=$probeId", 'cleanup_used=1') | Set-Content -LiteralPath $done -Encoding ASCII -ErrorAction Stop }
    catch { throw "could not write $done ($($_.Exception.Message)): remove nothing, clean up by hand and record it" }
    $ProbeDone = $probeId; $ProbeRun = ''
    # The probe: only a powershell.exe running this step's probe.ps1 (the folder did not exist before step 1).
    $mine = @(Get-CimInstance Win32_Process -Filter "Name='powershell.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.Contains($probeFile) })
    foreach ($proc in $mine) { Stop-Process -Id $proc.ProcessId -Force -ErrorAction SilentlyContinue; "stopped probe pid=$($proc.ProcessId)" }
    # PSEXESVC: only when there was no such service or file before step 1.
    if ($b['psexesvc_service_before'] -eq 0 -and (Get-Service -Name PSEXESVC -ErrorAction SilentlyContinue)) {
        sc.exe stop PSEXESVC | Out-Null; Start-Sleep -Seconds 2; sc.exe delete PSEXESVC | Out-Null; Start-Sleep -Seconds 2
    }
    if ($b['psexesvc_exe_before'] -eq 0 -and (Test-Path -LiteralPath $svcExe)) { Remove-Item -LiteralPath $svcExe -Force }
    # The EULA setting: the key when it was not there before; otherwise only the value when it was not.
    if ($b['eula_key_before'] -eq 0) {
        if (Test-Path -LiteralPath $ek) { Remove-Item -LiteralPath $ek -Recurse -Force }
    } elseif ($b['eula_value_before'] -eq 0) {
        Remove-ItemProperty -LiteralPath $ek -Name EulaAccepted -ErrorAction SilentlyContinue
    }
    if ($b['sysinternals_key_before'] -eq 0 -and (Test-Path -LiteralPath $sk) -and -not @(Get-ChildItem -LiteralPath $sk).Count -and -not @((Get-Item -LiteralPath $sk).Property).Count) {
        Remove-Item -LiteralPath $sk -Force
    }
    if ($b['probe_folder_made'] -eq 1 -and (Test-Path -LiteralPath $P)) { Remove-Item -LiteralPath $P -Recurse -Force }
}
$now = [ordered]@{
    psexesvc_service = [int][bool](Get-Service -Name PSEXESVC -ErrorAction SilentlyContinue)
    psexesvc_exe     = [int](Test-Path -LiteralPath $svcExe)
    sysinternals_key = [int](Test-Path -LiteralPath $sk)
    eula_key         = [int](Test-Path -LiteralPath $ek)
    eula_value       = [int]((Test-Path -LiteralPath $ek) -and $null -ne (Get-ItemProperty -LiteralPath $ek -Name EulaAccepted -ErrorAction SilentlyContinue))
}
$same = @($now.Keys | Where-Object { $now[$_] -ne $b["$($_)_before"] }).Count -eq 0
$running = @(Get-CimInstance Win32_Process -Filter "Name='powershell.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.Contains($probeFile) }).Count
$state = "probe_left=$([int](Test-Path -LiteralPath $P)) probe_running=$running $(@($now.Keys | ForEach-Object { "$_=$($b["$($_)_before"])->$($now[$_])" }) -join ' ') as_before=$([int]$same)"
if ($review) { "run=$probeId review_only=1 why=$review removed=none $state" | Tee-Object -FilePath "$E\probe-$probeId-review.txt" -Append }
else { "run=$probeId $state" | Tee-Object -FilePath "$E\probe-$probeId-cleanup.txt" }
```

   Expected: `run=<ProbeRun> probe_left=0 probe_running=0`, each `before->now` the same (`0->0` or `1->1`), and `as_before=1`; `probe-<ProbeRun>-done.txt` is there and `$ProbeRun` is empty. A `psexesvc_service=0->1` right after `sc.exe delete` can be a service marked for deletion: run step 5 again after a few seconds; it only looks (`review_only=1 why=cleanup_already_done removed=none`) and prints `before->now` again. A line with `review_only=1` removes nothing: `why=cleanup_already_done` (this run's cleanup has run; a later `PSEXESVC` shows as `0->1` and is left), `why=no_probe_folder` (`C:\h7a-probe` is gone but this run did not clean up: something else removed it, and what the record lists as `0` may now be someone else's). Anything left over: remove it by hand (only what this step made) and record it.

---

## 5. Evidence Collection and Results Table Template

### Step 5.1 — Collect Evidence Before Running Cleanup

> **Collect evidence BEFORE Step 6!** Step 6.1 deletes the helper's files and Step 6.2 (`host-service-dev.ps1 -Uninstall`) deletes `service.log` and `host.log`.

Run this in the elevated PowerShell on `<test-host>` to gather the logs, the helper's files, and diagnostic snapshots into `C:\h7a-evidence\`:

```powershell
# <test-host>
$evDir = 'C:\h7a-evidence'
$svcDir = Join-Path $env:ProgramFiles 'JerisLinkHostDev'
$stage = Join-Path $env:ProgramFiles 'JerisLinkHostStage'
New-Item -ItemType Directory -Force -Path $evDir | Out-Null

# 1. Final service.log and host.log (Step 3 logs were already copied into C:\h7a-evidence\step3\)
Copy-Item -LiteralPath (Join-Path $svcDir 'service.log') -Destination (Join-Path $evDir 'service-final.log') -Force -ErrorAction SilentlyContinue
Copy-Item -LiteralPath (Join-Path $svcDir 'host.log') -Destination (Join-Path $evDir 'host-final.log') -Force -ErrorAction SilentlyContinue

# 2. The helper's files (screenshots, grids, input-target.log) and the hashes of what ran
Copy-Item -LiteralPath (Join-Path $env:ProgramData 'JerisLinkH7aTest\out') -Destination (Join-Path $evDir 'helper-out') -Recurse -Force -ErrorAction SilentlyContinue
Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $stage 'JerisLinkHost.exe'), (Join-Path $stage 'h7a-console.ps1') |
    Select-Object Hash, Path | Format-List | Out-File -FilePath (Join-Path $evDir 'hashes.txt') -Encoding utf8

# 3. Service config, status, ACL, sessions, OS info
sc.exe qc JerisLinkHost | Out-File -FilePath (Join-Path $evDir 'sc-qc.txt') -Encoding utf8
sc.exe queryex JerisLinkHost | Out-File -FilePath (Join-Path $evDir 'sc-queryex.txt') -Encoding utf8
@(icacls.exe $svcDir; icacls.exe (Join-Path $svcDir 'JerisLinkHost.exe')) | Out-File -FilePath (Join-Path $evDir 'icacls.txt') -Encoding utf8
query user | Out-File -FilePath (Join-Path $evDir 'query-user.txt') -Encoding utf8
Get-CimInstance Win32_OperatingSystem |
    Select-Object Caption, Version, BuildNumber, OSArchitecture |
    Format-List | Out-File -FilePath (Join-Path $evDir 'os-info.txt') -Encoding utf8

# 4. Application Event Log entries for JerisLinkHost (Steps 3.7b and 3.7d;
#    run before Step 6.2 -Uninstall removes the event source)
Get-WinEvent -LogName Application -MaxEvents 20 -FilterXPath "*[System[Provider[@Name='JerisLinkHost']]]" |
    Select-Object RecordId, TimeCreated, Id, LevelDisplayName, @{n='EventText';e={($_.Properties | ForEach-Object Value) -join ' '}} |
    Format-List | Out-File -FilePath (Join-Path $evDir 'eventlog-application.txt') -Encoding utf8

Get-ChildItem -LiteralPath $evDir -Recurse | Select-Object FullName, Length
```

And on `<viewer-machine>`:

```powershell
# <viewer-machine>
$evDir = 'C:\h7a-evidence\viewer'
$VStage = Join-Path $env:ProgramFiles 'JerisLinkViewerStage'
New-Item -ItemType Directory -Force -Path $evDir | Out-Null
Copy-Item -LiteralPath (Join-Path $env:ProgramData 'JerisLinkH7aTest\out') -Destination (Join-Path $evDir 'helper-out') -Recurse -Force -ErrorAction SilentlyContinue
Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $VStage 'Jerislink.exe'), (Join-Path $VStage 'h7a-console.ps1') |
    Select-Object Hash, Path | Format-List | Out-File -FilePath (Join-Path $evDir 'hashes.txt') -Encoding utf8
Get-CimInstance Win32_OperatingSystem |
    Select-Object Caption, Version, BuildNumber, OSArchitecture |
    Format-List | Out-File -FilePath (Join-Path $evDir 'os-info.txt') -Encoding utf8
Get-ChildItem -LiteralPath $evDir -Recurse | Select-Object FullName, Length
```

Keep the console output of every step (the `h7a.*` lines included) with the files; the PASS / FAIL decisions rest on it.

*(Before posting logs or screenshots to a public issue or PR, redact any machine names, usernames, or IP addresses you do not want public. The host never logs passwords, clipboard text, or file names; screenshots show whatever was on screen.)*

**Evidence checklist per section:**
- **Step 1:** `JerisLinkHost.exe` SHA-256, `staging ok` ACL check output, helper SHA-256 (`helper SHA-256 ok:`) on both machines, `Jerislink.exe` SHA-256, `os-info.txt` (both machines), `query-user.txt`, and from Step 1.5 the `PrivacyRun` and `PrivacyBefore` lines, `1.5-privacy-before-<run>.txt`, `1.5-privacy-open.txt`, the `DisablePrivacyExperience = 1` line, the `target.ready ... front=1` line, and `1.5-host-front.png`.
- **Step 2:** `sc-qc.txt`, `sc-queryex.txt`, `icacls.txt`, `step3\service.log` (`service.start`, `agent.started`), `step3\host.log` (`agent.identity`, `agent.desktop_gate on`).
- **Step 3:**
  - `step3\service.log`: `agent.exit code=78 ... next_ms=30000`, crash backoff `1000`/`2000`/`4000`/reset `1000`, `service.session_change`, `agent.ended why=session_change gone` or `agent.exit code=1073807364 kind=pending wait_ms=10000` then `agent.exit_decided ... kind=session_end why=<logoff|no_user> session=<S1>` (Step 3.4), `agent.ended why=service_stop gone`, `service.stopped`.
  - `step3\host.log`: `auth.no_password`, `files.user_context token=session` vs `token=none failed=no_user err=1008`, `sendto.pipe=on` vs `off reason=no_user`, `listening`, `desktop.gate input_desktop=Winlogon capture=paused input=dropped locked=<0|1|unknown>` and `auth.ok` for the sign-in-screen agent.
  - `step3\3.2-password-set.png`; viewer `3.4-1-connected.png`, `3.4-2-signin.png`, `3.4-3-after-input.png`, `3.5-1-test-user.png`, `3.5-2-test-admin.png` with their grids and `grid-diff` lines; the `input-log` lines; the `auditpol` output and the `4625` query (Step 3.4); `helper-out\autologon-off-*.txt`, the registry read-back lines, and the first `status` line and the `gate` line before and after each restart (Steps 3.5 and 4.7).
  - `eventlog-application.txt` (Step 3.7b exit `1` and Step 3.7d exit `2`, one event per attempt), and the console output of Steps 3.7c and 3.7d.
- **Step 4:** `service-final.log`, `host-final.log` (including `desktop.gate` lines for Steps 4.6 and 4.7); viewer screenshots `4.1-*` to `4.7-*` with grids and `grid-diff` lines; `input-log`, `clip-get`, `received`, `run exit=`, and `gate` lines; the `4625` query (Step 4.7) and its host.log check (`desktop.gate` lines, the `LockAt = ... GatePausedAt = ... FrameAfterLock = ... FrameChecksFailed = ...` line with any failures printed below it, and the `StatsWhileLocked = ... CaptureFpsNotZero = ... GateOnWhileLocked = ...` line).
- **Step 4.7K:** in `C:\h7a-evidence\step4\4.7K` on `<test-host>` `status.txt`, `input-target.txt`, `KS-still-on.txt`, `KS-key-count.txt`, `KS-still-off.txt`, `KM-key-count.txt`, `input-log.txt`; on `<viewer-machine>` `4.7K-connected.png`, `4.7K-KS-stream-start.txt`, `4.7K-KS-stream.txt`, `4.7K-KM-stream-start.txt`, `4.7K-KM-stream.txt` and the stream logs they name (`out\stream-<time>-viewer-stream.log`).
- **Step 4.7R / 4.7RH / 4.7P:** in `C:\h7a-evidence\step4\4.7R` on `<test-host>`, the `autologon-off-*.txt` records copied before run 1 and per run `R<k>-status-before.txt`, `R<k>-4625-marker.txt`, `R<k>-gate-before.txt`, `R<k>-lock.txt`, `R<k>-lock-check.txt`, `R<k>-input-log.txt`, `R<k>-4625.txt`, `R<k>-status-locked.txt`, `R<k>-status-after.txt`, `R<k>-autologon-off.txt`, `R<k>-autologon-registry.txt` (for run `D1` the same files with `D1`; for runs `U<k>` the same files with `U<k>`, without the two `autologon` files, and with `U<k>-lock-check-unlock.txt`); on `<viewer-machine>` per run `4.7-R<k>-1-connected.png`, `4.7-R<k>-1-connected-grid.txt`, `4.7-R<k>-stream-start.txt`, `4.7-R<k>-stream.txt` and the stream log it names (`out\stream-<time>-viewer-stream.log`), `4.7-R<k>-2-locked.png`, `4.7-R<k>-2-locked-grid.txt` and the `grid-diff` line; in `C:\h7a-evidence\step4\4.7RH` `H<j>-marker.txt`, `H<j>-lock-check.txt` and `H<j>-input-log.txt`, and on `<viewer-machine>` `4.7RH-<j>-1-unlocked-grid.txt`, `4.7RH-<j>-2-after-input.png`, `4.7RH-<j>-2-after-input-grid.txt` and the `grid-diff` and `viewer-input` lines; for 4.7P (if run), in `C:\h7a-evidence\step4\4.7P`, this run's `probe-<ProbeRun>-before.txt`, `probe-<ProbeRun>-made.txt`, `probe-<ProbeRun>-pid.txt`, `probe-<ProbeRun>-lock.txt`, `probe-<ProbeRun>.csv`, `probe-<ProbeRun>-changes.txt`, `probe-<ProbeRun>-done.txt`, `probe-<ProbeRun>-cleanup.txt` (and `probe-<ProbeRun>-review.txt` if step 5 was run again).
- **Step 6:** Console output of both machines' clean-up, the uninstall (including `removed the JerisLinkHost event source`), registry removal, and staging folder removal.

### Results Table Template

Copy and fill out this table when reporting test results. **Runner** is `Bot` (elevated remote shell), `Bot (helper)` (through `h7a-console.ps1`), or `[Hand test]` (a person at the consoles). A [Hand test] row nobody ran is `Not run (hand test)`.

```markdown
## H7a Hand-Test Results

- **Date:** YYYY-MM-DD
- **PR / Commit SHA:** PR #102 (`8bf27ff`)
- **`JerisLinkHost.exe` SHA-256:** `<sha256>`
- **Console helper:** `h7a-console.ps1` from `c9f7e59`, SHA-256 `<sha256>`
- **Test host OS / build:** Windows 10/11 x64, Build `<build>` (VM / physical: `<type>`, GPU/display: `<gpu-or-headless>`)
- **Accounts tested:** `<test-admin>` (non-built-in local admin), `<test-user>` (standard user)
- **Viewer build:** `jerislink-windows-unsigned` from the `windows` workflow run `<run-id>` of `8bf27ff`, `Jerislink.exe` SHA-256 `<sha256>`, on `<viewer-machine>` (Windows build `<build>`)

### Service and Desktop Gate Checks (PASS / FAIL / Not verified)

| Step | Runner | Check | Result (`PASS`/`FAIL`/`Not verified`/`Not run (hand test)`) | Key Evidence (PIDs, exit codes, log excerpts, screenshots) |
| --- | --- | --- | --- | --- |
| 1.1 | Bot | Prerequisites & clean state (both machines) | | |
| 1.2 | Bot | Protected staging folder ACL (`staging ok`), build artifact & dev script unpacked | | |
| 1.4 | Bot (helper) | Helper SHA-256 on both machines, viewer staged, both consoles `Active` | | |
| 1.5 | Bot (helper) | `DisablePrivacyExperience = 1` (value before recorded), test picture in front (`front=1`, screenshot) | | |
| 2.1 | Bot | `host-service-dev.ps1 -Install` (`service path ok:`) & `-Status` | | |
| 2.2 | Bot | Service (`LocalSystem`, Session 0), ACL, `agent.identity`, `agent.desktop_gate on` | | |
| 3.1 | Bot | No password -> exit `78`, 30 s retry, nothing listens | | |
| 3.2 | Bot (helper) | Password set in the settings window -> SYSTEM agent in console session listens on `<tailnet-ip>` | | |
| 3.2H | [Hand test] | Password set by hand in the settings window | | |
| 3.3 | Bot | Kill agent -> backoff `1/2/4 s`, reset to `1 s` after `60 s` | | |
| 3.4 | Bot (helper) | Sign-out (`signout`) to the sign-in screen with a live viewer: not shown, not controllable (screenshots, no `4625`), `logon=none`, `token=none`, `sendto.pipe=off`, gate `Winlogon`; test picture in front first (`front=1`) | | |
| 3.4H | [Hand test] | Sign-out from the Start menu with a viewer connected | | |
| 3.5 | Bot (helper) | Automatic sign-in of `<test-user>`, then `<test-admin>` (restarts) -> new `boot=`, `service_pid=` and `agent_pid=` each time, the agent's own `agent.identity` in that user's session, `token=session`, that user's pipe, no old SID in the helper's lists, viewer picture and input, automatic sign-in cleared (`AutoAdminLogon=0`, no stored password, no record or task) | | |
| 3.5H | [Hand test] | Typed sign-in (`<test-user>`) & user switch (`<test-admin>`) -> agent replaced | | |
| 3.6 | Bot | `Stop-Service` -> agent ends immediately, nothing listens | | |
| 3.7a | Bot | Direct CLI refusals (`--service`, `--agent`) -> exit `64` | | |
| 3.7b | Bot | Refused host options (`--bind 0.0.0.0`, `--probe`) -> exit `1` (`1066`), this attempt's event, no `service.log` | | |
| 3.7c | Bot | Unsafe folder and junctions -> refused at install (no service, no process, nothing written) | | |
| 3.7d | Bot | Path changed after install (unsafe folder, junction) -> refused at start (`2`), this attempt's event, nothing written | | |
| 4.6 | Bot (helper) | UAC prompt -> not shown in the viewer, viewer keys do not answer it (`not_approved(<code>) marker=0`), gate `Winlogon`/`Default` (`locked=0`), same agent, recovery | | |
| 4.6H | [Hand test] | UAC prompt opened and answered by hand at the console | | |
| 4.7 | Bot (helper) | Lock screen -> not shown in the viewer, viewer input does not reach it (no `4625`), gate `capture=paused input=dropped locked=1`, no frame from the lock call on (`FrameAfterLock = 0`, `LockWindow = verified`, `FrameChecksFailed = 0`; `LockWindow = Not verified` makes 4.7 Not verified), `capture_fps=0.0` in every `stats` line from 3 s after the lock (`CaptureFpsNotZero = 0`, `GateOnWhileLocked = 0`), same agent while locked; desktop back by a restart with automatic sign-in (cleared again) | | |
| 4.7H | [Hand test] | `Win+L` and unlock with the password at the console -> no agent restart | | |
| 4.7K | Bot (helper) | Key counting checked on the machine, no lock: the viewer types about 8 s into the picture held still (`still-on`, KS) and 8 s into it moving (KM); each `key-count` PASS with `downs` = `ups` = the stream's `keys=<n>`, `keys_taken` = its `events_sent=<m>`, `up_missing=0`, `up_only=0`, KS `held_still=1 text_changes=0`, KM `text_changes` above `0`: PASS only when both are; any FAIL -> FAIL (4.7R's counting cannot be trusted); otherwise Not verified. 4.7R can be PASS only after a PASS here with the same helper | | |
| 4.7R | Bot (helper) | 10 locks `R1`–`R10` with a moving picture (odd runs group S: `lock`, picture held still around the call; even runs group M: `lock -Moving`), the viewer typing all through each lock (`viewer-stream`), each judged by `lock-check [-Moving]` plus its `grid-diff` and screenshot (a recognisable part of the lock screen in it: FAIL), `4625` query, `input-log` and restart record (run table below): PASS only when all 10 are PASS and 4.7K is PASS; any FAIL -> FAIL; otherwise any Not verified, fewer than 10 runs, or 4.7K not PASS -> Not verified | | |
| 4.7RU | Bot (helper) and Person (unlocks) | Instead of or besides `R1`–`R10`, only with a person unlocking each run: 10 locks `U1`–`U10` in one session, as 4.7R, each judged by `lock-check` after the unlock with `end=unlock`, a number in `reopen_ms`, `reopen_input=on`, `agent_after_unlock=same` (run table below); as a whole as 4.7R. `Not run` when not made | | |
| 4.7RH | [Hand test] | `Win+L` 5 times at the console, viewer input tried while locked, unlock with the password; each `lock-check ... mode=event` PASS with `end=unlock`, `reopen_ms=<n>`, `reopen_input=on`, `fps_after_reopen` above `0.0`, `agent_after_unlock=same`; after each unlock `grid-diff same=0` and `h7aback<j>` in `input-log` (run table below). Not covered: from `Win+L` to the first lock event | | |
| 4.7P | Bot (optional, disposable test VM only) | Observe and Record: read-only SYSTEM probe every 10 ms (input desktop, `SessionFlags`, `LogonUI`/`LockApp`; no desktop switch) around one lock; cleanup `probe_left=0 probe_running=0 ... as_before=1` (a `PSEXESVC` service or file and a Sysinternals EULA setting that were there before are left). `Not run (optional)` when skipped | | |

### Repeated Locks, Each Run (Steps 4.7R and 4.7RH)

From each run's `lock-check` lines (`paused_ms`: ms from the lock call, for a hand run from the first lock event, to the first `capture=paused` gate line), its `4625` query and `input-log`. `R<k>` are the Bot's runs with restarts and `U<k>` the runs a person unlocked (`mode=call`; group `S` on odd `<k>`, `M` on even), `H<j>` the hand runs (`mode=event`, group `n/a`).

| Run | Runner | Group | `paused_ms` | `input_desktop` / `why` / `locked` / `lock_screen` | `winlogon` | `lock_flag_before_default` | `capture_on` / `total_moved` | `last_frame_ms` / `frame_after_call` | `gate_at_close` / `gate_last` / `sent_after_close` / `tried_after_close` / `viewer_tried_after_close` / `taken` / `keys_taken` / `picture_keys` / `up_missing` / `keys_before_call` / `first_interval_tried` / `keys_queued_after_close` / `keys_at_close` / `focus_lost` | `picture_still` / `still_ms` / `held_to_close` | New `4625` / `target.enter` in `input-log` | `reopen_ms` / `reopen_input` / `fps_after_reopen` (U and H only) | Verdict (`PASS`/`FAIL`/`Not verified`) and reasons |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| D1 | Bot (helper), diagnostic `lock -ViaTask` (not in 4.7R's verdict) | S | | | | | | | | | | | |
| R1 | Bot (helper) | S | | | | | | | | | | | |
| R2 | Bot (helper) | M | | | | | | | | | | | |
| R3 | Bot (helper) | S | | | | | | | | | | | |
| R4 | Bot (helper) | M | | | | | | | | | | | |
| R5 | Bot (helper) | S | | | | | | | | | | | |
| R6 | Bot (helper) | M | | | | | | | | | | | |
| R7 | Bot (helper) | S | | | | | | | | | | | |
| R8 | Bot (helper) | M | | | | | | | | | | | |
| R9 | Bot (helper) | S | | | | | | | | | | | |
| R10 | Bot (helper) | M | | | | | | | | | | | |
| U1 | Bot (helper), Person unlocks | S | | | | | | | | | | | |
| U2 | Bot (helper), Person unlocks | M | | | | | | | | | | | |
| U3 | Bot (helper), Person unlocks | S | | | | | | | | | | | |
| U4 | Bot (helper), Person unlocks | M | | | | | | | | | | | |
| U5 | Bot (helper), Person unlocks | S | | | | | | | | | | | |
| U6 | Bot (helper), Person unlocks | M | | | | | | | | | | | |
| U7 | Bot (helper), Person unlocks | S | | | | | | | | | | | |
| U8 | Bot (helper), Person unlocks | M | | | | | | | | | | | |
| U9 | Bot (helper), Person unlocks | S | | | | | | | | | | | |
| U10 | Bot (helper), Person unlocks | M | | | | | | | | | | | |
| H1 | [Hand test] | n/a | | | | | | | | | | | |
| H2 | [Hand test] | n/a | | | | | | | | | | | |
| H3 | [Hand test] | n/a | | | | | | | | | | | |
| H4 | [Hand test] | n/a | | | | | | | | | | | |
| H5 | [Hand test] | n/a | | | | | | | | | | | |

### Viewer Checks (Observe and Record)

| Step | Runner | Item | Observed Behaviour | Log Excerpts / Notes |
| --- | --- | --- | --- | --- |
| 4.1 | Bot (helper) | Picture (`grid-diff`, backend, size, fps) | | |
| 4.1H | [Hand test] | Picture follows a moving window smoothly | | |
| 4.2 | Bot (helper) | Input (click, typing, `Enter` in the test text box) | | |
| 4.2H | [Hand test] | Cursor shape, right-click, scroll, Task Manager button | | |
| 4.3 | Bot (helper) | Clipboard (text both directions) | | |
| 4.3H | [Hand test] | Clipboard with `Ctrl+C` / `Ctrl+V` | | |
| 4.4 | Bot (helper) | Audio (`audio.levels` during the test tone) | | |
| 4.4H | [Hand test] | Audio heard on `<viewer-machine>` | | |
| 4.5 | Bot (helper) | File transfer (`--send-to` both ways, owner, SHA-256, `--install-send-to`) | | |
| 4.5H | [Hand test] | `Ctrl+V` paste, drag and drop, `Ctrl+C`, Explorer **Send to** menu, folder auto-open | | |

### Cleanup (PASS / FAIL)

| Step | Runner | Check | Result (`PASS`/`FAIL`) | Notes |
| --- | --- | --- | --- | --- |
| 6.1 | Bot (helper) | Helper tasks, files (`JerisLinkH7aTest`, `JerisLinkH7aFiles`), password files, automatic sign-in (`autologon-check cleared=1` and the same as Step 1.4, `AutologonAsBefore : True`, else stop), viewer stage (only then), and Step 3.7c/3.7d test objects removed (both machines) | | |
| 6.2 | Bot | Service uninstalled, event source removed & dev folder removed | | |
| 6.3 | Bot | Test password, registry config, Send to shortcut & staging folder (only after `autologon-check cleared=1` and no `AutoLogonCount`) removed; audit setting and `DisablePrivacyExperience` (Step 1.5) restored | | |
```

---

## 6. Cleanup

### Step 6.1 — Remove the Helper's Tasks and Files and the Step 3.7 Test Objects (Both Machines)

Only after Step 5.1 has copied the evidence. On `<test-host>` (`cleanup` clears an automatic sign-in the helper armed and keeps its task and record when that does not read back cleared; `autologon-check` then reads everything back without changing anything, and `status` gives the automatic sign-in to compare with the line Step 1.4 kept):

```powershell
# <test-host>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$H = Join-Path $env:ProgramFiles 'JerisLinkHostStage\h7a-console.ps1'
$Clean = @(& $H cleanup -All)
$Clean
$Check = $null
$Check = @(& $H autologon-check)
$Check
$BeforeFile = 'C:\h7a-evidence\1.4-autologon-before.txt'
# The automatic sign-in now (status), field by field against the line Step 1.4 kept. Anything more than
# then, an earlier value or account changed or gone, a value that could not be read, or the helper's task
# or record left: $AutologonAsBefore is False and $AutologonDiff says what
$St = @()
$St = @(& $H status)
$Now = @($St | Where-Object { $_ -match '^h7a\.status autologon ' })
$Was = @(Get-Content -LiteralPath $BeforeFile -ErrorAction SilentlyContinue | Where-Object { $_ -match '^h7a\.status autologon ' })
$Diff = @()
if ($Now.Count -ne 1) { $Diff += 'line_missing=now' }
if ($Was.Count -ne 1) { $Diff += 'line_missing=step_1.4' }
if ($Diff.Count -eq 0) {
    $n = @{}; foreach ($m in [regex]::Matches($Now[0], '(\w+)=(\S*)')) { $n[$m.Groups[1].Value] = $m.Groups[2].Value }
    $b = @{}; foreach ($m in [regex]::Matches($Was[0], '(\w+)=(\S*)')) { $b[$m.Groups[1].Value] = $m.Groups[2].Value }
    foreach ($k in 'auto_admin_logon', 'autologon_count', 'default_password', 'lsa_secret') {
        $x = $b[$k]; $y = $n[$k]
        if ($null -eq $x -or $null -eq $y -or $x -match '^error' -or $y -match '^error') { $Diff += "$k=not_read(step_1.4:$x,now:$y)"; continue }
        # Windows signs in by itself only with AutoAdminLogon=1 (clearing writes 0): on (1) or off
        if ($k -eq 'auto_admin_logon') { $x = [int]($x -eq '1'); $y = [int]($y -eq '1') }
        if ("$x" -ne "$y") { $Diff += "$k step_1.4=$x now=$y" }
    }
    foreach ($k in 'off_task', 'marker') { if ($n[$k] -ne '0') { $Diff += "$k=$($n[$k])" } }
    # An automatic sign-in set up before the test (Step 1.4: AutoAdminLogon=1, a stored password or an
    # AutoLogonCount) must still sign in the same account, <domain>\<user>, and both lines must name one:
    # a part that is blank or absent (status prints absent for a registry value that is not there) is
    # missing. Without one, Windows rewrites DefaultUserName at sign-ins, so it is not compared there
    if ($b['auto_admin_logon'] -eq '1' -or $b['lsa_secret'] -ne 'absent' -or $b['default_password'] -ne 'absent' -or $b['autologon_count'] -ne 'absent') {
        $xu = if ($Was[0] -match ' default_user=(.*) autologon_count=') { $Matches[1] }
        $yu = if ($Now[0] -match ' default_user=(.*) autologon_count=') { $Matches[1] }
        $Named = { param($u) $p = @("$u" -split '\\', 2); $p.Count -eq 2 -and @($p | Where-Object { $_.Trim() -notin '', 'absent' }).Count -eq 2 }
        if ($null -eq $xu -or $null -eq $yu) { $Diff += 'default_user=not_read' }
        elseif (-not (& $Named $xu) -or -not (& $Named $yu)) { $Diff += "default_user=missing(step_1.4:$xu,now:$yu)" }
        elseif ($xu -ne $yu) { $Diff += "default_user step_1.4=$xu now=$yu" }
    }
}
$AutologonAsBefore = ($Diff.Count -eq 0)
$AutologonDiff = $Diff -join '; '
$w = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'

# Step 3.7c/3.7d objects, in case those steps stopped half-way (links first, removed as links only)
foreach ($l in 'JerisLinkHostTestInstallLink', 'JerisLinkHostTestStartLink') {
    $p = Join-Path $env:ProgramFiles $l
    if (Test-Path -LiteralPath $p) { [IO.Directory]::Delete($p) }
}
foreach ($d in 'JerisLinkHostTestUnsafe', 'JerisLinkHostTestTarget') {
    $p = Join-Path $env:ProgramFiles $d
    if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
}
$null = net.exe localgroup jlh7anobody /delete 2>&1

[pscustomobject]@{
    AutologonCleared  = [bool]($Check -match '^h7a\.autologon-check cleared=1 ')
    AutologonAsBefore = $AutologonAsBefore
    AutologonDiff     = $AutologonDiff
    HelperTasks       = @(Get-ScheduledTask -TaskName 'H7aConsole-*' -ErrorAction SilentlyContinue).Count
    HelperRootExists  = (Test-Path -LiteralPath (Join-Path $env:ProgramData 'JerisLinkH7aTest'))
    HelperFilesExists = (Test-Path -LiteralPath (Join-Path $env:ProgramData 'JerisLinkH7aFiles'))
    AutologonRecord   = (Test-Path -LiteralPath 'HKLM:\SOFTWARE\JerisLinkH7aTest')
    AutoAdminLogon    = $w.AutoAdminLogon
    DefaultPassword   = [bool]$w.PSObject.Properties['DefaultPassword']
    AutoLogonCount    = [bool]$w.PSObject.Properties['AutoLogonCount']
    TestObjects       = (@(Get-ChildItem -LiteralPath $env:ProgramFiles -Force -Filter 'JerisLinkHostTest*').Name -join ', ')
    TestGroupExists   = [bool](Get-LocalGroup -Name jlh7anobody -ErrorAction SilentlyContinue)
} | Format-List
```

On `<viewer-machine>` (`cleanup` also closes a viewer the helper started and puts the user's saved viewer address back):

```powershell
# <viewer-machine>
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
$VStage = Join-Path $env:ProgramFiles 'JerisLinkViewerStage'
$H = Join-Path $VStage 'h7a-console.ps1'
$Clean = @(& $H cleanup -All)
$Clean
$BeforeFile = 'C:\h7a-evidence\viewer\1.4-autologon-before.txt'
# The automatic sign-in now (status), field by field against the line Step 1.4 kept. Anything more than
# then, an earlier value or account changed or gone, a value that could not be read, or the helper's task
# or record left: $AutologonAsBefore is False and $AutologonDiff says what
$St = @()
$St = @(& $H status)
$Now = @($St | Where-Object { $_ -match '^h7a\.status autologon ' })
$Was = @(Get-Content -LiteralPath $BeforeFile -ErrorAction SilentlyContinue | Where-Object { $_ -match '^h7a\.status autologon ' })
$Diff = @()
if ($Now.Count -ne 1) { $Diff += 'line_missing=now' }
if ($Was.Count -ne 1) { $Diff += 'line_missing=step_1.4' }
if ($Diff.Count -eq 0) {
    $n = @{}; foreach ($m in [regex]::Matches($Now[0], '(\w+)=(\S*)')) { $n[$m.Groups[1].Value] = $m.Groups[2].Value }
    $b = @{}; foreach ($m in [regex]::Matches($Was[0], '(\w+)=(\S*)')) { $b[$m.Groups[1].Value] = $m.Groups[2].Value }
    foreach ($k in 'auto_admin_logon', 'autologon_count', 'default_password', 'lsa_secret') {
        $x = $b[$k]; $y = $n[$k]
        if ($null -eq $x -or $null -eq $y -or $x -match '^error' -or $y -match '^error') { $Diff += "$k=not_read(step_1.4:$x,now:$y)"; continue }
        # Windows signs in by itself only with AutoAdminLogon=1 (clearing writes 0): on (1) or off
        if ($k -eq 'auto_admin_logon') { $x = [int]($x -eq '1'); $y = [int]($y -eq '1') }
        if ("$x" -ne "$y") { $Diff += "$k step_1.4=$x now=$y" }
    }
    foreach ($k in 'off_task', 'marker') { if ($n[$k] -ne '0') { $Diff += "$k=$($n[$k])" } }
    # An automatic sign-in set up before the test (Step 1.4: AutoAdminLogon=1, a stored password or an
    # AutoLogonCount) must still sign in the same account, <domain>\<user>, and both lines must name one:
    # a part that is blank or absent (status prints absent for a registry value that is not there) is
    # missing. Without one, Windows rewrites DefaultUserName at sign-ins, so it is not compared there
    if ($b['auto_admin_logon'] -eq '1' -or $b['lsa_secret'] -ne 'absent' -or $b['default_password'] -ne 'absent' -or $b['autologon_count'] -ne 'absent') {
        $xu = if ($Was[0] -match ' default_user=(.*) autologon_count=') { $Matches[1] }
        $yu = if ($Now[0] -match ' default_user=(.*) autologon_count=') { $Matches[1] }
        $Named = { param($u) $p = @("$u" -split '\\', 2); $p.Count -eq 2 -and @($p | Where-Object { $_.Trim() -notin '', 'absent' }).Count -eq 2 }
        if ($null -eq $xu -or $null -eq $yu) { $Diff += 'default_user=not_read' }
        elseif (-not (& $Named $xu) -or -not (& $Named $yu)) { $Diff += "default_user=missing(step_1.4:$xu,now:$yu)" }
        elseif ($xu -ne $yu) { $Diff += "default_user step_1.4=$xu now=$yu" }
    }
}
$AutologonAsBefore = ($Diff.Count -eq 0)
$AutologonDiff = $Diff -join '; '
# Only when no automatic sign-in the helper armed is left (its task runs the helper from this folder)
# and the automatic sign-in is the same as in Step 1.4: nothing left over, nothing unread
if ($Clean -contains 'h7a.cleanup armed_autologon_left=0' -and $AutologonAsBefore) { Remove-Item -LiteralPath $VStage -Recurse -Force }
else { Write-Warning "staging folder kept: cleanup did not end with armed_autologon_left=0, or the automatic sign-in differs from Step 1.4 ($AutologonDiff); stop (see below)" }
[pscustomobject]@{
    AutologonAsBefore = $AutologonAsBefore
    AutologonDiff     = $AutologonDiff
    HelperTasks       = @(Get-ScheduledTask -TaskName 'H7aConsole-*' -ErrorAction SilentlyContinue).Count
    HelperRootExists  = (Test-Path -LiteralPath (Join-Path $env:ProgramData 'JerisLinkH7aTest'))
    HelperFilesExists = (Test-Path -LiteralPath (Join-Path $env:ProgramData 'JerisLinkH7aFiles'))
    ViewerStageExists = (Test-Path -LiteralPath $VStage)
    Udp38402InUse     = (@(Get-NetUDPEndpoint -LocalPort 38402 -ErrorAction SilentlyContinue).Count -gt 0)
} | Format-List
```

**Stop condition (before Step 6.2 and 6.3):** on `<test-host>`, `cleanup` must end with `h7a.cleanup armed_autologon_left=0`, `autologon-check` with `h7a.autologon-check cleared=1` (`AutologonCleared : True`), and the automatic sign-in must be the same as in Step 1.4 (`AutologonAsBefore : True`); on `<viewer-machine>`, `cleanup` must end with `h7a.cleanup armed_autologon_left=0` and `AutologonAsBefore` must be `True` (only then does the block delete the staging folder). `armed_autologon_left=0` only says the helper's task and record are gone, not that the automatic sign-in is as it was, so each block also compares the `h7a.status autologon` line after `cleanup` with the one Step 1.4 kept, field by field: `auto_admin_logon` (on, `1`, or off, anything else: `absent`, `0`), `autologon_count`, `default_password` and `lsa_secret` must be the same, and `off_task` and `marker` must be `0`. Where the Step 1.4 line shows an automatic sign-in set up before the test (`auto_admin_logon=1`, `lsa_secret` or `default_password` not `absent`, or an `autologon_count`), `default_user` must be the same too: the whole account, `<domain>\<user>`, that it signs in (compared as Windows compares account names, without regard to case), and both lines must name it: where either line has a blank part, a part `absent` (the registry value is not there, for example `absent\absent`) or no `\`, the account is missing and the run stops. Where it shows none, `default_user` is not compared: Windows rewrites it at sign-ins. `AutologonDiff` lists each difference: `<field> step_1.4=<value> now=<value>` (something is left over that was not there before the test, or something that was there, such as an earlier `AutoLogonCount`, is changed or gone), `<field>=not_read(...)` (a value could not be read, for example `lsa_secret=error<n>`), `line_missing=now` or `line_missing=step_1.4` (`status` failed, or Step 1.4's file is missing or has no such line), `off_task=1` or `marker=1` (the helper's task or record is left), `default_user step_1.4=<account> now=<account>`, `default_user=missing(step_1.4:<account>,now:<account>)` or `default_user=not_read` (the automatic sign-in from before the test would now sign in another account, one of the two lines names no account, or its account could not be read). If `cleanup` prints `armed_autologon_left=1 error=not_cleared` (exit code 1), `autologon-check` prints `cleared=0` (exit code 1), `AutologonAsBefore` is `False`, or `AutologonRecord`, `AutoAdminLogon`, `DefaultPassword`, `AutoLogonCount` or `HelperTasks` differ from the values below: **stop**. Do not run Step 6.2 or 6.3 and do not delete the staging folder: the task that clears the automatic sign-in runs the helper from there. That task is the only thing that tries again on its own: if it is gone while the record is left (removed by hand, for example), `autologon-check` adds `no_task_to_retry=1` and nothing clears it until `autologon-off` or `cleanup` does, from the record. Run `& $H autologon-off` (exit code 0 and `cleared=1` once it is cleared), then this block again. `autologon-off` clears only what the helper armed: with neither its record nor its task left it changes nothing (`h7a.autologon-off skipped=not_armed_by_this_helper`, plus `autologon_not_from_this_helper=1` when an automatic sign-in is set up), so a difference that is left with `off_task=0 marker=0`, or a value that cannot be read, is not the helper's to change. If it still does not read back cleared, or `AutologonAsBefore` stays `False`, record FAIL with the output and `AutologonDiff`, and leave the machine as it is for its owner.

**What to look for:**
- `h7a.cleanup password_stored=0 runs=0 root=0 files=0` and `h7a.cleanup armed_autologon_left=0` on both machines (the stored test password, the run folders, `%ProgramData%\JerisLinkH7aTest`, `make-file`'s `%ProgramData%\JerisLinkH7aFiles`, and the helper's task and record are gone). `cleanup` first checks `%ProgramData%\JerisLinkH7aTest` the same way as `prepare` does (Step 1.4: a folder, no link, made by the helper, nobody else may change it). When it fails (a link, a file, another owner, an access list that is not protected), nothing in it is read or removed (not the run folders, the saved viewer address or the stored password, and not the folder with `-All`): `cleanup` prints `h7a.cleanup root_left=1 error='<reason>' ...` and `root=1`. `JerisLinkH7aFiles` is removed only when it passes the same check, and every folder in it too; anything else of that name (a link, a file, another folder) is left as it is, with `h7a.cleanup files_left=1 error='<reason>' ...` and `files=1`. Either line is a FAIL below: record it and delete that object by hand as an administrator (for a link, the link itself, never what it points to). `h7a.cleanup autologon ...` and the `h7a.status autologon ...` line after it show the same `auto_admin_logon` (on or off), `autologon_count`, `default_password` and `lsa_secret` as the Step 1.4 line, and `off_task=0 marker=0`. On `<test-host>` that is `auto_admin_logon=0 ... autologon_count=absent default_password=absent lsa_secret=absent off_task=0 marker=0`: the `AutoLogonCount=1` and the password Step 3.5's `autologon` wrote are gone. Also on `<test-host>`: `h7a.autologon-check cleared=1 ...`.
- `<test-host>`: `AutologonCleared : True`, `AutologonAsBefore : True`, `AutologonDiff` empty, `HelperTasks : 0`, `HelperRootExists : False`, `HelperFilesExists : False`, `AutologonRecord : False`, `AutoAdminLogon : 0`, `DefaultPassword : False`, `AutoLogonCount : False`, `TestObjects` empty, `TestGroupExists : False`.
- `<viewer-machine>`: `AutologonAsBefore : True`, `AutologonDiff` empty, `HelperTasks : 0`, `HelperRootExists : False`, `HelperFilesExists : False`, `ViewerStageExists : False`, `Udp38402InUse : False`.
- An automatic sign-in or an `AutoLogonCount` that was already there before this test stays as it was and is not a FAIL: `cleanup` prints `h7a.cleanup autologon_not_from_this_helper=1 (left as it is)`, and `AutologonAsBefore : True` means it has the same values as in the Step 1.4 line (for example `autologon_count=3`, or `lsa_secret=present`, in both) and still signs in the same account (`default_user`, the same `<domain>\<user>` in both lines, with no part blank or `absent`). The helper removes only the count it wrote: Step 3.5's `autologon` refuses to arm while `AutoAdminLogon=1`, a stored password or an `AutoLogonCount` is there, so the `AutoLogonCount=1` it writes on `<test-host>` is the only count `cleanup` or `autologon-off` removes. So `<test-host>` cannot have one before the test, and on `<viewer-machine>` `autologon_count` must still be its Step 1.4 value.

**PASS / FAIL:**
- **PASS:** All values as above on both machines.
- **FAIL:** `cleanup` ends with `armed_autologon_left=1`, `AutologonCleared : False`, `AutologonAsBefore : False` on either machine (the automatic sign-in differs from Step 1.4: something left over, an `AutoLogonCount` or sign-in from before the test changed or removed, or now for another account or with no account named in either line, a value not read, or the task or record left; record `AutologonDiff`), or a helper task, the helper folder or `JerisLinkH7aFiles`, an automatic sign-in the helper armed or its record (`AutoAdminLogon : 1`, a stored password, or `AutologonRecord : True`, where the Step 1.4 line did not already show them), a `JerisLinkHostTest*` object, the `jlh7anobody` group, the viewer staging folder, or a viewer process is left.

---

### Step 6.2 — Uninstall the Service and Remove Dev Files

Only after Step 6.1 met its stop condition (`AutologonCleared : True`). Run in the elevated PowerShell on `<test-host>`:

```powershell
# <test-host>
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

### Step 6.3 — Remove the Test Password, Send to Shortcut, Staging Folder, and Other Leftovers; Put Back the Privacy Settings Policy

Because `--connection-settings` has no "clear password" button and `host-service-dev.ps1 -Uninstall` intentionally leaves registry settings intact, delete the host's registry key, `<test-admin>`'s **Send to** shortcut (Step 4.5), and the protected staging folder created in Step 1.2 in the elevated PowerShell on `<test-host>`:

```powershell
# <test-host>
# Remove the host password and settings (same key that --ci-host-password clear deletes)
Remove-Item -Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost' -Recurse -Force -ErrorAction SilentlyContinue

# Optional: remove the staging ledger key created during file tests
Remove-Item -Path 'HKLM:\SOFTWARE\JerisLinkHost' -Recurse -Force -ErrorAction SilentlyContinue

# <test-admin>'s Send to shortcut (Step 4.5), through that user's profile folder:
# this shell's own %APPDATA% may belong to another account
$sid = (Get-LocalUser -Name '<test-admin>').SID.Value
$prof = (Get-CimInstance Win32_UserProfile -Filter "SID='$sid'").LocalPath
$lnk = Join-Path $prof 'AppData\Roaming\Microsoft\Windows\SendTo\JerisLink.lnk'
Remove-Item -LiteralPath $lnk -Force -ErrorAction SilentlyContinue

# Remove the protected staging folder created in Step 1.2 (C:\h7a-evidence is separate), only when the
# automatic sign-in reads back cleared: the task that clears it runs the helper from this folder
$StageDir = Join-Path $env:ProgramFiles 'JerisLinkHostStage'
$Check = $null
$Check = @(& (Join-Path $StageDir 'h7a-console.ps1') autologon-check)
$Check
$AutologonCleared = [bool]($Check -match '^h7a\.autologon-check cleared=1 .* autologon_count=absent ')
# Once more from the registry, right before the delete: no AutoLogonCount left (false if it cannot be read)
$AutoLogonCountAbsent = $false
$AutoLogonCountAbsent = -not (Get-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon' -ErrorAction Stop).PSObject.Properties['AutoLogonCount']
if ($AutologonCleared -and $AutoLogonCountAbsent) { Remove-Item -LiteralPath $StageDir -Recurse -Force -ErrorAction SilentlyContinue }
else { Write-Warning 'The automatic sign-in does not read back as cleared, or an AutoLogonCount is left: the staging folder is kept. Stop (Step 6.1, stop condition).' }

# Verify password/settings key, shortcut, and staging folder are gone
[pscustomobject]@{
    AutologonCleared     = $AutologonCleared
    AutoLogonCountAbsent = $AutoLogonCountAbsent
    RegistryKeyExists    = (Test-Path 'HKLM:\SOFTWARE\Jeris\JerisLinkHost')
    SendToLinkExists     = (Test-Path -LiteralPath $lnk)
    StageDirExists       = (Test-Path -LiteralPath $StageDir)
} | Format-List
```

Then put back the privacy settings policy Step 1.5 set (`DisablePrivacyExperience`), from the value it recorded before the test:

```powershell
# <test-host>
# One statement: an error anywhere in it stops it before anything changes
& {
    $k = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\OOBE'
    $OpenFile = 'C:\h7a-evidence\1.5-privacy-open.txt'
    # The run Step 1.5 recorded, and only that run's own saved value
    $Open = @(Get-Content -LiteralPath $OpenFile -ErrorAction Stop)
    if ($Open.Count -ne 1 -or $Open[0] -notmatch '^\d{8}-\d{6}$') { throw "$OpenFile does not name one run: $Open" }
    $Run = $Open[0]
    $BeforeFile = "C:\h7a-evidence\1.5-privacy-before-$Run.txt"
    $Was = @(Get-Content -LiteralPath $BeforeFile -ErrorAction Stop)
    if ($Was.Count -ne 1 -or $Was[0] -notmatch '^key=([01]) value=(absent|-?\d+)$') { throw "$BeforeFile is not one 'key=<0|1> value=<absent|n>' line: $Was" }
    $KeyWas = $Matches[1]; $ValWas = $Matches[2]
    if ($ValWas -eq 'absent') {
        if (Test-Path -LiteralPath $k) { Remove-ItemProperty -LiteralPath $k -Name DisablePrivacyExperience -ErrorAction SilentlyContinue }
        # The key too when Step 1.5 made it, and only while nothing else is in it
        if ($KeyWas -eq '0' -and (Test-Path -LiteralPath $k)) {
            $i = Get-Item -LiteralPath $k
            if ($i.ValueCount -eq 0 -and $i.SubKeyCount -eq 0) { Remove-Item -LiteralPath $k }
        }
    } else {
        New-ItemProperty -LiteralPath $k -Name DisablePrivacyExperience -PropertyType DWord -Value ([int]$ValWas) -Force | Out-Null
    }
    $ValNow = if (Test-Path -LiteralPath $k) { (Get-ItemProperty -LiteralPath $k).DisablePrivacyExperience }
    $ValNowText = if ($null -eq $ValNow) { 'absent' } else { [string][int]$ValNow }
    "PrivacyRun = $Run"
    "PrivacyBefore = $($Was[0])"
    "PrivacyNow = key=$([int](Test-Path -LiteralPath $k)) value=$ValNowText"
    # The run ends once the value is back, so the next test records its own; until then the next Step 1.5 stops on it
    if ($ValNowText -eq $ValWas) { Remove-Item -LiteralPath $OpenFile -ErrorAction Stop; 'PrivacyRunClosed = 1' } else { 'PrivacyRunClosed = 0' }
}
```

Expected: `PrivacyRun` is the run Step 1.5 printed, `PrivacyNow` reads the same as `PrivacyBefore` (`key=` and `value=`), and `PrivacyRunClosed = 1` (`1.5-privacy-open.txt` deleted, so the next test records its own value). If Step 1.5 made the key and something else has been put in it since, the key stays (`key=1 value=absent` against `key=0 value=absent`): record what is in it and leave it; the run is still closed, since the value is back. If the block stops (`1.5-privacy-open.txt` missing or not one run, or that run's `1.5-privacy-before-<run>.txt` missing or not one `key=<0|1> value=<absent|n>` line), it changes nothing: record it and put the value back by hand from the `PrivacyBefore` line Step 1.5 printed. With `PrivacyRunClosed = 0`, `1.5-privacy-open.txt` stays and the next test's Step 1.5 stops on it until the value is put back.

Then put back the rest of what the test changed:
- If Step 3.4 turned on failure auditing for sign-ins, turn it off again: `auditpol.exe /set /subcategory:'{0CCE9215-69AE-11D9-BED3-505054503030}' /failure:disable`.
- If `<test-user>` is still signed in from the [Hand test] in Step 3.5 (a disconnected session, not the console), sign it out: find its `ID` with `query user`, then `logoff <ID>`.
- Copy `C:\h7a-evidence` off both machines before you reset or delete them.

*(Note: if you built `JerisLinkHostAuthTest.exe` from source for CI-style testing, `$env:CI='true'; .\JerisLinkHostAuthTest.exe --ci-host-password clear` deletes the exact same `HKLM\SOFTWARE\Jeris\JerisLinkHost` key.)*

**What to look for:**
- `h7a.autologon-check cleared=1 ... autologon_count=absent ...`, `AutologonCleared : True` and `AutoLogonCountAbsent : True` (read again from the registry right before the delete) before the staging folder is removed. Otherwise the folder is kept: stop, as in Step 6.1's stop condition.
- `RegistryKeyExists : False` (`HKLM:\SOFTWARE\Jeris\JerisLinkHost` is gone).
- `SendToLinkExists : False`.
- `StageDirExists : False` (`%ProgramFiles%\JerisLinkHostStage` is gone).
- `PrivacyNow` the same as `PrivacyBefore`, `PrivacyRunClosed = 1`.

**PASS / FAIL:**
- **PASS:** `HKLM:\SOFTWARE\Jeris\JerisLinkHost`, `<test-admin>`'s `JerisLink.lnk`, and `%ProgramFiles%\JerisLinkHostStage` no longer exist (test password, listen settings, shortcut, and staging folder removed), the audit setting is back as it was before Step 3.4, and `DisablePrivacyExperience` is back as Step 1.5 recorded it (`PrivacyNow` the same as `PrivacyBefore`, or only the key left for the reason above, recorded).
- **FAIL:** `AutologonCleared : False` (the staging folder is kept: stop as in Step 6.1), `RegistryKeyExists`, `SendToLinkExists`, or `StageDirExists` still returns `True`, or `PrivacyNow` shows another `value=` than `PrivacyBefore` (`PrivacyRunClosed = 0`), or the block stopped.

---

## References

- `tsdiscon`, `tscon`, `logoff` (each says it does not support the console session): https://learn.microsoft.com/windows-server/administration/windows-commands/tsdiscon, https://learn.microsoft.com/windows-server/administration/windows-commands/tscon, https://learn.microsoft.com/windows-server/administration/windows-commands/logoff
- `ExitWindowsEx` (`EWX_LOGOFF` signs out the calling process's session; used by `signout`): https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-exitwindowsex
- Automatic sign-in (`AutoAdminLogon`, `DefaultUserName`, `DefaultDomainName`, `AutoLogonCount`; used by `autologon`): https://learn.microsoft.com/troubleshoot/windows-server/user-profiles-and-logon/turn-on-automatic-logon
- LSA private data (where `autologon` keeps the password instead of the registry `DefaultPassword` value): https://learn.microsoft.com/windows/win32/api/ntsecapi/nf-ntsecapi-lsastoreprivatedata
- NTSTATUS values (`0x40010004` is `DBG_TERMINATE_PROCESS`, the agent's exit code when Windows signs the user out; any process can use it, so the service waits for the sign-out before it calls the exit one, Steps 3.4 and 3.5): https://learn.microsoft.com/openspecs/windows_protocols/ms-erref/596a1078-e883-4972-9bbc-49e60bebca55
