# Smoothness measurement tools

Tools to compare the viewer's smoothness with another remote-desktop app on
the same host, network and screen mode: key-to-screen latency, frame rate and
dropped frames, recovery after a short network outage, and picture quality at
a fixed bitrate. They are test tools only; nothing here is built into the
product.

Setup: the host shows `jlsmooth-page.html` full screen in a browser. The
viewer machine (Windows) shows the host's screen in the app under test. The
probe on the viewer machine watches its own screen, finds the page, reads the
barcode the page draws on every frame and presses keys that the page reacts
to. One clock (QPC on the viewer machine) times everything.

## Files

| File | What it is |
| --- | --- |
| `jlsmooth-page.html` | T1. Test page for the host. Draws corner finders, a 5-word barcode (frame id, mode, missed vsyncs, key count, key lag, canvas size, DPR), a latency patch that flips on each `J` key, and content: `0` flat, `1` heavy scroll, `2` light box, `3` still detail, `4` slow scroll. Keys `0`-`4` pick the content; `?mode=N` sets it at load. `?selftest=1` draws fixed frames and prints their hashes. |
| `jlsmooth.ps1` | T2. Probe for the viewer machine (Windows PowerShell 5.1). DXGI Desktop Duplication + SendInput. Modes: `selftest`, `calib`, `launch`, `find`, `shot`, `click`, `latency`, `fps`, `outage`, `quality`, `close`. Elevated, it reads, starts and writes only what admins alone can change: exit 4 before it reads or writes anything, exit 2 with the reason in its log before it starts a program ([Elevation](#elevation)); before any key it logs its own integrity level and the app window's and stops when the window's is higher. See the comment at the top of the file. |
| `jlsmooth-run.ps1` | Runs `jlsmooth.ps1` in the interactive session through a scheduled task (`JLSmoothProbe`, run level Limited: the task never asks for elevation; see [Elevation](#elevation) for the accounts Windows still runs elevated), for use over ssh. Keeps its own files (arguments, end file, outage CSV) in `<Run>-runner`, which the probe may only read, and only reads, as data, what the probe writes in `<Run>`. Elevated, in every mode, it first checks that only SYSTEM, Administrators and TrustedInstaller can change or swap its scripts and `-Root` (with every folder above them) and makes both run folders admin-only. For `-Mode outage` it must be elevated and needs `-App jerislink` or `-App parsec`: it binds the set to that app and to the console session it checks itself, and does the firewall work (through `jlsmooth-outage.ps1`) while the probe watches the picture. Same parameters, plus `-TaskTimeoutMin`. |
| `jlsmooth-outage.ps1` | T3. Cuts one app's UDP for N seconds with two Windows Firewall rules (group `JLSMOOTH`) through the COM API, removes them in `finally`, and arms a SYSTEM task (`JLSmoothCleanup`) that removes every `JLSMOOTH` rule 60 s later in case of a crash. That task runs only the signed `powershell.exe` from System32 with a fixed inline command (no file from this folder); the script checks the signature and that only SYSTEM, Administrators and TrustedInstaller can change `powershell.exe` or its folders, reads the task back after registering it, and adds no rule unless all of that holds. `-Cleanup` removes every `JLSMOOTH` rule, then removes the task only if no rule is left (otherwise it keeps the task, sets it to run again in 60 s and exits 1); `-List` lists the rules. |
| `jlsmooth-guard.ps1` | Who may change a path (owners and access rules up to the drive root), which accounts Windows runs elevated at run level Limited, and the admin-only run folders. Dot-sourced by the three scripts above; does nothing on its own. |
| `jlsmooth-analyze.ps1` | T4. Turns one run folder into `analysis\summary.md`, `summary.csv` and `quality-scores.csv`. Runs on any Windows machine. |
| `JlSmooth.cs` | Shared code (C# 5, compiled by `Add-Type`): page model, finder and barcode reader, DDA capture, SendInput, statistics, SSIM-Y/PSNR-Y, PNG, CSV, analyzer. |
| `golden.json` | Hashes of the page's self-test frames. Both the HTML page and `JlSmooth.cs` are checked against it. |
| `test/` | Self-tests (below). |

## Self-tests

Node (any OS, Node 20+):

```
node --test personal/tools/smoothness/test/page.test.mjs
node personal/tools/smoothness/test/browser-check.mjs <chrome-or-edge-executable>
```

`page.test.mjs` runs the page script in Node and checks the frame words, the
PRNG, the Gray code, the tiles and the drawn frames against `golden.json`.
`browser-check.mjs` serves the page on 127.0.0.1, opens `?selftest=1` in a
headless browser and checks the hashes the browser drew.
`test/gen-golden.mjs` rewrites `golden.json` after a deliberate change to the
page.

Windows PowerShell 5.1:

```
powershell -NoProfile -ExecutionPolicy Bypass -File personal\tools\smoothness\test\run-tests.ps1 [-NoFirewall]
```

No screen or viewer needed. It checks `JlSmooth.cs` against `golden.json`,
finding and reading the page in made-up screen pictures (scaled, offset,
HiDPI, 1:1, brightness shift, noise), percentiles, PSNR-Y and SSIM-Y against
hand-computed values and a naive SSIM, the analyzer on a made-up run folder
with known answers, the outage script and the outage set the runner drives
with a fake firewall and (elevated, without `-NoFirewall`) with the real
firewall, that the outage set uses the runner's own app and session and
stops when the probe's ready file names others, which accounts Windows runs
elevated at run level Limited, integrity levels, that every script parses,
that the probe task is registered with run level Limited and that the probe
refuses `outage` without the runner. Elevated, it also makes an admin-only
copy of the tools under ProgramData (removed at the end) and checks the run
folders the elevated runner makes, that an elevated probe refuses arguments,
scripts or output folders others may change (exit 4), that the probe and
the runner refuse a `-Set` that is not one plain name and the probe a
named file outside this run before they make anything, and that the
elevated runner refuses scripts or a `-Root` others may change and an
outage without `-App`.

The `smoothness-tools` workflow runs all of the above, then copies the tools
into an admin-only folder as [Elevation](#elevation) describes and runs from
there: the probe's `selftest` through the runner (the GitHub runner's
account is the built-in Administrator with no filtered token, so the probe
runs elevated and both run folders must stay admin-only), the probe's
`selftest` under a new standard account, which has no admin rights and
Medium integrity, as a filtered token would give (its task must run at
Medium without the Administrators group, and the probe must log
`elevated=False`, read its arguments from the runner folder and write its
log as itself; a password logon has no screen, so only the part before the
screen is checked there; on this runner a password-logon task of a second
member of Administrators got its full token even at run level Limited), a
short `calib` against a local Edge
window (its log must have the integrity line), and `jlsmooth-analyze.ps1` on
that calibration run. The runner has no GPU:
its desktop updates only about 31 times a second, each update merging two
frames, so CI runs `calib` with `-MinFps 5 -MaxUncertainPct 100`; on the
viewer machine keep the defaults (55 fps, 1 %). `calib` takes 5 still shots
and passes the 1:1 picture check on the best one; shots the local browser
painted badly are only a warning.

Every `fps` capture logs the probe's own work per frame (copy, map and read;
p50 / p95 / max ms). The probe copies each new frame's barcode band and reads
it one frame later, so it never waits for its own copy; on the CI runner its
work is about 0.1-0.2 ms per frame (a read right after the copy waited about
16.7 ms there). If p95 nears one refresh (16.7 ms), the probe is too slow for
that screen; if p95 is small but frames still merge, the screen itself is slow.

## Use

On the viewer machine, from a new elevated PowerShell started with
`-NoProfile` (over ssh: always through `jlsmooth-run.ps1`, because an ssh
session has no screen), with the tools and the run root laid out as
[Elevation](#elevation) shows. The user must be
logged on at the screen (for `outage`: the console session, which the runner
checks; a session started over remote desktop can be moved there with
`tscon <session id> /dest:console`):

```
$t = 'C:\ProgramData\jlsmooth\bin'
& "$t\jlsmooth-run.ps1" -Mode selftest -Run r1 -ExpectWidth 1920 -ExpectHeight 1080 -ExpectHz 60
& "$t\jlsmooth-run.ps1" -Mode calib -Run r1
& "$t\jlsmooth-run.ps1" -Mode launch -Run r1 -App jerislink -Viewer C:\path\Jerislink.exe -HostIp <host> -Bitrate 20
& "$t\jlsmooth-run.ps1" -Mode find -Run r1 -App jerislink
& "$t\jlsmooth-run.ps1" -Mode latency -Run r1 -Set A1
& "$t\jlsmooth-run.ps1" -Mode fps -Run r1 -Set A1 -Content heavy
& "$t\jlsmooth-run.ps1" -Mode outage -Run r1 -App jerislink
& "$t\jlsmooth-run.ps1" -Mode quality -Run r1 -Set A1 -Content still
& "$t\jlsmooth-run.ps1" -Mode close -Run r1
& "$t\jlsmooth-analyze.ps1" -Run r1 -RttJerislink 3.1 -RttParsec 3.4
```

Set names: `A*` for this viewer, `B*` for the other app, `calib` for the
local calibration. `launch` / `find` / `close` take `-App jerislink`,
`-App parsec` (`-PeerId <id>`) or `-App local`. Exit codes: `0` ok, `1` a
check failed (the set is not valid; the log says why), `2` error, `4` the
probe refused to run elevated ([Elevation](#elevation)), and from
`jlsmooth-run.ps1` `3` when the task did not start or finish.

`outage` runs only through `jlsmooth-run.ps1`, elevated, with `-App
jerislink` or `-App parsec`. The runner binds the set to that app and to the
console session (an active session of the same user at the screen; it stops
otherwise). Once the probe is capturing it writes
`task\<time>-outage.ready`; that file only says the probe is ready, and when
the app or session in it differs from the runner's own, no rule is added.
Before it starts the probe, the runner resets `<A|B>-outage.csv` in
`<Run>-runner` to the header only, so several outage calls may share one
`-Run` (one file name per run and letter) without the probe reading a row
of an earlier call. The runner then blocks that app's running program in
that session for each duration, rewrites `<A|B>-outage.csv` in `<Run>-runner` after each outage
and writes `<Run>-runner\<time>-outage.end` (code, program, note) at the
end. The probe keeps a copy of the CSV in `<Run>`; the runner checks it has
the same bytes (exit at least 1 otherwise). The probe checks each outage 1 s after it
ends and stops the set at the first one that did not freeze the picture; the
runner runs no further outage once the probe has stopped, a block did not
happen or a rule was left. `-GapSeconds` must be at least 3.

Keys go only to the app's window: `latency`, `fps`, `outage` and
`quality` stop with an error when the window is not found, and before each
key the probe makes sure the window has the focus (a trial without it is
invalid and no key is sent). Windows drops keys sent to a window of a
process at a higher integrity level (UIPI), so before the first key the
probe logs `integrity: probe <level>, <app> window pid <n> <level>` and stops
when the window's level is higher: start the viewer at the probe's level or
lower (an elevated viewer with a probe that is not elevated cannot be
driven).

Every set starts with a content key. The page then starts a new mean of its
key lag, and the probe waits for a frame from after the key that shows the
wanted content and an empty mean. It sends the key again every 1.5 s and
stops with an error after 8 s, so a lost key cannot leave the keys of an
earlier set in the page lag of this one. Take the page and the probe from the
same commit: an older page never empties the mean, and the first set after a
`latency` set stops with that error.

## Elevation

The probe task has run level Limited. Windows then gives the probe the
user's filtered token, which is not elevated, as long as it makes one: with
UAC off (EnableLUA 0), or for the built-in Administrator (RID 500) unless
FilterAdministratorToken is 1, there is none and the probe runs elevated.
The probe's log says which (`elevated=` on its first line). The runner
guesses which before it makes the run folders; a wrong guess fails closed:
an elevated probe refuses a `<Run>` the user may modify (exit 4), and a
probe with a filtered token cannot write to an admin-only `<Run>`.

`-Run` must name one plain folder right under `-Root`: 1 to 64 letters,
digits, dots, dashes and underscores, starting with a letter or digit, not
ending in `-runner` (any case) or a dot, not a device name (`CON`, `NUL`,
`COM1`, ... also with an extension). Both scripts refuse any other name
before they make anything, so a run cannot leave `-Root` or land on the
runner folder of another run.

`-Set` must be one plain name by the same rule (it is part of the probe's
file names: no `\`, `/` or `..`, not a full path). The files the runner
names for the probe must be in this run: `-LogFile`, `-DoneFile` and
`-ReadyFile` in `<Run>` (the runner uses `<Run>\task`), `-EndFile` and
`-OutageFile` in `<Run>-runner`. Both scripts refuse a bad `-Set` before
they make anything; the probe refuses a named file outside this run the
same way (exit 2, or 4 elevated). Each file or folder the probe then makes,
writes or reads for the run is checked to be in `<Run>` (the runner's
files: `<Run>-runner`) just before it is used, so no name from a parameter
or an old file (an app name in `current.txt`, a PNG name in a quality CSV)
can take it to another folder under `-Root`.

An elevated process must not read, run or write anything that others could
change or swap. So, elevated:

- `jlsmooth-run.ps1` (every mode) stops before it makes anything unless only
  SYSTEM, Administrators and TrustedInstaller can change its scripts and
  `-Root`, with every folder above them (a folder up the path that others
  may delete or rename can be swapped); `-Root` must exist. It makes
  `<Run>-runner` and `<Run>` with owner Administrators. With a filtered
  probe the user gets Modify on `<Run>` and read on `<Run>-runner`; with an
  elevated probe `<Run>` stays admin-only and the probe's files (and
  `-Viewer`, `-Page`, `-Edge` when given) must be admin-only too.
  A new folder (also the one `Add-Type` compiles in, removed afterwards)
  is owned by Administrators and has its own protected permissions
  (Administrators and SYSTEM full control; nobody else may read it) from
  the moment it is made, so nothing from the folder above applies to it.
  The probe account gets only the rules above (Modify on `<Run>` when
  filtered, read on `<Run>-runner`); screenshots, logs and arguments are
  not readable by other users, also where `-Root` lets them read. A `-Root` with a
  permission that would let others change what is made in it (an
  inheritable rule, also one that does not apply to `-Root` itself) is
  refused the same way. CREATOR OWNER counts as others here, so a folder
  such as System32 or one under Program Files cannot be `-Root`.
  Before it makes a folder or changes a permission it checks what is there
  already, and stops with nothing changed for a junction, link, file or
  folder in place of a run folder that Administrators (or SYSTEM) do not
  own or that lacks the OWNER RIGHTS rule the tools set, a `<Run>-runner`
  others may change (or, with an elevated probe, a `<Run>` or
  `<Run>\task`), a filtered `<Run>` with any rule others could use beyond
  the probe's own Modify, a run or runner folder that anyone but admins and
  the probe account may read, or with anything in it they may read, or
  with a rule that would let them read what is made in it later (an
  inheritable rule, also one that does not apply to the folder itself;
  an older version gave Users read: use a new `-Run`; what Edge left in
  an old profile in `calib-edge` aside, which is never used again), and
  a junction or link inside a run folder whose permissions it would change
  (new rules spread into what the folder holds). An old run folder is searched for
  junctions and links, and for what others may read, only after its owner
  and rules passed, so nobody else can change it during the search.
- Junctions and links: every check walks from the path up to the drive
  root, `-Root` itself included, and follows none. A junction or link at
  `-Root` or in any folder above it stops the runner before it makes or
  changes anything; every owner or rule change and every new folder refuses
  one too. `<Run>-runner` is searched for junctions and links every time,
  also when it has the expected rules from an earlier run.
- Each file the runner writes (arguments file, outage CSV, end file) goes
  through a new tmp file with a name of its own, made only where nothing is
  there, then put in place; the file and the tmp file are checked on the way
  under `-Root` before the tmp file is made and again before it is put in
  place. What it reads from the probe (log, done file, ready file, the copy
  of the outage CSV) it reads through one handle: opened folder by folder
  below `-Root` without following a junction or link, checked to be a
  plain file with one name at the path asked for and within a size cap
  (log 16 MB, CSV 1 MB, ready file 64 KB, done file 1 KB), then read
  through that same handle, so a file swapped after the check is not
  read.
- The runner, the probe (and `jlsmooth-outage.ps1` run as a script) load
  modules only from `$PSHOME\Modules`, never from a folder on
  `PSModulePath` the user may change (`Documents\WindowsPowerShell\Modules`
  comes first there). Elevated, every Add-Type compile (the console-session
  helper, the handle reader, `JlSmooth.cs` in the probe) runs in `-Root`,
  not in `%TMP%`. Paths never come from environment variables the caller
  sets (`SystemRoot`, `ProgramFiles`, `USERNAME`, ...): the system folder,
  Program Files and the account name come from Windows. Not covered: a
  PowerShell profile (start the elevated shell with `-NoProfile`), modules
  an older session loaded already (start a new one), and environment
  variables the .NET runtime reads before the script starts.
- `jlsmooth.ps1` checks its own files and the arguments file before it reads
  the arguments. Before it writes it checks every output folder (only under
  an admin-only `-Root`), the files the runner named (log, done, ready, end
  file, outage CSV) and each file and folder an old run left in `<Run>`:
  none may be a junction or link, and none may be changeable by others; a
  file or folder owned by the user (an elevated admin's new files may be)
  passes only where an OWNER RIGHTS rule takes away the owner's right to
  change its permissions, as in the folders the tools make. Nobody but
  admins and the probe's own account may read an old `<Run>` or anything
  in it (old Edge profiles aside), an output folder or file there already,
  or what an output folder would pass on to a new file (an inheritable
  rule, also one that does not apply to the folder itself): a log right in
  a `-Root` that lets Users read is refused too. It exits 4 otherwise, having written nothing; use a
  new `-Run` (or a log folder only admins may read) then. Each file or
  folder below `-Root` is checked again, with every folder on the way, just
  before the probe reads, writes or makes it (`png\` and the PNGs in it,
  the map and CSV files, the runner's end file and outage CSV); a problem
  there stops it with exit 2. Each calibration starts Edge with a new
  profile folder, `<Run>\calib-edge\<time>-<hex>`; an old profile is never
  reused. Then it checks every program or page before it starts it (Edge,
  the page, the viewer, parsecd); otherwise it stops with exit 2, and its
  log (in a folder already checked) says `others can change what it would
  start`, names the program or page and lists what others can change.

A layout that passes (Administrators own it; Administrators and SYSTEM full
control, Users read; Users read lets a filtered probe read the scripts in
`bin`, and does not reach the run folders the runner makes in `runs`):

```
$base = 'C:\ProgramData\jlsmooth'
New-Item -ItemType Directory -Force -Path "$base\bin", "$base\runs" | Out-Null
icacls $base /inheritance:r /grant:r '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX'
Copy-Item <checkout>\personal\tools\smoothness\* "$base\bin" -Include *.ps1, *.cs, *.json, *.html
icacls $base /setowner '*S-1-5-32-544' /T /C
& "$base\bin\jlsmooth-run.ps1" -Mode selftest -Root "$base\runs" -Run r1
```

Where the probe runs elevated, copy the viewer under `$base` too (for
example `$base\viewer\<build>\`) and give that path as `-Viewer`. To undo:
remove `$base` (`Remove-Item -Recurse` from an elevated shell).

What the analyzer does not count:

- a latency trial with no target window, without focus (`focus lost; no key
  sent`), whose flip frame's barcode does not read, or whose key count did not
  go up by exactly one;
- skipped frame ids as dropped when a frame between the two readable ones did
  not read or merged more than one present (also when it read as a repeat,
  an older id or another page mode), or the newer one merged more than one
  present: those ids are uncertain;
- an outage set unless every planned outage (`durations` in the meta file) is
  in the file in order, with the planned length, both rules added and none
  left; a block that did not happen stays in the file and makes the set
  invalid.

Output, in `<Root>\<Run>\` (Root defaults to the folder above the scripts;
`jlsmooth-run.ps1` keeps its own files in `<Root>\<Run>-runner\`):

| File | Columns / content |
| --- | --- |
| `<set>-latency.csv` | one row per key press: QPC times, frame ids, loop ms, reason when invalid |
| `<set>-fps-<content>.csv` | one row per new desktop frame: QPC, accumulated frames, barcode fields |
| `<A\|B>-outage.csv`, `<A\|B>-outage-frames.csv` | one row per outage (block/unblock QPC, rules; the probe's copy of the CSV `jlsmooth-run.ps1` writes in `<Run>-runner`) and the frames around them (written by the probe) |
| `<set>-quality-<content>.csv`, `-nic.csv`, `png\` | shots with their frame id and PNG, NIC byte counters |
| `*.meta.txt` | key=value context next to each CSV (app, QPC frequency, screen, page map) |
| `map-<app>.txt`, `current.txt` | where the page sits in the screen for each app |
| `calib-edge\<time>-<hex>\` | the Edge profile of one `calib` run (a new one each time) |
| `task\<time>-<mode>.log`, `.done` (`outage`: also `.ready`) | log and exit code of each `jlsmooth-run.ps1` run (written by the probe) |
| `<Run>-runner\<time>-<mode>.json` (`outage`: also `.end`, `<A\|B>-outage.csv`) | parameters, end of the outage set and the outage CSV (written by `jlsmooth-run.ps1`; the probe may only read them) |
| `analysis\summary.md`, `summary.csv`, `quality-scores.csv` | analyzer output |

What each number means and how many samples make a set valid is in the
measurement method document that goes with these tools. The tools make no
changes outside the run folder except: the two firewall rules during an
outage, and the two scheduled tasks `JLSmoothProbe` (re-registered on each
use, never started on its own) and `JLSmoothCleanup` (re-registered before
each outage, runs once 60 s later), plus, from an elevated runner, owner
Administrators on the run folders and the user's entries on them. When done, run `jlsmooth-outage.ps1 -Cleanup` (removes the rules, and
`JLSmoothCleanup` once no rule is left; it says what is left) and
`Unregister-ScheduledTask -TaskName JLSmoothProbe -Confirm:$false`.
