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
| `jlsmooth.ps1` | T2. Probe for the viewer machine (Windows PowerShell 5.1). DXGI Desktop Duplication + SendInput. Modes: `selftest`, `calib`, `launch`, `find`, `shot`, `click`, `latency`, `fps`, `outage`, `quality`, `close`. See the comment at the top of the file. |
| `jlsmooth-run.ps1` | Runs `jlsmooth.ps1` in the interactive session through a scheduled task (`JLSmoothProbe`, run level Limited: the task never asks for elevation; see [Use](#use) for the accounts Windows still runs elevated), for use over ssh. Gives the current user Modify on the run folder so the probe can write there, and stops if the run folder or its `task` folder is a junction or link. For `-Mode outage` it must itself be elevated: it does the firewall work (through `jlsmooth-outage.ps1`) while the probe watches the picture. Before that it stops unless only SYSTEM, Administrators and TrustedInstaller can change or swap its scripts and `-Root` (with every folder above them, so no folder up the path that others may delete or rename). Same parameters, plus `-TaskTimeoutMin`. |
| `jlsmooth-outage.ps1` | T3. Cuts one app's UDP for N seconds with two Windows Firewall rules (group `JLSMOOTH`) through the COM API, removes them in `finally`, and arms a SYSTEM task (`JLSmoothCleanup`) that removes every `JLSMOOTH` rule 60 s later in case of a crash. That task runs only the signed `powershell.exe` from System32 with a fixed inline command (no file from this folder); the script checks the signature and that only SYSTEM, Administrators and TrustedInstaller can change `powershell.exe` or its folders, reads the task back after registering it, and adds no rule unless all of that holds. `-Cleanup` removes every `JLSMOOTH` rule, then removes the task only if no rule is left (otherwise it keeps the task, sets it to run again in 60 s and exits 1); `-List` lists the rules. |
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
firewall, that every script parses, that the probe task is registered
with run level Limited and that the probe refuses `outage` without the runner.

The `smoothness-tools` workflow runs all of the above, plus the probe's
`selftest` (checking that the task has run level Limited, that the probe
ran without elevation where Windows gives the account a filtered token, and
that the run folder grants the user Modify; the GitHub runner's account is
the built-in Administrator with no filtered token, so there only the run
level is checked) and a short `calib` against a local Edge window on the CI runner,
and `jlsmooth-analyze.ps1` on that calibration run. The runner has no GPU:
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

On the viewer machine, from an elevated shell (over ssh: always through
`jlsmooth-run.ps1`, because an ssh session has no screen). The probe itself
runs at run level Limited; only `jlsmooth-run.ps1` (`outage`: the firewall
rules) and the SYSTEM cleanup task ask for elevation. Run level Limited gives
the probe the user's filtered token, which is not elevated, as long as
Windows makes one: with UAC off, or for the built-in Administrator (RID 500)
unless FilterAdministratorToken is 1, there is no filtered token and the
probe runs elevated too. The probe's log says which (`elevated=` on its
first line):

```
$t = 'C:\path\to\smoothness'
& "$t\jlsmooth-run.ps1" -Mode selftest -Run r1 -ExpectWidth 1920 -ExpectHeight 1080 -ExpectHz 60
& "$t\jlsmooth-run.ps1" -Mode calib -Run r1
& "$t\jlsmooth-run.ps1" -Mode launch -Run r1 -App jerislink -Viewer C:\path\Jerislink.exe -HostIp <host> -Bitrate 20
& "$t\jlsmooth-run.ps1" -Mode find -Run r1 -App jerislink
& "$t\jlsmooth-run.ps1" -Mode latency -Run r1 -Set A1
& "$t\jlsmooth-run.ps1" -Mode fps -Run r1 -Set A1 -Content heavy
& "$t\jlsmooth-run.ps1" -Mode outage -Run r1
& "$t\jlsmooth-run.ps1" -Mode quality -Run r1 -Set A1 -Content still
& "$t\jlsmooth-run.ps1" -Mode close -Run r1
& "$t\jlsmooth-analyze.ps1" -Run r1 -RttJerislink 3.1 -RttParsec 3.4
```

Set names: `A*` for this viewer, `B*` for the other app, `calib` for the
local calibration. `launch` / `find` / `close` take `-App jerislink`,
`-App parsec` (`-PeerId <id>`) or `-App local`. Exit codes: `0` ok, `1` a
check failed (the set is not valid; the log says why), `2` error, and from
`jlsmooth-run.ps1` `3` when the task did not start or finish.

`outage` runs only through `jlsmooth-run.ps1`: once the probe is capturing it
writes `task\<time>-outage.ready` (app and session); the runner then blocks
that app's running program in that session for each duration, rewrites
`<A|B>-outage.csv` after each outage and writes `task\<time>-outage.end`
(code, program, note) at the end. The probe checks each outage 1 s after it
ends and stops the set at the first one that did not freeze the picture; the
runner runs no further outage once the probe has stopped, a block did not
happen or a rule was left. `-GapSeconds` must be at least 3.

Keys go only to the app's window: `latency`, `fps`, `outage` and
`quality` stop with an error when the window is not found, and before each
key the probe makes sure the window has the focus (a trial without it is
invalid and no key is sent).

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

Output, in `<Root>\<Run>\` (Root defaults to the folder above the scripts):

| File | Columns / content |
| --- | --- |
| `<set>-latency.csv` | one row per key press: QPC times, frame ids, loop ms, reason when invalid |
| `<set>-fps-<content>.csv` | one row per new desktop frame: QPC, accumulated frames, barcode fields |
| `<A\|B>-outage.csv`, `<A\|B>-outage-frames.csv` | one row per outage (block/unblock QPC, rules; written by `jlsmooth-run.ps1`) and the frames around them (written by the probe) |
| `<set>-quality-<content>.csv`, `-nic.csv`, `png\` | shots with their frame id and PNG, NIC byte counters |
| `*.meta.txt` | key=value context next to each CSV (app, QPC frequency, screen, page map) |
| `map-<app>.txt`, `current.txt` | where the page sits in the screen for each app |
| `task\<time>-<mode>.json`, `.log`, `.done` (`outage`: also `.ready`, `.end`) | parameters, log and exit code of each `jlsmooth-run.ps1` run |
| `analysis\summary.md`, `summary.csv`, `quality-scores.csv` | analyzer output |

What each number means and how many samples make a set valid is in the
measurement method document that goes with these tools. The tools make no
changes outside the run folder except: the two firewall rules during an
outage, and the two scheduled tasks `JLSmoothProbe` (re-registered on each
use, never started on its own) and `JLSmoothCleanup` (re-registered before
each outage, runs once 60 s later), plus the user's Modify entry on the run
folder. When done, run `jlsmooth-outage.ps1 -Cleanup` (removes the rules, and
`JLSmoothCleanup` once no rule is left; it says what is left) and
`Unregister-ScheduledTask -TaskName JLSmoothProbe -Confirm:$false`.
