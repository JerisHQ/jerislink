# Changelog

## Unreleased

Experimental Windows host (phases H1–H6, unsigned dev builds, not yet in releases; usage guide in `personal/windows-host/USAGE.md`) and matching Windows viewer support for A/V sync, `Ctrl+V` file paste, and ABR RTT reporting.

Windows host:

- **Screen capture and H.264 stream (H1, #81 / `a593b79`):** Initial `JerisLinkHost.exe` under `personal/windows-host/` with DXGI Desktop Duplication and GDI BitBlt fallback, CPU BGRA-to-NV12 conversion (BT.709 limited range, point-sampled down to `--max-size`, default `1920x1080`), Media Foundation software H.264 encoding (`CLSID_CMSH264EncoderMFT`, CBR, low latency, no B-frames, GOP = fps), paced MR02 UDP video to viewer port 38402, MRC1 control on TCP 38400 (H.264 only; HEVC requests fall back to H.264), MRM1 on UDP 38412 (keyframe request and ping), `--probe`, `JerisLinkHostTest`, and the `windows-host` CI workflow.
- **Keyboard, mouse, cursor shape, and `HOST_INFO` (H2, #82 / `10e4445`):** `SendInput` keyboard and pointer injection mapped to the captured monitor, 16 ms cursor-shape polling over MRM1 `0x31`, Task Manager (`Ctrl+Shift+Esc`) via MRC1 `0x60`, opt-in `HOST_INFO` (MRC1 `0x06`, sent behind `VIDEO_CONFIG` ACK when the viewer sets caps `0x08`), `POINTER_SYNC` (MRC1 `0x27`, 10 bytes, cap `0x20`) to order clicks behind UDP pointer moves and bind the input owner's MRM1 socket, single input-owner / held-key release / 5-second liveness-ping timeout rules, and matching viewer updates (Windows key pass-through, Task Manager overlay label, key hold-back until platform ACK).
- **Connection password and settings window (H3, #83 / `6385d2b`):** Mandatory connection password following the macOS host v0.4.0 auth design—with the known length-counting difference that Windows counts NFC-normalized Unicode code points for the 10-unit minimum while macOS counts grapheme clusters (PBKDF2-SHA256 600,000 iterations stored under machine-scope DPAPI in `HKLM\SOFTWARE\Jeris\JerisLinkHost\Secret\Key` restricted to Administrators and SYSTEM; 5/10/15-minute per-IP lockouts, 20th-failure persisted blacklist, and 20-failure/60 s host-wide 5-minute pause; whitelist/blacklist; manual takeover with `REPLACED`; 8-byte UDP session tags and 64-packet MRM1 anti-replay window; non-blocking UDP send gate), elevated `--connection-settings` UI, tailnet-only bind (`100.64.0.0/10`, registry `BindIP` / `ListenMode`), removal of `--dev-no-password` and `--allow`, and `JerisLinkHostAuthTest`.
- **System audio over Opus (H4, #84 / `3b6d74c`):** WASAPI shared-mode loopback capture of the default output device encoded as 48 kHz stereo Opus (128 kbit/s, 10 ms packets) and sent as session-tagged MRA1 v2 datagrams on viewer MRM1 `0x45` request (advertised via `VIDEO_CONFIG` ACK flag `0x80`), silent keepalive stream with automatic gap-fill silence (30 ms stall, 20 ms behind) and seamless timeline join, live default-device switching and no-device silence fallback, `--no-audio`, `--audio-probe N`, and test-only `--audio-probe-keepalive-fault FROM-TO`.
- **Dedicated GDI capture thread and `--gdi-captureblt` (#85 / `50ce7eb`):** Moves GDI BitBlt onto its own capture thread with a single-slot newest-wins handoff (`capture_dropped` counter), adds `--gdi-captureblt on|off` (default `on`), and adds `--video-bench N` to benchmark serial vs threaded video pipelines locally.
- **Dedicated DDA capture thread and `--capture-output` (#86 / `e05527a`):** Moves DXGI Desktop Duplication onto the capture thread with non-blocking `DO_NOT_WAIT` staging readback, adds `--capture-output N|\\.\DISPLAYn` (with `--capture dda` only) pinned on first open by adapter LUID, GDI device name, and single monitor target identity (device path and EDID IDs), adds exponential reopen backoff (100 ms to 1 s) and named DXGI error logging, and extends `--probe` (`probe.outputs`) and `--video-bench` to DDA.
- **MR02 capture timestamps and viewer A/V sync (#87 / `0ff7174`):** Opt-in MR02 video capture timestamps (viewer `VIDEO_CONFIG` caps `0x10` -> packet flag `0x08` + 8-byte QPC microsecond timestamp; `LastPresentTime` for DDA, BitBlt midpoint for GDI; 1,200-byte wire cap including session tag) and a Windows viewer A/V sync controller (`av_sync.hpp`, 2 s median window, ±15 ms deadband, 0–150 ms audio-only delay, `--av-sync on|off`, default `on`).
- **Clipboard text, file transfer, `Send to`, and viewer `Ctrl+V` (H5, #88 / `13d5b4f`):** Bidirectional plain-text clipboard (MRC1 `0x30`/`0x31`, UTF-8, 60 KiB cap, owned message-only clipboard window) and file transfer (MRC1 `0x50`–`0x5D`): viewer paste staged in `%LOCALAPPDATA%\JerisLinkHost\incoming` as `CF_HDROP`, viewer send staged in `Downloads\JerisLink\.jlstaging` and landed in `Downloads\JerisLink` (`name (2).ext` on clash, opened via verified unelevated desktop Explorer `ShellWindows`, with `REVEAL`), Explorer copy announce and on-demand SHA-256 pull (verified by volume/file ID/size, links skipped), Explorer `Send to` (`--install-send-to`, `--send-to`, `--send-to-too-many` over a verified per-user/per-session named pipe), unelevated `SelfContext` impersonation and `FILE_OPEN_REPARSE_POINT` no-follow file primitives, best-effort Mark of the Web (`Zone.Identifier`, `ZoneId=3`; logs `file.motw=failed` on failure while still landing the file), HMAC-signed staging ledger, `JerisLinkHostFileTest`, and Windows viewer `Ctrl+V` file-paste holdback when connected to a Windows host.
- **Network quality: NACK retransmit, ABR, and adaptive pacing (H6, #89 / `2ec2886`):** Advertises NACK (`0x20`) and ABR (`0x40`) in `VIDEO_CONFIG` ACK unless `--nack off` / `--abr off` (both default `on`) on the existing wire with no viewer change. Handles MRM1 `0x41` NACKs from a per-session MR02 cache (250 ms, 32 frames, 4 MiB max), resending packets byte for byte with MR02 flag `0x04` through a shared pacer (`SharedPacer`, rounding total bitrate up to whole Mbit/s, multiplying by 4, and clamping to 40–400 Mbit/s) within a 20% per-100 ms sliding-window repair budget accounted when repairs are queued and a capped repair queue (2,048 packets, 2 MiB, 250 ms dequeue expiry); cache misses, over-budget NACKs, and full-queue NACKs trigger an IDR, and blacklisted or pending-journal viewers are re-checked after pacing right before send (dropping waiting repairs for that session). Drives `jl::AbrController` via `AbrHost` from MRM1 `0x42` receiver reports (ceiling from `VIDEO_CONFIG` / `--bitrate`, floor `min(6 Mbit/s, ceiling)`, live `CODECAPI_AVEncCommonMeanBitRate` changes without IDR—or if refused, reopening the encoder at the new rate and requesting an IDR on the next frame—and a 170 kbit/s Opus reserve when audio is enabled); below 35 fps, reports without a viewer delay slope use a 4 s (3 s min history) `RttTrend` over echoed `rtt_ms` (`flat` ≤ 2 ms clears for climb, `rising` > 2 ms blocks climb and steps down on steep rise, `falling`/`unknown` stay unknown). Adds test-only `--test-drop-pct` (`(0, 50]`) and `--test-link-mbps` (`1..1000`), `mrm1.nack` / `nack.resend_refused` / `abr.change` / `encoder.rate` / `stats.net` logs, and H6 unit/loopback/MF live-rate tests in `JerisLinkHostTest`.
- **UAC prompts, lock screen, and sign-in screen from the service agent (H7b):** In the default follow mode, the SYSTEM agent's capture thread moves onto the input desktop (`OpenInputDesktop` with `GENERIC_ALL`, as in Microsoft's Desktop Duplication sample, since DDA's `DuplicateOutput` was refused with `E_ACCESSDENIED` on a real adapter with a narrower mask; no `DF_ALLOWOTHERACCOUNTHOOK`; + `SetThreadDesktop`) before it opens DDA or GDI and reopens on a new thread whenever the input desktop's name changes (as on DDA `ACCESS_LOST`); no frame goes out while it could not follow or the input desktop cannot be named, and a desktop handle that fails to close is kept and closed later. Each input-injecting thread moves onto the input desktop under the gate's lock before `SendInput`, opening it with only `DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_JOURNALPLAYBACK`. After any desktop change, input is refused (dropped, never replayed) until the viewer reports that it presented a frame the host captured and sent on the new desktop visit, on the current control connection (a lock and an unlock are each a new visit, even on the same desktop name; new MRC1 `0x28` `FRAME_SHOWN`; viewer caps `0x20`, host caps `0x40`; `LockGate::followInput`), so keys meant for one screen never land on the next; a viewer without `FRAME_SHOWN` gets input only on the user's own unlocked desktop, 1 s after it is back. The connection password, the input-owner rule, and user-token file actions are unchanged. Clipboard text both ways (including the first read on a new clipboard connection), file-paste landing on the clipboard, Explorer copy announces, `Send to` starts, and folder opening for sends and `REVEAL` pause while the session is locked or another desktop has the input, in both modes; the last check and the write, send or Explorer start are one step under the gate's lock, and a clipboard write or Explorer start the desktop moved under is undone; a clipboard write is undone in its own `OpenClipboard`, before `CloseClipboard`, so no program sees it: the clipboard is emptied again and everything it held, every format, put back from a backup taken in that same open before anything was emptied (the write's sequence number and the text it replaced are read in that open too, and a text write sets `CF_LOCALE`, `CF_TEXT` and `CF_OEMTEXT` itself so `CloseClipboard` adds none and leaves that number as it is); a write whose backup cannot copy every format the clipboard holds (owner-drawn, private or GDI-object formats, data its program fails to render, over 256 MiB in all with bitmaps (each copied as the same bitmap and checked byte for byte: its bits a pixel, dimension and pixels; a DIB section, whose full format such as a V5 header's colour data cannot be read back, or any bitmap that cannot be copied that way is refused), metafiles and palettes counted, or one of those whose size cannot be told) is refused and the clipboard left as it is, and the connection and the desktop are checked again after the backup, which can wait on a program that renders late; ending an Explorer started for a folder is best effort (a request it already handed to the running Explorer cannot be undone); Explorer copy announces and `Send to` starts go message by message under the gate (held before any byte, they wait; stopped between two whole messages, they are aborted with `CANCEL`; a message cut part way resets the file connection), and bytes already handed to the socket cannot be taken back; video frames, what the encoder still held from the visit before and NACK repairs go only while their desktop visit is the current one (each packet checked under the gate's lock right before the socket write, after the pacing wait, with the input desktop named again there; an old visit's frames and repairs, or any packet while the input desktop cannot be named, are dropped and the next frame is an IDR), and a frame counts as sent for `FRAME_SHOWN` only once the socket took every one of its packets, in its own send or a repair (a packet a `--test-*` link drops never counts); new file pastes and sends from the viewer are refused then. Registry `SecureDesktop` = `pause` (or any unknown or unreadable value) keeps the H7a gate. New logs: `agent.desktop_gate on mode=<follow|pause>`, `desktop.gate mode=follow … input=<on|await_frame|user_only|settle|dropped> clipboard=<on|paused>`, `desktop.follow thread=<capture|input> … ok=<1|0>`, `desktop.follow leave … restore=<ok|fail> close=<ok|kept>`, `desktop.input proof=<sent|shown>`, `desktop.visit`, `stream.dropped_old_visit`, `nack.resend_dropped reason=old_visit`, `stats.net … resend_old_visit=`, `clipboard.rx_paused`, `clipboard.rx_undone`, `clipboard.rx_refused`, `file.paste_clipboard=<paused|undone|refused>`, `file.open_folder=undone`, `file.announce=<held|aborted>`, `file.push=<held|aborted>`, `file.offer=refused reason=not_user_desktop`. On those screens the digit row, the punctuation keys, the numpad operators, and the numpad digits and decimal point without Shift are typed as the character a US keyboard has on that key with the host's Shift state (`SendInput` `KEYEVENTF_UNICODE`) unless Ctrl, Alt or Win is down, so the secure desktop's own keyboard layout or input method cannot change them; letters, Space, the other keys and shortcuts still go as VKs, and a key keeps the way its first down went until its up, so every VK down gets a VK up. With a viewer keyboard layout other than US those keys type the US character there, and AltGr or dead-key characters cannot be typed on those screens. Not yet: `Ctrl+Alt+Del`/`Win+L` from the viewer, a viewer-side secure-desktop indicator, cursor shape on those screens.
- **Display kept on while a viewer streams (H7b, `--keep-display on|off`, default `on`):** The video loop's thread holds `SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED)` from the moment a viewer session holds the stream (a takeover keeps it) and clears it (`ES_CONTINUOUS`) once no session is left or the host stops, so Windows does not turn the display off for idle time under a remote viewer (desktop duplication may be refused with `E_ACCESSDENIED` while it is off). `--keep-display off` never asks. A refused request is logged once per session and the stream goes on. New logs: `display.keep held|released reason=<session|no_session|host_stop>`, `display.keep FAIL request=<hold|release> err=<n>`, and `keep_display=<on|off>` on the `listening` line. The decision (`keep_display.hpp`) and the real call on a thread are tested in `JerisLinkHostTest`; the `windows-host` workflow checks that the option parses and that bad values exit `64`.

Windows viewer:

- **Fresh RTT reporting and ABR keep-alive pings (#90 / `ea3dfcf`):** Adds `jl::PingRtt` (`abr.hpp`) so MRM1 `0x42` receiver reports carry `0` before the first ping echo or once the newest echo is older than 2.5 s (stale), and otherwise the 1/8-EWMA ping RTT rounded to at least `1` ms (clamped to `65535` ms; sub-0.5 ms links no longer report as `0`/unknown, while `VideoReceiver::setRttMs` keeps the last smoothed RTT for NACK hold). Updates `udpPlan()` (`udp_plan.hpp`) to send 1 s MRM1 `0x43` keep-alive pings whenever ABR reports are enabled, even when the host runs with `--nack off`. Logs `rtt_report_ms` and `rtt_report_stale` in `stats.5s` (`rtt_report_stale` in the session summary), with unit and slow-host recovery tests in `JerislinkReceiverTest` and plan tests in `control_reconnect_test.cpp`.
- **Waiting card until the first picture:** Instead of a plain black window titled `JerisLink — Connecting...`, the viewer shows a card in the middle of the window, and the same text in the title, until the first frame is presented: `Can't reach <host>` with what to check (at once when the start-up control exchange failed, or after 5 s without a control connection), `Connecting to <host>…`, or `Connected. Waiting for the picture…`. The window and the card are up before the start-up control exchange, whose up to three attempts run on a worker thread so the window keeps painting. It is a layered, click-through popup owned by the viewer (`wait_status.hpp`, tested in `JerislinkControlReconnectTest`), goes for good with the first frame, and logs `viewer.wait_status=<none|connecting|waiting_picture|unreachable>`.
- **`FRAME_SHOWN` for the H7b Windows host (viewer caps `0x20`):** Against a host that reads `FRAME_SHOWN` (host caps `0x40`), the viewer tells the newest frame that is on screen: with the GPU presenter once the DXGI frame statistics (`GetFrameStatistics`) name the present that showed it, with the CPU presenter once its `BitBlt` to the window succeeded. Each frame carries the UDP session its first packet was checked against (the session key that verified it, returned by the tag check itself, never read afterwards) from the receiver through the decoder to the present, and each control connection is bound, as it goes live, to the session its AUTH published (or, with no connection password, a new session published then); only a frame of the live connection's session is told: after a reconnect nothing shown before counts, even a frame whose packet was checked just before the reconnect completed and handed to the receiver just after, even when the new host process (which numbers its frames from 1 again) sent a frame with the same id, so input onto a lock or sign-in screen waits for a picture of the new stream. An automatic reconnect sends `VIDEO_CONFIG` again to such a host, so its new session knows the viewer tells frames. The confirmation timer runs only while the viewer window is in front (a covered window's presents are not named). Once a window had one flip model present (marked as soon as `Present` returns success, before the device-removed check that may throw), a stalled confirmation or a GPU failure ends the session (`gpu.fallback=none ... action=end_session`) instead of moving that window to the CPU presenter, which would leave the last picture frozen there.
  - **Known limit:** where DXGI frame statistics never name a present (some remote or virtual displays), an H.264 session with such a host ends about 3 s after the viewer, in front, starts presenting (`present.confirm=stalled ... recovery=end_session`); with HEVC the session stays, but input the host holds until a frame is told stays refused (`recovery=none codec=hevc`). Workaround: start the viewer with `--video-backend cpu --codec h264` (the CPU presenter does not use frame statistics).
  - **Known limit:** with no connection password, UDP datagrams carry no tag, so a datagram from the old host process that arrives after the new connection's session was published cannot be told apart from the new process's; a frame with the same id could then be told early. Such a host also starts a new UDP session on each control reconnect, so the A/V sync measures again. Set a connection password to close this.
- **CPU presenter keeps thin strokes when it draws the picture smaller:** Without a D3D11 video device the viewer draws with GDI `StretchDIBits`, which used nearest pixel (`COLORONCOLOR`) at every size. Drawn smaller than it is (a 1920x1080 picture in a 1793x1009 rectangle skips one picture column in about 14), whole columns and rows were never shown, and a 1-pixel stroke on one of them was gone: in a revealed password field the upright of a `+` vanished and the `+` read as `-` (its bar still as wide as a `+`'s, 6 pixels against a `-`'s 4). That is the likely source of a hand test's `-` for `Shift+=` on a sign-in screen drawn this way, first put down to that screen's input method. Drawn smaller, the presenter now averages the picture pixels each window pixel covers (an exact area average with integer weights, `jl::AreaScaler` in the new `picture_scale.hpp`, SSE2 where the CPU has it; a 1-pixel stroke keeps at least half its strength divided by the scale factor, 0.47 at 1920 to 1793). The scale runs on the video thread, once per decoded frame and again when the window size changes, and `WM_PAINT` copies the scaled picture 1:1 (`COLORONCOLOR`), so the UI thread and the frame lock never wait for a scale: `StretchDIBits` `HALFTONE` inside `WM_PAINT`, as first made for this, held the UI thread and the frame lock for 26.7 ms for one 1920x1080 to 1793x1008 scale on a lab machine, over a 60 fps frame. Until the video thread has scaled for a new window size, that paint is nearest pixel. At its own size or larger the presenter keeps `COLORONCOLOR`. New `--cpu-scale area|halftone|nearest` (default `area`; `halftone` is `StretchDIBits` `HALFTONE` in `WM_PAINT`, `nearest` the `COLORONCOLOR` of before). New logs: `present.cpu_scale=<mode>` (`simd=<sse2|none>` in area mode), `present.scale=area picture=WxH drawn=WxH scale_ms= thread=video`, `present.scale=<halftone|nearest> picture=WxH drawn=WxH stretch_ms= thread=paint` (`until=rescaled` while area mode waits for the video thread), each when the draw or a size changes; `stats.5s` adds `cpu_painted_fps=`, `cpu_paint_ms_max=` and `cpu_scale_ms_max=`, and the SUMMARY `cpu_scale=`, `cpu_painted_frames=`, `cpu_paint_ms_max=` and `cpu_scale_ms_max=`. `jl::pictureScale` (`picture_fit.hpp`) is tested in the new `JerislinkPictureFitTest`, with a model of both modes on one row (nearest skips 127 of 1920 columns; averaging keeps at least 0.47 of any 1-pixel stroke); the area scaler in the new `JerislinkPictureScaleTest` (weights, accuracy against an exact area average, SSE2 and scalar give the same bytes, every 1-pixel stroke and a lab `+` kept); and CI runs the new `JerislinkCpuScaleBench`: the real viewer in each `--cpu-scale` mode against a loopback fake host sending real H.264 1920x1080 at 60 fps, printing painted fps, input latency, paint and scale times, and checking that every 1-pixel `+` keeps its upright in area and halftone modes.

## v0.4.1

The Microsoft Store (MSIX) viewer gets "Send to JerisLink" in the Explorer right-click menu (GitHub #70, Gitea #65).

Windows viewer, Microsoft Store (MSIX) build:

- Right-click files or folders in Explorer and pick "Send to JerisLink" (Windows 11: in the first menu, no Show more options). They go to `~/Downloads/JerisLink` on the Mac by default, the same as dragging them onto the viewer; when access to Downloads is refused, the Mac uses `~/JerisLink Received` instead. Tested on Windows 11. The package needs Windows 10 1809 or later, but the menu has not been tested on Windows 10 yet. If the viewer is installed but the right-click entry does not appear, drag files onto the viewer instead.
- The command is an `IExplorerCommand` shell extension (`JerisLinkSendTo.dll`, served by the package's COM surrogate). It only starts `Jerislink.exe --send-to <paths>` and returns, so Explorer never waits on a transfer; the viewer sends through its existing named pipe and dialogs.
- A selection too long for one command line shows the "too many items" dialog. The entry is hidden for a selection that is not all on disk, and an item without a file system path makes the run refuse the whole request.
- Each menu entry hands off only to its own build: the Store entry to the Store viewer, the installer's Send to > JerisLink entry (unchanged) to the installer viewer. That viewer must already be connected to the Mac; otherwise it says JerisLink is not connected and nothing is sent.
- The Files panel hint for the Store build points at the right-click command.

CI (GitHub `msix` and `windows` workflows):

- The package build checks the DLL's CRT imports, exports and its hash inside the package, then installs the package and activates the command through the COM surrogate. A new shell extension test (COM factory, title, icon, state, and Invoke starting the exe with the exact paths) runs in the `windows` workflow.

Docs:

- `README-Windows.txt`, `INSTALL-SIDELOAD.txt`, `PRIVACY.md` and the Mac host deploy README no longer say the Store version has no Send to entry.

Packaging:

- Version 0.4.1 everywhere: `VERSION`, the macOS bundle versions, and MSIX `0.4.1.0` (GitHub `msix` workflow).

## v0.4.0

Connection password: the Mac host can require a password before a viewer connects, and video, audio and input over UDP are bound to the logged-in session.

Connection password (PR-A host core, PR-B viewer, PR-C UDP + host UI):

- New AUTH handshake on every TCP channel (control, clipboard, file, ping): the host sends a challenge, the viewer answers with an HMAC of a PBKDF2-SHA256 key (600000 iterations), and the host proves it knows the key too. The password itself is never sent, stored or logged.
- The Mac keeps the derived key in the Keychain (`org.jeris.jerislink.connpw`, this device only).
- Limits per IP: 5 wrong tries wait 5 min, 10 wait 10 min, 15 wait 15 min, 20 put the IP on the blacklist. 20 failures within 60 s host-wide make every IP wait 5 min.
- With a password set, every UDP datagram (mouse, video, audio) carries an 8-byte session tag; untagged or wrong-tag packets are dropped. Video and audio go only to the IP of the logged-in control session.
- Host app: new connection settings (連線設定) to set, change or clear the password and edit the whitelist and blacklist (`allowedIPs` / `blockedIPs`), with a yellow warning while no password is set. Also `JerisLinkHost --connection-settings`.
- Windows viewer: password field with Show and "Remember password on this PC" (off by default; the key is sealed with DPAPI for the current user). Wrong password, lockout countdown, blocked and "host too old" show as one error line on the launch screen, no dialog.
- Takeover (password mode): a manual Connect from a second viewer takes over the session. The old viewer's control connection gets "replaced" (or is reset if a reply to it was only partly sent) and its remaining file-transfer steps stop; a file move that already passed its check can still finish. An automatic reconnect gets in only when no other control session is open.
- No password set (transition mode): the host still checks the whitelist and the blacklist, and 0.3.x viewers keep working when their IP passes. The viewer shows "No connection password set on this Mac". On first start, an old `listen.plist` with `clientIP` and no `allowedIPs` gets `allowedIPs = [clientIP]` and keeps `clientIP`; the old file is kept as `listen.plist.pre-0.4`. The whitelist follows `clientIP` until a whitelist is saved in the host app.

Mac host:

- The host stops capture, encoding and sending when no valid UDP packet has come from the viewer for 15 s (60 s for a session that has not sent a keep-alive yet), and resumes with a keyframe when it comes back. The control connection uses TCP keepalive to drop a dead peer in about 25 s.

Security fixes from the v0.3.0 review:

- Files sent to Windows are delivered only with the Internet zone mark (Mark of the Web) in place, and the final file stays held until delivery is done.
- File manifest size overflow fixed; Force Quit relay hardened.

Microsoft Store publishing (GitHub `msstore-publish` workflow, started by a published GitHub release or by hand):

- `msstore-publish` uploads the package file with CLI v0.4.4. Before the upload it stops if Partner Center already has a pending submission; a draft opened between that check and the upload could still be deleted by the CLI. `--noCommit` keeps the new submission as a draft for a manual Submit in Partner Center. Afterwards the Store CLI credential and token caches are removed.

Packaging:

- Version 0.4.0 everywhere: `VERSION`, the macOS bundle versions, and MSIX `0.4.0.0` (GitHub `msix` workflow).

## v0.3.0

Remote audio, file transfer between Windows and the Mac, keyboard layout presets, and a new viewer launch screen.

Audio:

- The Mac host sends system audio to the Windows viewer, encoded with Opus, with drift control and audio-aware ABR (PR-A1, A2).
- Output device changes on Windows are handled without a restart; the viewer has a volume slider.

File transfer (Windows <-> Mac, inside the existing tailnet connection):

- Copy files in Windows and paste them in Finder; copy in Finder and paste in Explorer (F2, F3).
- Files panel with drag-and-drop to send from Windows to the Mac (F4).
- "Send to JerisLink" in Explorer (F5a) and in the Finder (F5b). Files sent to Windows land in `Downloads\JerisLink` and get the Internet zone mark (Zone.Identifier).
- Cmd+V of files is refused while a transfer is running, with a busy notice.
- "Send to JerisLink" in the Finder now reaches the viewer after a second viewer window replaced the first session; before, it said JerisLink was not open.
- The Microsoft Store (MSIX) version has no "Send to" entry in Explorer. Drag files onto the viewer window or its Files panel instead.
- New file session handshake (FILE_HELLO) with path safety checks.

Windows viewer:

- Launch screen and in-session overlay replace the menu bar; dark settings and volume dialogs.
- Overlay "Force Quit" opens the Mac's Force Quit Applications window (Cmd+Option+Esc).
- Settings no longer has address fields. The Mac address is typed on the launch screen, this PC's address is always chosen automatically, and both are shown read-only in Connection info.
- Keyboard: Mac and Windows layout presets, Ctrl+X/S/F and Ctrl+Y mapping; key translation moved to `keymap.hpp` with golden tests.
- Per-phase `loop.slow_iter` timing at 16 ms (PR-G5).
- H.264 on capped displays: the encoded size is acknowledged correctly.

Packaging:

- MSIX sideload test packages (GitHub `msix` workflow) are signed with a fixed test certificate when it is configured, otherwise with a throwaway one.
- Version 0.3.0 everywhere: `VERSION`, the macOS bundle versions, MSIX `0.3.0.0` (GitHub `msix` workflow), and the build id `0.3.0 · <sha>`.

## v0.2.0

Smoother streaming, a Microsoft Store package, and one signed macOS host app.

Streaming and input:

- Lost video packets are retransmitted (NACK), and the bitrate follows the viewer's receiver reports (ABR).
- Windows viewer: video decode and present run on their own thread, a ready frame is presented before the next decoded one, busy frames wait instead of being dropped, and input waits and modal loops no longer stall the stream.
- Every mouse button down gets its matching up; click flags follow the held modifiers.
- macOS host: display changes are followed by callback (no more 24 h restart), no main-thread hop per clipboard poll or key, and a stricter Input Helper session lifecycle.

Windows:

- MSIX package for the Microsoft Store, built by the GitHub `msix` workflow on pull requests, pushes and manual runs (package version is `VERSION` + `.0`).
- Viewer logs are written in the background with 10 MB caps. The first-frame BMP and the per-click log are written only with `JERISLINK_DEBUG=1`.
- New v2.0 JerisLink icon on macOS and Windows.
- Privacy policy in `PRIVACY.md`.

macOS host: one app, and Developer ID signing.

- The host ships as one `JerisLink.app`. The Input Helper is bundled inside it (`Contents/Helpers/JerisLink Input Helper.app`) and still runs as its own process with its own bundle identifier, so a crash in one does not stop the other.
- Autostart and restart now use `SMAppService` agents registered by the app itself (`--register`, `--unregister`, `--status`). The hand-installed LaunchAgents and the zsh watchdogs are removed; `JerisLinkHost --service video` replaces the video watchdog and still reads `network.conf` and `video-settings.plist`.
- Opening `JerisLink.app` registers the agents, asks for Screen Recording and shows their status. The Input Helper asks for Accessibility when it starts.
- Ports, the Windows viewer and the wire protocol are unchanged.
- Hardened runtime on both executables. `build-apps.sh` signs with Developer ID (`JERISLINK_DEVELOPER_ID`), the local identity, or ad-hoc (`JERISLINK_ALLOW_ADHOC=1`). New `notarize.sh` and `verify-bundle.sh`.
- Release workflow: the macOS job signs, notarizes and staples when the signing secrets are set, and builds the unsigned zip otherwise. The macOS CI workflow builds and verifies the bundle.
- `install-production.sh` migrates a Mac from the old two-app layout; `network.conf` and `video-settings.plist` are kept. Screen Recording and Accessibility must be approved again once after migration.
- Requires macOS 14 or later.

## v0.1.0

First public release.

- Release workflow (`.github/workflows/release.yml`): on a `v*` tag, builds the Windows viewer, the Inno Setup installer and the unsigned macOS host apps on GitHub-hosted runners, and creates a draft GitHub release.
- The version now lives in one place, the `VERSION` file. Windows file metadata (ProductName "JerisLink", ProductVersion), the app manifests, the installer and the macOS bundle version are generated from it.
- Code signing policy: SignPath attribution wording and privacy statement.

## First public source release

- First public source release of JerisLink (macOS host, Windows viewer) and JerisLink Support.
- No built-in network addresses: the host address is set with `--source-ip` / `JERISLINK_SOURCE_IP`, and the macOS watchdog reads `network.conf`.
- Go module path is now `github.com/JerisHQ/jerislink/support`.
- Licensed under Apache-2.0.

Earlier development history (v0.0.4 to v0.0.9.5) is summarised in `personal/docs/RELEASES.md`.
