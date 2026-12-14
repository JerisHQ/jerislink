# JerisLink Windows host (H1 to H8, dev only)

Phase H1 of the Windows host design (2026-11-27): capture the screen, encode
H.264 with the Media Foundation software encoder and send it as MR02 to one
viewer, so the existing JerisLink viewer shows the picture.

Phase H2: keyboard and mouse from the viewer (SendInput), the remote cursor
shape, Task Manager from the overlay button, and a HOST_INFO frame that
tells the viewer it is talking to Windows.

Phase H3: the connection password, as the macOS host v0.4.0 (PR-C) does it
(lockout, blacklist, whitelist, takeover, UDP tags), the settings in the
registry with the key under DPAPI, and a connection settings window. There
is no mode without a password any more.

Phase H4: the sound. What Windows plays goes to the viewer as Opus, the
way the macOS host sends it, and keeps going when the output device
changes or there is none (see Sound below).

Phase H5: the clipboard (text both ways) and files: a paste or a send from
the viewer, a copy in Explorer pasted on the viewer PC, and Explorer's Send
to (see Clipboard and files below).

Phase H6: network quality, as the macOS host does it and on the same wire:
lost video packets the viewer asks for again (MRM1 0x41) are resent from
a short cache, and the viewer's receiver reports (MRM1 0x42) move the
bitrate up and down (ABR), with the pacing following it (see Network
quality below). Nothing changes in the viewer.

Not in H1 to H6: secure desktop (UAC prompts, lock screen, sign-in screen;
H7b adds them to the service agent, see USAGE.md section 2a),
HEVC, hardware encoders. The service (H7a) and the unsigned installer
(H8, `installer/`) are described in USAGE.md. The viewer's requests for
those are refused or ignored the way an older macOS host would.

## Running (H4)

```
JerisLinkHost.exe --connection-settings
JerisLinkHost.exe [--bind <this PC's tailnet IPv4>]
                  [--fps 30] [--bitrate 25] [--max-size 1920x1080]
                  [--capture auto|dda|gdi] [--capture-output N|\\.\DISPLAYn]
                  [--gdi-captureblt on|off]
                  [--log host.log] [--seconds N] [--snapshot frame.bmp]
                  [--no-audio] [--nack on|off] [--abr on|off]
                  [--keep-display on|off]
                  [--test-drop-pct P] [--test-link-mbps M]
JerisLinkHost.exe --probe [--capture auto|dda|gdi] [--capture-output ...]
                  [--snapshot frame.bmp]
JerisLinkHost.exe --video-bench N [--capture auto|dda|gdi]
                  [--capture-output ...] [--gdi-captureblt on|off]
                  [--fps 30] [--bitrate 25] [--max-size 1920x1080]
JerisLinkHost.exe --audio-probe N [--audio-probe-keepalive-fault FROM-TO]
                  [--log probe.log]
```

- Both the host and the settings window run elevated: the key is readable
  by SYSTEM and Administrators only (design D8). The host exits 77 when it
  is not elevated; `--connection-settings` asks UAC once and restarts
  itself elevated.
- No password, no network (D9): with no password set the host does not
  listen and exits 78. `--dev-no-password` and `--allow` were removed
  (exit 64). Builds are unsigned (D14).
- Where it listens (D11): `--bind`, else the registry's `BindIP`, else this
  PC's lowest tailnet IPv4 (100.64.0.0/10). Never `0.0.0.0` or another
  interface: a `--bind` outside the tailnet range exits 64. With no tailnet
  address up yet the host logs it once and waits (checks every 2 s).
  `ListenMode` `loopback` (registry only) listens on 127.0.0.1, for tests.
  `BindIP` and `ListenMode` have no field in the window and apply on the
  next start.
- `--probe` captures one frame, encodes ten and exits: a quick check that
  capture and the encoder work on this machine. It needs no password.
- `--capture-output N|\\.\DISPLAYn` (2026-11-29, with `--capture dda`
  only, else exit 64) names the output Desktop Duplication captures: an
  index into DXGI's outputs (0 to 63; every adapter's outputs, adapter by
  adapter) or a device name (`\\.\DISPLAY2` or `DISPLAY2`, any case).
  Without it the first output is captured, as before. `--probe` lists the
  outputs (`probe.outputs 0=\\.\DISPLAY1 "adapter" 0,0 1920x1080
  luid=0x1a2b target=0x1a2b:4352 monitor="\\?\DISPLAY#..." edid=0x...:0x...;
  ...`, the adapter's LUID and, from Windows' display configuration, the
  monitor each output is shown on: its target id, device path and EDID
  manufacturer and product ids (`edid=none` when Windows has none),
  `target=none` for none, one `target=` each when cloned) and the
  `capture.open` line says which one was opened (`output="\\.\DISPLAY2"
  index=1 outputs=2 luid=0x1c3d4 target=0x1c3d4:4357 monitor="..."
  edid=... pinned`). The target id names the connector, not the monitor
  on it: the monitor is known by its device path only; a target without
  one is logged with `target_identity=none` (2026-11-30). The EDID ids
  name a model, not one monitor, so they are compared along with the
  path but never stand in for it. The output is looked up once, on the first open that finds
  it on exactly one monitor known that way, and kept (pinned) until the
  host exits: every reopen after that opens that output only, known by its
  device name on the adapter with the same LUID, shown on that same
  monitor (target id, device path and EDID ids, 2026-11-30) and on no
  other, wherever DXGI lists it then. So when the output is
  removed and another takes its index, or the same `\\.\DISPLAYn` comes
  back showing another monitor, nothing else is captured; the open fails
  and the host keeps trying until the pinned one is back (see How it
  works). An output that is not there fails the open with
  `dda.no_output want=... have=...` (`want=... pinned=... have=...` once
  pinned); one that is there but on no monitor or on several (cloned) is
  not pinned and fails with `want=... targets=0` or `targets=2`, as it
  does when the monitors could not be read (then the `--probe` log has
  `probe.outputs targets FAIL display_config.query err=N`); one on a
  target that names no monitor (empty device path, EDID ids or not) is not
  pinned or reopened either and fails with `targets=1
  target_identity=none`, so such an output is never captured with
  `--capture-output`. If the output
  comes back under another device name, on another adapter LUID or on
  another monitor, restart the host. For a virtual
  display such as Parsec VDD: the display has to be plugged in by
  something else (the host neither adds nor keeps one), and whether
  Windows gives its target a device path has not been checked: without one
  `--capture-output` refuses it (`target_identity=none`). The pointer
  lands on the captured output, as it did on the first one (its desktop
  rectangle, on the virtual desktop).
- `--gdi-captureblt on|off` (GDI capture only): `on`, the default, is the
  BitBlt H1 to H4 always did (`SRCCOPY | CAPTUREBLT`, layered windows
  included); `off` is plain `SRCCOPY`. The `capture.open` line says which.
  `--probe` and `--video-bench` take it too.
- `--video-bench N` times the video loop's own work for N seconds (1 to
  120) with nothing on the network, then exits; see How it works. It needs
  no password.
- `--audio-probe N` checks the sound path for N seconds and exits (see
  Sound). `--no-audio` sends no sound. `--probe`, `--audio-probe`,
  `--video-bench` and `--connection-settings` go one at a time, and
  `--audio-probe` not with `--no-audio` (exit 64).
- `--nack on|off` and `--abr on|off` (H6, both on by default) turn NACK
  repairs and ABR off on their own; see Network quality.
  `--test-drop-pct P` (above 0, at most 50) and `--test-link-mbps M` (1 to
  1000) are TEST ONLY and off unless given: they lose video packets on
  purpose so the repairs and ABR can be watched (see Network quality).
  Never leave them on a host in use.
- `--keep-display on|off` (H7b, on by default): while a viewer session
  holds the stream the host holds `ES_DISPLAY_REQUIRED`, so Windows does
  not turn the display off for idle time under it (desktop duplication
  can fail with access denied while the display is off), and gives it
  back when no session is left. `off` never asks. Logs `display.keep
  held|released|FAIL`; the listening line ends with `keep_display=`.
- `--snapshot` writes the captured frame as BMP (after 10 s of streaming,
  or at once with `--probe`).
- Exit codes: 64 bad arguments, 77 not elevated, 78 no password, or the
  settings do not read, or the registry's listen settings are wrong.

## Connection settings window

`JerisLinkHost.exe --connection-settings`, the same parts and Chinese
messages as the macOS host's 連線設定 window, in the viewer's green or blue
theme (`../windows-client/ui_theme.hpp`):

- 密碼: set or change, typed twice; at least 10 characters with an upper
  case letter, a lower case letter and a symbol. There is no 清除密碼
  button (D9). Every set makes a new salt and keeps the host id.
- 白名單: tailnet addresses, one per line (commas and spaces also split).
  Empty: any address may try the password. Anything outside 100.64.0.0/10
  is refused.
- 黑名單: add or remove an address. It takes effect at once on a running
  host: its connections are closed and it is refused from then on.
- Recent wrong passwords, per address.
- 主題: green or blue (the window only).

A running host sees every change through a registry watch
(RegNotifyChangeKeyValue, plus a 1 s check).

## Registry (D7, D8)

`HKLM\SOFTWARE\Jeris\JerisLinkHost`, 64-bit view (Users can read it, only
Administrators and SYSTEM write):

| Value | Type | Meaning |
| --- | --- | --- |
| `ListenMode` | REG_SZ | `tailnet` (default) or `loopback` |
| `BindIP` | REG_SZ | a tailnet IPv4 on this PC; absent or empty: the lowest one |
| `AllowedIPs` | REG_MULTI_SZ | the whitelist; empty: any address |
| `BlockedIPs` | REG_MULTI_SZ | the blacklist, `ip<TAB>unix seconds<TAB>reason` per row |
| `PasswordSet` | REG_DWORD | 1 once a password is set (for display; `Secret` decides) |
| `Theme` | REG_SZ | `green` (default) or `blue` |
| `LogPath` | REG_SZ | the host log when `--log` is not given |
| `Serial` | REG_QWORD | moved by every write, read as the change stamp |
| `Secret\Key` | REG_BINARY | DPAPI (`CRYPTPROTECT_LOCAL_MACHINE`) of K, salt, iterations, host id; `Secret`'s DACL is SYSTEM and Administrators only, not inherited |
| `Journal\PendingBlocks` | REG_MULTI_SZ | blocks not yet written to `BlockedIPs` |
| `Failures\Records`, `Failures\Times` | | the window's failure list |

The password itself is never stored or logged: only K =
PBKDF2-SHA256(password, salt, 600000), under DPAPI. Read-modify-writes run
under the mutex `Global\JerisLinkHostConfig` (SYSTEM and Administrators
only), so the host adding a block and the window removing one cannot lose
each other's change.

## Password (same rules as the macOS host v0.4.0)

- Every TCP connection authenticates first: MRC1 0x05 CHALLENGE, 0x03
  RESPONSE, 0x04 RESULT, the MACs of `../windows-client/conn_auth.hpp` and
  `../protocol/auth_vectors.json`. 5 s for the whole RESPONSE. No new wire
  in H3.
- Wrong passwords, per address: each 5th locks it for 5, 10, then 15
  minutes (RESULT locked with the seconds left), the 20th blacklists it
  (persisted). 20 wrong passwords from anyone inside 60 s stop every
  challenge for 5 minutes. A block that could not be written goes to a
  pending journal and keeps the host shut until it is written.
- A whitelist that is not empty closes every other address's connection
  before any challenge (`Control reject ... expected=whitelist`). The
  blacklist wins over the whitelist.
- Connection places (H3 r2): an address the guard refuses at that moment
  (blacklist, whitelist, its lock, the host-wide stop, a lockdown) is
  answered and closed on the listener thread, before any worker, and
  takes no place. Every other connection takes one of 16 places; while
  its handshake runs it also holds one of 8 handshake places, at most 4
  per address (control, clipboard, file and ping log in at once). A
  connection whose password matched gives its handshake place back at
  once. Past a limit: `control.rejected reason=source_handshakes_full`
  (or `handshakes_full`, `too_many`) and a plain close. Refusal lines
  are logged once per address and kind per 10 s (` suppressed=N` on the
  next one).
- A blacklist that cannot be read when the host starts (`BlockedIPs` of
  the wrong type, a read error) is not taken as empty: `auth.lockdown
  reason=blocklist_unreadable`, every login gets RESULT locked (retry
  5 s) and input and pongs stop, until a read succeeds (retried at most
  once a second; `auth.lockdown_cleared`). An absent `BlockedIPs` is
  an empty list.
- Takeover: a manual control login with the right password takes over.
  Every older connection is void at once and closed, its viewer is told
  REPLACED, and nothing of the old session is reused: every reconnect is a
  fresh password exchange. A reconnect the viewer makes on its own (the
  `jl-auto1` trailer) never takes over while a control connection is open.
  Clipboard, file and ping channels get in only on the newest control
  session.
- A password or whitelist change while the host runs voids every
  connection at once, with no notice (the viewer reconnects and has to log
  in again). The macOS host restarts its control service instead. REPLACED
  is sent only on a takeover.
- After a failure RESULT, a lock or block RESULT that answers a RESPONSE,
  and REPLACED, the host sends
  FIN and reads and drops what the viewer still sends until it closes, for
  at most 1 s, then closes. A close with input unread (a bad header or a
  wrong-length RESPONSE leaves its payload behind) is an RST, and Windows
  can throw the RESULT away before the viewer reads it. The macOS host
  drains only after REPLACED.
- Input and VIDEO_CONFIG are taken only on the control channel. Input
  owners (H2, below) are numbered by the session broker's token, so a
  newer login is always the newer owner.
- A void (a takeover, a password or whitelist change, a block) also ends
  the input owner's turn at once, before a takeover's AUTH_OK goes out:
  what it holds goes up, its MRM1 socket is unbound, and an input frame
  of it that was already going in lands first; nothing of it goes in
  afterwards, even a frame read before the void (the macOS host's r11
  rule; `input.owner_voided`, `input.dropped reason=voided`,
  `input_owner_voided` in `stats`).
- UDP: only the session viewer's address is heard, and every datagram
  both ways carries the 8-byte tag under the session key
  (`../windows-client/udp_tag.hpp`). MRM1 is checked in the macOS host's
  order: session, address, tag (`udp.bad_tag`, rate limited), format, then
  a 64-packet anti-replay window that starts fresh with each session. A
  ping from a blacklisted or locked-down address gets no pong.
- Video and the cursor shape go only to the session viewer (video to its
  38402), tagged. H3 r2: each datagram (video packet, cursor, pong) is
  checked against the current session and sent under the session
  broker's send gate, so a takeover, block or policy change waits for a
  send in progress, and nothing goes out under the old session after it.
  A frame cut part way counts in `session_drops`. With no session the stream idles (`stream.idle
  reason=no_session`); each new session starts on a keyframe.
- H3 r3: the UDP sockets (video, MRM1) are non-blocking, so a send under
  that gate never waits in Windows. A datagram the send buffer has no
  room for (`WSAEWOULDBLOCK`, `WSAENOBUFS`) is dropped, not retried; a
  video frame goes on without it. Drops log one `udp.send_dropped` line
  per 10 s at most (path, error, count since the last line, total) and
  count in `udp_send_dropped` (video packets also in `send_fail`, pongs
  in `pong_drops`, cursor packets in `cursor_fail`). A takeover or
  block therefore finishes while the buffer is full.
- H3 r4: a `udp.send_dropped` line carries the error of the drops it
  counts, never that of a later send failure in the same frame. `send_err`
  in the stats line is the error of the last video send in that second
  that failed for another reason, 0 if none (drops count in `send_fail`
  but never set `send_err`).

Log lines: `auth.ok`, `auth.fail`, `auth.locked`, `auth.blocked`,
`auth.global_locked`, `auth.lockdown`, `auth.lockdown_cleared`, `auth.replaced`, `auth.policy_changed`,
`auth.block_added`, `auth.block_removed`, `control.rejected`, `control.open ... auth=password`,
`mrm1.session`, `stream.start ... gen=`.

## Ports (same as the macOS host)

| Port | Proto | Use |
| --- | --- | --- |
| 38400 | TCP on the bind address | MRC1 control: AUTH, transition probe, ping, video config, input, HOST_INFO |
| 38412 | UDP on the bind address | MRM1: keyframe request, ping, pointer moves; cursor shape back (tagged) |
| 38402 | UDP to the session viewer | MR02 video, 1200-byte packets plus the 8-byte tag; a viewer that asks gets the capture time in them, cut to 1200 with the tag (see below) |
| the viewer's (MRM1 0x45) | UDP to the session viewer, from the video socket | H4: MRA1 v2 Opus sound, one packet per 10 ms plus the 8-byte tag |

## How it works

- Capture: DXGI Desktop Duplication of the first output, or the one
  `--capture-output` names; GDI BitBlt when duplication is not available
  (`--capture auto`). A stream keeps to the output DDA opened first
  (review of #100 r2): reopens, after a rotation that reorders DXGI's
  outputs say, take only that output, and Auto's GDI fallback captures it
  at its place rather than the primary screen; while it is gone capture
  waits for it.
- Capture pipeline (GDI 2026-11-29, DDA later that day): the grabs run on
  a thread of their own and the video thread converts, encodes and sends
  the newest one. One frame sits between them:
  a grab the video thread has not taken yet is replaced by the next
  (`capture_dropped` in `stats`), never queued, so the stream never works
  through old frames. The grabs are paced to `--fps` when they are faster
  than that and run back to back when they are not. Before, one thread did
  grab, convert, encode and send one after another, so a BitBlt of 54 to
  74 ms (a test Windows Hyper-V VM on the Basic Render Driver) held the stream
  at about 10.7 fps. With DDA the thread waits in `AcquireNextFrame` for
  the desktop to change (one frame interval at most, never over 100 ms)
  and copies the frame out of the staging texture (duplication gathers
  the changes made between two acquires into one frame). The capture thread opens, grabs and closes the capture: a
  screen DC is released on the thread that got it, and the D3D11 device
  stays on one thread. Stopping the capture thread (a reopen, the bench,
  the host exiting) ends its waits at once (2026-11-29, review of #86):
  the pacing wait (one `--fps` interval: 1 s at `--fps 1`) is a
  condition wait that the stop wakes, and the DDA readback is a
  `Map` with `DO_NOT_WAIT` tried again until the copy is done (spinning
  for 20 ms, then every 1 ms) or the stop, instead of a blocking `Map`.
  A grab that is running still ends first: a GDI BitBlt, or the DDA wait
  for a change (100 ms at most). When a viewer connects or takes over,
  the grab waiting between the threads and the picture already converted are
  dropped, and a grab that began before is thrown away when it ends: the
  new viewer's first IDR is made from a grab that began after the
  takeover. Duplication hands out a frame only when the desktop changed,
  so on a still desktop the DDA thread puts the frame it holds again for
  the new session (once, when a wait begun after the takeover timed out:
  that frame is the desktop as it is then).
- Capture lost or not there (2026-11-29): a capture error ends the capture
  thread (GDI: desktop size changed, BitBlt failed; DDA: access lost on a
  mode change, a desktop switch or a secure desktop, the device removed,
  the output gone, the pinned `--capture-output` not there or showing
  another monitor) and capture
  opens again after 100 ms, then 200, 400, 800 and 1000 ms between tries
  while it keeps failing, back to 100 ms once a frame comes. Before, a
  failed open waited 1 s and a loss 100 ms with no limit on loss after
  loss. The video thread never waits on it for longer than 100 ms at a
  time, so a session that ends is seen. The
  log gets the first failure, any with another error, then the 2nd, 4th,
  8th... in a row (`capture.open FAIL ... failures=N; retry in N ms`,
  `capture.lost ... failures=N; reopening in N ms`), and DXGI errors by
  name (`hr=0x887a0026 (access_lost)`). `--capture auto` falls back to
  GDI as before when duplication cannot be opened.
- `--video-bench N` runs the video loop's work on this PC with no viewer:
  capture, NV12, the MF encoder and the pacer's waits for the MR02 packets
  (no socket). It runs the old serial loop for N seconds, then the
  threaded one for N seconds, and prints a `bench.result` line for each
  (GDI, and since 2026-11-29 DDA too):
  `fps` (frames out a second), `grab_ms_*` (BitBlt; DDA: the acquire, its
  wait for a change included), `copy_ms_avg` (out of the DIB section or
  staging texture, threaded only), `nv12_ms_avg`, `enc_ms_*`, `send_ms_avg`
  (pacing), `frame_ms_*` (the video thread's own time per frame) and
  `gap_ms_p50`, `gap_ms_p90`, `gap_ms_max` (time from the host finishing
  one frame's paced packetization to finishing the next: a host-side
  number; the network and the viewer's receive, decode and present are not
  in it), plus `dropped`, and a `bench.stop` line with `stop_ms`, how
  long stopping the capture thread took. With DDA a still desktop gives
  few frames, and the bench counts what it gives. The first frame of each
  (encoder open, IDR) is not counted. Exit 0, 2 capture failed, 3
  encoder failed, 4 no frame in 10 s.
- Colour: BGRA to NV12 on the CPU, BT.709 limited range. Larger than
  `--max-size` is point-sampled down (the software encoder is capped at
  1920x1080).
- Encode: `CLSID_CMSH264EncoderMFT`, CBR, no B-frames, low latency, GOP =
  fps, SPS/PPS on every IDR. Keyframe requests (MRM1 0x40) force an IDR.
  (H6) ABR changes the rate of the open encoder, with no IDR.
- Send: MR02 packets paced at min(400, max(40, 4 x bitrate)) Mbit/s; (H6)
  the bitrate there is ABR's, so the pace rate follows it, and NACK
  resends go through the same pacer.
- A static screen is re-sent once a second so a late viewer gets a picture.

## Capture time for A/V sync (2026-11-30)

The picture and the sound reach the viewer by different paths and with
different buffering, so the viewer could not tell how far apart they
come out. A viewer that asks now gets each frame's capture time, on the
clock the host stamps MRA1 sound with, and lines the sound up with it.

- Wire (MR02, opt-in): a viewer that sets VIDEO_CONFIG caps 0x10 gets
  flag 0x08 in byte 5 of each MR02 packet and 8 more header bytes at
  [20..27]: the frame's capture time, big-endian u64, in microseconds of
  the host's QueryPerformanceCounter (the clock of MRA1 capture times,
  `qpcTicksToUs`). The payload starts at byte 28. `len` is still the
  payload length, the version byte stays 1, and every packet of a frame
  carries the same time. A stamped packet leaves room for the session's
  8-byte tag: at most 1192 bytes (1164 of payload) before it, 1200 on the
  wire. A plain one is cut as before, 1200 bytes plus the tag (the macOS
  host's size). The VIDEO_CONFIG ACK and HOST_INFO are unchanged.
- The time: DDA, the frame's `LastPresentTime` (when the picture was put
  on the screen); GDI, the middle of the BitBlt. A picture sent again (the
  once-a-second refresh of a static screen, a keyframe of the same
  picture) and a frame with no known time go out with the 20-byte header
  of before. The encoder hands frames back by sample time, so each one
  gets its own capture time or none, never a neighbour's.
- Who gets it: only the session whose own VIDEO_CONFIG asked. The host
  notes the answer for the session generation that control connection
  announces, so after a takeover the new viewer gets plain MR02 until its
  own VIDEO_CONFIG asks.
- Older viewers (0.4.x, the Store build) never set caps 0x10 and get the
  same bytes as before. A viewer that got flag 0x08 without knowing it
  would read the payload length as n - 20, find it differs from `len` and
  drop the packet as malformed (`video_receiver_test` checks this): that
  is why it is opt-in. The macOS host ignores the bit and sends no time;
  the viewer then measures nothing and changes nothing.
- Viewer (`windows-client/av_sync.hpp`): per frame, when its decode
  returned minus its capture time; per sound packet, when its first sample
  is heard minus its capture time (both on the viewer's steady clock, so
  the offset between the two machines' clocks cancels). Every 2 s the skew
  is median(video) - median(sound); outside +-15 ms the sound is delayed
  by that much more or less, within 0 to 150 ms. Only the sound is ever
  delayed, so input latency stays the same. A skew over 1 s is ignored.
  `--av-sync off` measures and logs, and changes nothing. The display's own
  delay and the speaker's are not in either sample. When the sound player
  stops or starts (a renegotiation), the video stream is reset, the
  media session changes (every control AUTH, a reconnect that keeps the
  player included, also when the new stream's frame IDs carry on from the
  old one's) or the player opens its sound device again, a new sampling
  generation and a new window start: frames still queued for decode and
  sound packets still buffered from before are not counted. The player
  hands back its device opens and the media session with each take of
  sound samples, read under the same lock; a take that comes with a new
  count or session is not counted, and a delay is set only while the
  device and the session are both still the ones its window was measured
  in. The check and the write run with the media session held: the sync
  tick takes the lock every AUTH publishes the session under, then the
  player's lock, so no AUTH lands between them (one that completes
  meanwhile waits and lands after, and the next tick starts a new
  window). A new player gets the delay the controller holds
  at once, so the two never differ.
- Log: `video.config ... capture_time=on|off frame_shown=on|off
  viewer_caps=0x<caps> gen=<n|none|->` (`viewer_caps` is the caps byte
  the viewer sent; `gen` the session it applied to, `none` when the
  connection no longer announces one, `-` when refused); `stats` adds
  `capture_timed` (frames sent with a time) and `capture_to_send_ms_avg`
  (age of the capture time when the frame's packets went out). The viewer
  logs `av_sync.first` and `av_sync.change` (`skew_ms`, `video_ms`,
  `audio_ms`, `extra_ms`), `sync_ms` in `audio.stats`, and
  `av_sync_skew_ms` / `av_sync_extra_ms` in its 5 s stats.

## Input (H2)

- HOST_INFO (MRC1 0x06): only to a viewer that asks for it (VIDEO_CONFIG
  caps 0x08). Its ACK is then 11 bytes ([10] = 0x01: one HOST_INFO follows)
  and the HOST_INFO goes right behind it in the same write, on each
  VIDEO_CONFIG of the connection. Platform 2 (Windows), capability bits
  (keyboard 0x01, pointer 0x02, cursor shape 0x04, Task Manager 0x08,
  POINTER_SYNC 0x20, FRAME_SHOWN 0x40 in H7b follow mode), monitor count,
  version. A viewer that knows it sends
  Windows keys as they are (no Mac shortcut rewrites). A 0.4.x viewer does
  not ask and gets the 10-byte ACK alone: nothing stays unread on its
  socket, so its read-only view still sees the host close the connection.
- Keys (MRC1 0x10): the wire semantic is the Windows VK (modifiers 1-4 are
  left Ctrl, Alt, Win, Shift), sent with SendInput by VK, with the scan
  code the receiving window's keyboard layout has for it (no
  KEYEVENTF_SCANCODE). The `stats` line shows that layout (`key_hkl`), the
  agent's own (`agent_hkl`) and how many keys have another scan code in
  the one than in the other (`key_layout_differs`); never a key, and no
  count of keys by kind. On the secure desktop (sign-in, lock and UAC
  screens, H7b follow mode) the digit row, the punctuation keys, the
  numpad operators and the numpad digits and decimal point (without
  Shift) go instead as the character a US keyboard has for that VK with
  the host's Shift state (KEYEVENTF_UNICODE), unless Ctrl, Alt or Win is
  down; letters, Space, the other keys and shortcuts stay VKs, and a key
  keeps the way its first down went until its up (TypedKeys). With a
  viewer layout other than US those keys type the US character there,
  and AltGr or dead-key characters cannot be typed there (USAGE.md,
  Known limitations).
- Pointer: MRC1 0x20-0x25 and MRM1 0x24 (newest seq only), mapped from the
  picture onto the captured monitor in virtual-desktop coordinates; wheel
  and horizontal wheel as sent; left, right, middle buttons.
- POINTER_SYNC (MRC1 0x27, 10 bytes: [nx, ny BE16, MRM1 seq BE32, the
  viewer's MRM1 UDP port BE16]): a viewer that saw cap 0x20 sends one right
  in front of each button. The pointer moves by UDP and the button by TCP,
  so the button could overtake its move: the host moves to (nx, ny) first,
  then presses or releases, and MRM1 moves from that UDP socket up to that
  seq arriving later are dropped as stale. Each viewer UDP socket keeps its
  own seq order (a new socket starts at 1); one not heard from for 10 s
  starts over. The 10-byte 0x27 format (with cap 0x20) was approved by
  Morris on 2026-11-28 at 01:19 HKT. It is the only wire addition in H2.
- FRAME_SHOWN (MRC1 0x28, 8 bytes: [MR02 frame id BE64]), H7b: a viewer
  that sets VIDEO_CONFIG caps 0x20 and saw HOST_INFO cap 0x40 sends the id
  of the newest frame it has put on screen, on the control connection its
  keys and clicks use, when that frame is newer than the last one sent or
  the connection is new, at most every 50 ms; a frame counts as put on
  screen once it was drawn and presented without error. In follow mode,
  after a desktop switch, a lock or an unlock (each a new desktop visit,
  even when the desktop keeps its name), the host lets input in only once
  the viewer names a frame the host sent it on that visit (one of the last
  256), on the control connection of the session's latest login; an id the
  host did not send, or sent before the visit began, proves nothing. A
  frame counts as sent only once the socket took every one of its packets
  (in its own send or a NACK repair; a packet a `--test-*` link drops never
  counts); a frame or repair from an earlier visit is dropped at send time,
  never sent: right before each packet's write, after the pacing wait, the
  input desktop is named again under the gate's lock, and the packet is held
  back when its visit is over or the name cannot be read
  (USAGE.md section 2a). Not input: it neither arms nor takes ownership. A
  host without cap 0x40 never gets it. A viewer that leaves caps 0x20 out
  against a host with cap 0x40 gets
  `desktop.gate viewer_no_frame_shown gen=<n> peer=<address> viewer_caps=0x<caps>`
  in the host log, once per accepted VIDEO_CONFIG: its input stays off on
  the lock, sign-in and UAC screens.
- H2 development builds must be used in pairs: a host and a viewer from the
  same build. Mixing an earlier H2 development viewer or host with this one
  is not supported. For example, a build with the early 8-byte 0x27
  (8f8a33b) and a build with the 10-byte 0x27 each drop the other's
  POINTER_SYNC as malformed. Supported: 0.4.x viewers (with TCP moves,
  below) and the viewer from this build with this host, and the viewer from this build with the macOS
  host.
- MRM1 moves are taken from one UDP socket only: the one the input owner
  named in its own POINTER_SYNC (the owner's viewer address and the port
  its last 0x27 named). The cursor shape goes to that socket and nowhere
  else. Moves from any other socket, and every move while there is no
  owner, are dropped (`pointer_udp_not_owner` in `stats`).
  - This viewer names its socket on each new control connection with its
    first move (a 0x27, then a 0x24 at the same position), so hover works
    without a click. An H2 viewer before r9 names it only with a click;
    until then its moves are dropped.
  - A 0.4.x viewer never sends 0x27, so it names no socket and none of its
    MRM1 moves goes in: before its first click there is no owner
    (`pointer_udp_not_owner`), after it the owner named no socket
    (`mrm1.legacy_off` in the host log, `pointer_udp_legacy_off` in
    `stats`). It gets no cursor shape. Why (r14, Pepper's review of
    524e4d1): an MRM1 datagram carries nothing that ties its UDP socket to
    a control connection, and the host cannot tell two viewers on one PC
    apart by address, port, timing or connection count. A 0.4.x viewer
    whose control connection failed keeps sending MRM1 from the same PC as
    another viewer, so any rule that takes a socket the owner did not name
    can move the pointer for the wrong viewer. A 0.4.x viewer with this
    host always runs with TCP moves (`--mouse-move-transport tcp`, below).
  - When the owner changes (a takeover, its close, going quiet), the
    binding goes with it: the new owner moves nothing by UDP until its own
    0x27 names a socket, and the old socket gets no cursor shape. A
    replaced viewer's late datagrams never move the pointer, and the new
    owner's drag and cursor shape are not disturbed.
- MRC1 0x60 (the overlay's Force Quit button, "Task Manager" on Windows)
  releases held keys (mouse buttons stay as they are) and presses
  Ctrl+Shift+Esc.
- One input owner at a time. When a control connection newer than the
  current owner sends its first input frame, it becomes the only owner:
  everything the old owner holds is released on the PC first (key-ups
  and button-ups go in before the new frame), and from then on every
  input frame from the old connection is dropped, even if that viewer
  is still online. To type or click again it has to reconnect. This is
  the same rule as the viewer's reconnect takeover: the new connection
  wins and the old one is done at once. An older connection never takes
  ownership back, even after the owner closes. Connections that never
  send input (clipboard, ping) are not affected (`input.owner`,
  `input.dropped reason=not_owner`, `input_takeover` and `input_dropped`
  in `stats`). Admission, takeover and injection run under one lock, so
  a frame from the old owner can never slip in after the takeover.
- Held keys and buttons are tracked per control connection. A key-up or
  button-up ends the sender's own claim and no other (`input_up_held` in
  `stats`). The owner's keys and buttons stay down for as long as it
  holds them: nothing is released for being still, so a long press or a
  held scroll bar arrow works. They end when the owner sends the up,
  closes, or is replaced. After a reconnect the viewer sends the ups it
  owes for the old connection's presses on the new connection; by then
  the takeover has already released them, so they change nothing.
- If Windows refuses an up (SendInput fails), the key or button stays on
  record with no owner and the up is retried every 250 ms until it goes
  in (`input.up_retried`, `input_up_retry` in `stats`). Until every such
  up went in, only key and button ups are injected; every other input
  frame (and every MRM1 move) is dropped, not kept for later
  (`input.dropped reason=up_pending`, `input_up_pending` and
  `pointer_udp_up_pending` in `stats`). So a new owner's C never goes in
  under an old owner's Ctrl. Dropped rather than kept: Windows refuses
  input while the secure desktop, a UAC prompt or a higher-integrity window
  has it, and a replay seconds later would land wherever the user is by
  then. The Task Manager chord stops at the first down Windows refuses and
  owes the ups of what it pressed.
- Liveness (a hung viewer app): this viewer sends the existing MRC1 ping
  (0x01) on its control connection once a second from its input thread
  (to a Windows host only; no new message or capability bit). Every
  viewer's first frame on a connection is one start-up ping, and that ping
  does not count. Only a ping after the first frame (a liveness ping) arms
  the connection (`input.liveness from=ping`), and each one restarts the
  5 s. This viewer sends one as the start-up connection goes live, and two
  at the start of every reconnect, always before any input. So its
  connection is armed before its first key or click (`input.open
  liveness=on`). A 0.4.x viewer never sends a ping after the first frame
  and is never armed (`input.open liveness=off`). Asking for HOST_INFO
  (VIDEO_CONFIG caps 0x08) does not arm a connection: r10 did that, but H2
  r1 to r8 development viewers ask for HOST_INFO and never ping. An armed
  owner that sends no ping for more than 5 s loses ownership and what it
  holds goes up (checked every 250 ms: `input.owner_silent`,
  `input_silenced` in `stats`); its connection is closed at once (its
  reader checks every 50 ms: `control.silenced_closed
  reason=liveness_timeout`), its slot is free again, and the viewer
  reconnects. Worst case 5.25 s plus the last ping's one-way
  time after the hang; at least about 4 s (the last ping went out up to a
  second before). 1 s pings: a lost segment's retransmission or a short UI
  stall (a modal loop, a slow frame) stays well inside 5 s. A viewer that
  never pings (an older viewer, a viewer of the macOS host) is never
  timed out: TCP alone, as before.
- Control connections use TCP keep-alive (3 s idle, then 10 probes 1 s
  apart) and TCP_MAXRT 13 s (data the host sent that is not
  acknowledged for 13 s closes the connection). If either cannot be set,
  the connection is closed at the handshake (`control.closed
  reason=keepalive` or `reason=maxrt`) and can never own input. So what
  an owner holds is released 0 s after the viewer reconnects and sends
  input, about 5 s after this viewer's app hangs, or about 13 s after the
  viewer's machine or the network goes away.
- Cursor shape: polled every 16 ms, sent as MRM1 0x31 on a change and once
  a second, to the UDP socket MRM1 moves are taken from now (above), and at
  once to a new one; while there is none, nowhere.
- Typed keys are never logged; the `stats` line has counters only.

Known limits: AltGr characters on European layouts (right Alt arrives as
Alt), Win+L (Windows ignores it from SendInput), Ctrl+Alt+Del and anything
on the secure desktop. An older viewer (no liveness pings) that hangs
while its machine stays up (the OS still answers keep-alive) keeps what
it holds down until it reconnects or exits. After a hang of more than 5 s
the host closes the connection; a frame the viewer sends just as it does
is lost, and what follows goes on the reconnect. A replaced viewer that
is still online can neither move the pointer nor press anything. A 0.4.x
viewer started without `--mouse-move-transport tcp` (UDP moves are its
default) cannot move the Windows pointer: its moves are dropped (above),
its clicks go in where the host pointer is, not where it clicked (a click
queued for a reconnect goes in at its own position), and it gets no cursor
shape. A viewer (any) gets no cursor shape before it names a socket (a
read-only view, this viewer before its first move), and a 0.4.x viewer
never gets one.

A 0.4.x viewer with this host: always start it with TCP moves, from a
command prompt in its folder on the viewer PC:

```
Jerislink.exe --source-ip <host tailnet IP> --mouse-move-transport tcp
```

If its mouse does not move the Windows pointer (`mrm1.legacy_off` in the
host log), it was started without the option: quit it and start it again
with it. Nothing else brings its UDP moves back (no host restart, no other
PC): with this host they never go in (`testLegacyUdpOff` and
`testNoSessionLateUdp` in `host_test.cpp`).

`--mouse-move-transport tcp|udp` is a command-line option of 0.4.0 and
0.4.1 (`viewer_options.hpp`; udp is the default and there is no setting
for it), so it goes on every start, for example in a shortcut. With tcp,
every move goes on the control connection (MRC1 0x24), in order with the
clicks: each press and release goes in right behind the move to where it
was made. Hover, clicks, double clicks and drags then go in where they were
made, with other viewers on the same PC, after a port change and after a
reconnect (`testLegacyTcpMoves` in `host_test.cpp`). The cost: with tcp a
0.4.x viewer opens no MRM1 socket (`udp_plan.hpp`), so it gets no cursor
shape and sends no keyframe requests (the host sends a keyframe every
second, so a broken picture heals within about 1 s), and it never asks
for sound (H4; see Sound). With no MRM1 socket it sends no NACKs and no
receiver reports either, so (H6) nothing is resent and ABR stays at the
bitrate it was given (see Network quality). A viewer from this
build does not need the option: it names its socket with 0x27. This is
the Windows host only; nothing changes for the macOS host.

The log prints one `stats` line a second: size, capture/sent fps, Mbit/s,
keyframes, encode time, video send failures (`send_fail`, `send_err`),
input and cursor counters, and (H3) the password and UDP counters
(`auth_fail`, `auth_rejected`, `auth_old_viewer`, `auth_resume_refused`,
`input_owner_voided`, `replaced`, `udp_no_session`, `udp_rejected`, `udp_bad_tag`, `udp_bad`,
`udp_replay`, `udp_stale`, `udp_late_ok`, `pong_drops`, `udp_send_dropped`, `session_drops`),
and (H4) the sound counters (`audio_requests`, `audio_ignored`, `audio_packets`,
`audio_send_fail`, `audio_session_drops`, `audio_encode_err`, `audio_device_changes`),
then `backend`, and (2026-11-29) where a frame's time goes, after
`backend` so the fields before it are as they were: `pipeline`
(`threaded`; before 2026-11-29 later, `serial` with DDA),
`capture_ms_avg` (the BitBlt; with DDA the acquire, its wait for a change
included), `copy_ms_avg` (the copy out of the DIB section or the staging
texture), `nv12_ms_avg`, `send_ms_avg` (the
paced send), `gap_ms_p50`, `gap_ms_p90`, `gap_ms_max` (time between
frames sent in that second, a host-side number) and `capture_dropped`
(grabs replaced before the video thread took them). `capture_fps`
counts the capture thread's grabs.

## Network quality (H6)

What the macOS host does, on the wire it uses (`host_netq.hpp`; Swift:
`UDPFrameSender.swift`, `AbrController.swift`). No new message, cap or
field, and nothing changes in the viewer.

- VIDEO_CONFIG's ACK sets flag 0x20 (NACK) and 0x40 (ABR), unless
  `--nack off` or `--abr off`. The viewer then logs `loss.nack=on ...
  host_nack=yes` and `abr=on ... host_abr=yes`; it needs its MRM1 socket
  for both (UDP mouse moves, the default; see Input) and strict loss
  recovery for NACK (the default).
- NACK (MRM1 0x41): every frame's MR02 packets (before the tag) are kept
  for the session that was sent them, 250 ms, 32 frames and 4 MiB at
  most. A NACK names a frame and up to 32 ranges of packets ((0, 0xFFFF):
  the whole frame); the host resends those packets byte for byte with MR02
  flag 0x04, newly tagged, through the pacer the frames use. A NACK the
  cache cannot serve (too old, another session, a new capture size) or
  one over the repair budget (20% of the bitrate in any 100 ms) is not
  served: the host makes the next frame an IDR instead. A NACK from a
  viewer the blacklist or the pending journal holds gets nothing, and the
  repairs already waiting for that session are dropped.
- Repairs wait in a queue of their own copies for the pacer: 2048 packets
  and 2 MiB at most (a NACK that would go over is not served: an IDR
  instead, `result=queue_full`), and one that has waited over 250 ms (the
  cache's age) is dropped when it comes out, not sent. Right before each
  repair goes out, after the pacer's wait, the host asks the blacklist and
  the pending journal again: if that viewer is held now, the repair and
  every other one waiting for its session are dropped (the Mac drops its
  waiting retransmits the same way). The budget limits how fast repairs
  are queued, the caps how many can wait when the sender stalls.
- ABR (MRM1 0x42, one every 250 ms): the report's loss before and after
  repairs and its delay slope, with the host's own repair-budget misses
  and send cadence, go into the viewer's own controller
  (`../windows-client/abr.hpp`, the Swift one's C++ copy): heavy loss or
  two budget misses in a row halve the bitrate, loss, raw loss or a rising
  delay take 20% off, never below 6 Mbit/s (or the ceiling, if lower);
  3 s with none of that brings back 5% of the ceiling, once a second at
  most. The ceiling is the bitrate VIDEO_CONFIG asked for
  (`--bitrate` until then); a new viewer, a takeover or a new ceiling
  starts at the ceiling again.
- Slope at 30 fps (Windows only): the viewer measures its delay slope
  against its own `--fps` (60 by default, not on the wire) and counts a
  frame gap only up to 1.75 x that, 29.2 ms. At `--fps` under 35 (the
  default 30 sends 33.3 ms gaps) the default viewer's slope is unknown on
  nearly every report, and "3 s with none of that" would never start: a
  bitrate that went down would stay down. An even host cadence is no
  evidence that the path is not queueing, so for a report with no viewer
  slope the host reads the report's `rtt_ms` (already on the wire: the
  viewer's 0x43 ping each second, the host's 0x44 echo, smoothed by 1/8 a
  ping) over the last 4 s (3 s at least):
  - flat (highest and lowest at most 2 ms apart): no queue builds; clear
    for the climb, no delay step down.
  - rising (now more than 2 ms over the lowest): never clear; a rise over
    4 ms per 250 ms, twice, steps down (`reason=delay`).
  - falling (the smoothed RTT still coming down from an earlier queue) and
    unknown (`rtt_ms` 0, no echo of this session in the last 2.5 s, under
    3 s of history): neither, as the Mac's unknown slope.

  A report with the viewer's own slope uses it, as the Mac. Loss, raw loss
  and the repair budget apply as always. At 35 fps or more the Mac's rule
  stays: an unknown slope never counts as clear. Limits (tests, not a real
  network): the smoothed RTT shows a build-up at 1/8 of its size after a
  second, so the step down comes seconds after the Mac's (12 Mbit/s queue
  test at 30 fps: first step down after 3.5 s, queue up to about 2 s,
  then drained); after a queue the RTT takes some 30 s to hold still, so
  the climb back waits that long; and on a path whose RTT jitters by more
  than 2 ms the host does not climb.
- The encoder runs at ABR's bitrate less 170 kbit/s for the sound (the
  Mac's Opus reservation, never below half; nothing with `--no-audio`),
  changed on the open encoder with no IDR
  (`CODECAPI_AVEncCommonMeanBitRate`); if the encoder refuses, it is
  opened again at the new rate. The pace rate (4 x, 40 to 400 Mbit/s) and
  the repair budget follow the whole bitrate.

Log lines (each is the Mac's name where it has one):

- `encoder.open ... video_kbps=N abr_kbps=N`: the encoder's rate and
  ABR's.
- `mrm1.nack frame=N ranges=N
  result=sent|miss|over_budget|queue_full|held|disabled packets=N nacks=N
  keyframe_fallbacks=N`: the first three, then every 500th; a miss, over
  budget or queue full, the first three, then every 50th.
- `nack.resend_refused reason=R gen=N total=N`: a repair stopped right
  before it went out (the viewer is held now); the first three, then every
  100th.
- `abr.change from=Nkbps to=Nkbps reason=R ...`: R is `heavy_loss`,
  `nack_budget`, `loss`, `raw_loss`, `delay` or `send_queue` going down,
  `clear` going up (with the report's `expected`, `lost_raw`,
  `lost_after_nack` and `slope`), or `new_session` / `ceiling`.
- `encoder.rate total_kbps=N video_kbps=N from_kbps=N pace_mbps=N`: the
  new rate is on the encoder (`encoder.rate FAIL ...; reopening` if not).
- `stats.net`, after each `stats` line (totals since the start): `nack`
  (on/off), `nack_rx`, `nack_packets_resent`, `nack_bytes`, `nack_miss`,
  `nack_over_budget`, `nack_held`, `nack_rejected` (malformed),
  `nack_keyframes`, `nack_pace_waits`, `nack_queue_full`, `resend_sent`,
  `resend_fail`, `resend_dropped` (the session went), `resend_expired`
  (waited over 250 ms), `resend_refused` (dropped right before sending,
  with the session's waiting ones), `resend_waiting` and
  `resend_waiting_bytes` (in the queue now), `cache_frames`, `cache_bytes`,
  `cache_resets`, `budget_bytes`, `pace_live`, `rate_kbps`, `rate_set`,
  `rate_set_errors`, `abr_reports_rejected`, `abr_reports_ignored`
  (`--abr off`), then `abr=on abr_bitrate abr_ceiling abr_down abr_up
  abr_reports abr_slope abr_loss_after_nack abr_slope_host abr_slope_eff
  abr_slope_noise` (`abr=off` when off; under 35 fps also
  `abr_slope_viewer_unmeasured` (reports with no viewer slope),
  `abr_rtt` and `abr_rtt_trend` (the last report's, with `abr_rtt_rise`
  when known), and `abr_rtt_flat`, `abr_rtt_rising`, `abr_rtt_falling`,
  `abr_rtt_unknown` (how those reports were read)), and the test link's
  `test_drop_pct test_link_mbps test_dropped test_policed` when one is on.

Seeing it work: on a clean tailnet path there is next to nothing to
repair and ABR stays at the ceiling. `--test-drop-pct P` loses each video
packet (frames and repairs) with chance P% and `--test-link-mbps M` loses
the ones over a policer of M Mbit/s (100 ms of burst), right before they
would be sent; the host logs `test.link ... TEST ONLY` at the start.
Nothing is queued or delayed, and sound, MRM1 and the control connection
are not touched. With a few percent dropped the viewer's `stats.5s`
shows `nack_tx` and `frames_repaired` going up, `loss_raw_pct` above
`loss_after_nack_pct`, and the host's `stats.net` `nack_packets_resent`.
With a link under the bitrate (say `--bitrate 25 --test-link-mbps 8`) the
host logs `abr.change ... reason=loss` (or `raw_loss`, `heavy_loss`) and
`encoder.rate` going down, then `reason=clear` steps of 5% of the ceiling
back up while the link has room, and down again when it is full: a saw
tooth under M. `stats.net` `abr_down` and `abr_up` count them. On a real
link the steps go on up to the ceiling once the link has room again.
Restart the host without the test flags afterwards.

## Sound (H4)

What Windows plays on the default output device goes to the viewer: WASAPI
loopback in shared mode, 48 kHz stereo, Opus at 128 kbit/s in 10 ms
packets, as MRA1 v2 datagrams sealed with the session tag. This is the
format the macOS host sends, so the viewer needs no change and no new wire
is added (`audio_core.hpp` has the layout).

- Only when the viewer asks. The ACK of VIDEO_CONFIG carries flag 0x80
  (the host has sound); the viewer then asks with MRM1 0x45 once a second
  and names its sound port. Sound stops at once when the viewer says stop
  or another session takes over, and 10 s after the last request (as the
  macOS host).
- The viewer asks over MRM1, so which viewer you use matters:

  | Viewer | Sound | Mouse moves |
  | --- | --- | --- |
  | Store 0.4.1, default options | yes | no (it does not send 0x27) |
  | 0.4.x with `--source-ip <host> --mouse-move-transport tcp` | no (no MRM1 socket, so it never asks) | yes |
  | `Jerislink.exe` from the H2 hand-test package | yes | yes |

- Silence: while nothing plays, a silent stream of the host's own (zeros,
  never audible) keeps the device's mix running, so loopback keeps
  delivering and the viewer gets one packet every 10 ms whether anything
  plays or not. Right after a switch Windows can refuse that stream for a
  moment (`audio.keepalive FAIL hr=0x8889000a`, device in use, was seen on
  a test PC when the default moved while a sound played); the host tries
  again every second and logs `audio.keepalive open` when it runs. A
  silent stream that ran and then fails is released and opened again the
  same way (`audio.keepalive lost hr=...`, once per capture).
- While that silent stream is down and nothing plays, loopback hands over
  nothing although the device is still there. After 30 ms without a
  buffer the host makes silence on its own clock (`audio.gap_fill`, once
  per capture), 20 ms behind, so packets keep coming every 10 ms. When
  loopback delivers again its audio joins the same timeline (a short gap
  is filled, an overlap trimmed), so the viewer sees one stream with no
  restart and does not buffer again. Buffers stamped wholly inside the
  silence already sent are dropped and the fill goes on until audio
  reaches past it, so the timeline never steps back. Only such buffers
  that keep coming, with no pause between them, for over 200 ms restart
  the stream (a clock that disagrees); ones that come now and then while
  loopback pauses are dropped and restart nothing.
- Another output device: the host follows the default device. A switch in
  Sound settings, a headset plugged in, or the device going away or being
  disabled reopens the capture on the new default at once (Windows tells
  the host; it also checks once a second). The next packet carries the
  restart flag, so the viewer resyncs.
- No output device at all: nothing can be captured, so the host sends
  silence on its own clock. The connection and the sound stream stay up,
  and the first device that appears is used (at once when Windows reports
  it, otherwise within 2 s).
- The host never changes the volume, mutes or takes a device exclusively.
  Volume and mute on the viewer side are the viewer's.
- Unlike the macOS host, the bit rate does not adapt and no share of the
  video bit rate is set aside for sound (there is no ABR on this host
  yet). 128 kbit/s is about 0.13 Mbit/s next to 25 Mbit/s of video.
- `--no-audio`: the ACK leaves out 0x80 and requests are ignored, counted
  in the stats line's `audio_ignored` and not logged.
- `--audio-probe N` checks the sound path without a viewer, for N seconds
  (1 to 600): loopback (or silence with no device) through Opus and MRA1 v2
  over UDP on 127.0.0.1 into the viewer's own parser and jitter buffer
  (`../windows-client/audio_jitter.hpp`), which decodes it. A
  `probe.audio tick` line each second shows the captured level, packets
  sent and received, the decoded level, loss, late packets, underruns,
  concealed frames, decode errors and device changes. It ends with
  `probe.audio result=ok` (exit 0: every packet sent came back, parsed and
  decoded, and `ts_back=0`: no packet without the restart flag stamped at
  or before the one ahead of it) or `result=FAIL` (exit 1; 3 if it could not start). It needs no
  password and opens nothing on the network. `send_gap_max_ms` is the
  longest time between two packets sent.
- `--audio-probe-keepalive-fault FROM-TO` (with `--audio-probe N`, TO at
  most N): from second FROM to second TO the silent stream acts as broken
  and loopback as a real card's without it (silent buffers are dropped, as
  nothing comes while nothing plays), so the probe shows the stream
  released, the gap filled, sound joining and the stream back. The
  result then also needs the stream lost at least once, running again at
  the end, silence filled and no gap between packets over 100 ms
  (`keepalive_fault=ok`). For tests only; the host never sets it.

Log lines: `audio.ready`, `audio.request` (one line a second at most with
the start, moved, stop and not_opus requests since the last and the last
one's details; the pointer's thread only counts them),
`audio.start viewer=... gen=...`, `audio.stop reason=viewer|timeout|session`
(the first change in a second; the rest are counted into one
`audio.folded start=... moved=... stop=... now=on|off` line a second later),
`audio.capture open device="..." mix=...`,
`audio.device_changed reason=... from="..." to="..."`, `audio.no_device`,
`audio.capture FAIL`, `audio.keepalive FAIL|open|lost`, `audio.gap_fill`,
and every 5 s while sound is sent an `audio.levels` line (device, captured
level, Opus kbit/s, packets, silent blocks, glitches, device changes,
whether the silent stream runs, how often it was lost or failed to open,
silence filled while loopback was quiet and captured frames dropped as
already filled).

## Clipboard and files (H5)

The host answers the viewer's clipboard connection (first frame 0x30) and
file connection (first frame 0x50) the way the macOS host does, on the
existing wire: no new message or cap. Logs carry sizes and counts, never
text or file names.

- Text, both ways: CLIPBOARD_TEXT (0x31), UTF-8, at most 60 KiB, no
  line-end conversion. Text the viewer sent is not sent back, and the text
  already on the clipboard when the viewer connects is not sent.
- Viewer to host, paste: the files stage in
  `%LOCALAPPDATA%\JerisLinkHost\incoming\t<id>-<tick>\files` and the
  clipboard gets them as a file copy (CF_HDROP, "Preferred DropEffect"
  copy), so Ctrl+V in Explorer pastes them. The last paste stays until the
  next one; staging this host made (see the ledger below) older than a
  day goes when the host first stages.
- Viewer to host, send (a drop on the viewer, or Send to on the viewer
  PC): the files stage in `Downloads\JerisLink\.jlstaging` (hidden, the
  same volume) and move into `Downloads\JerisLink`, `name (2).ext` on a
  clash, then the user's own Explorer shows the folder. REVEAL shows it
  again. The host never opens it itself: it opens the folder again by its
  path without following a link, as the user, and only if it is still the
  very folder the send landed in (same volume and file id) asks the
  desktop's Explorer (the shell's own window, through ShellWindows) to
  explore it, holding the folder meanwhile so that neither it nor a folder
  above it can be renamed or replaced. A link, a file, another folder or
  nothing at that path is refused (`file.send_open=` and
  `file.reveal=refused reason=link|not_folder|other_folder|missing`).
  Explorer is asked only when the desktop shell's process runs as the
  host's user, in the host's session, and not elevated (not High
  integrity, no administrators group enabled), and only while the desktop
  window still belongs to that very process; otherwise the open and
  REVEAL are skipped (`file.send_open=skipped` and `file.reveal=skipped
  reason=shell_elevated|shell_unverified`) and the files stay where they
  landed. On the built-in Administrator (Explorer at High) that is
  always the case. The viewer is not told (no new message or cap).
- Host to viewer, Explorer copy: copying files in Explorer announces them
  (OFFER purpose=announce and one ENTRY per item, no data). Bytes move
  only when the viewer PC pastes, read in order with a SHA-256 per file.
  A file is served only if it is still the file that was copied (volume,
  file id, size); links and junctions in a copy are skipped, never walked.
- Host to viewer, Send to: `JerisLinkHost.exe --install-send-to` (once,
  as the user) puts "JerisLink" in Explorer's Send to menu. Send to starts
  `JerisLinkHost.exe --send-to <files>` (not elevated), which asks the
  running host over `\\.\pipe\JerisLinkHost.SendTo.<user SID>.<session>`;
  the host pushes the files to the newest live viewer whose file session
  said `push_service`, one push at a time, and the client shows a dialog
  only when nothing was sent. Plain files only: a folder or a link is
  refused.
- Every file action runs with the user's own unelevated rights, through
  one user context (`host_user_context.hpp`): the host impersonates a
  token it makes from its own, admin groups deny-only, no privilege but
  SeChangeNotifyPrivilege, Medium integrity, the user as owner. Opening,
  making, renaming and deleting files is then checked against the user's
  rights below the folder it starts from too, and what lands belongs to
  the user. If that token cannot be made or entered, the file action
  fails; it never runs with the host's own rights.
  `files.user_context token=linked|filtered|none` at start says which:
  linked (elevated through UAC: the groups of the user's linked token),
  filtered (no linked token: the built-in Administrator, UAC off, or not
  elevated; made the same way from the host's own token), none (file
  actions refused).
- No-follow primitives (`host_fs_win.cpp`): below the user's folder, each
  name is opened relative to an open folder handle with
  FILE_OPEN_REPARSE_POINT, so a junction, symlink or mount point is
  refused or deleted as itself, never followed. A full path the user chose
  (an Explorer copy, a Send to item) is walked the same way from its drive
  or share root: a reparse point anywhere on the way is refused (a
  OneDrive placeholder folder too), and an announced file is served only
  if it opens, that way, as the same file. Names from the viewer go
  through the viewer's own rules (`../windows-client/file_path_safety.hpp`:
  no `..`, no absolute path or drive, no `\`, no `:` so no alternate data
  stream, no CON, NUL, COM1 and the rest). Nothing is written over an
  existing name: files are created new and renames never replace. Every
  landed file gets Mark of the Web (`Zone.Identifier`, ZoneId=3).
- Staging is held open while in use with no delete sharing, so nothing
  can rename it away and put another folder under its name, and it is
  removed only through that handle (cancel, failure, the paste before the
  kept one). Each staging folder the host makes goes into a ledger next to
  it (`.jlledger-<16 hex from the key>`, hidden: name, volume, file id,
  time and an HMAC-SHA256 of those and of the ledger's own folder). The
  key is the host's: the elevated host keeps it in
  `HKLM\SOFTWARE\JerisLinkHost\Ledger` (value `Key`) and uses it only
  while that key is owned by Administrators or SYSTEM, its DACL allows
  nobody else (deny entries aside), and the user context cannot open it
  at all; otherwise (not elevated, or the key is not as it must be) the
  key is this run's own. Hosts load the key one at a time (a machine-wide
  mutex, `Global\JerisLinkHost.LedgerKey:SOFTWARE/JerisLinkHost/Ledger`,
  owned by Administrators with a DACL of Administrators and SYSTEM only):
  the first to find no value writes one and reads it back, every other
  host reads that value, and each uses what the registry holds, so two
  hosts started at once (before either has the port) sign with the same
  key. A mutex under that name made by anybody else is not waited on, and
  one still held after 10 s is given up on: the key is then this run's
  own. `files.ledger_key=machine|run [made=first] [why=...]` at start says
  which (`made=first`: this host wrote the machine key;
  `why=untrusted_owner|untrusted_dacl|lock_untrusted_owner|lock_untrusted_dacl|lock_timeout|open err=...`).
  With a run key nothing is written to a ledger and no ledger is read or
  changed (`file.ledger=kept reason=run_key`): the lines signed with the
  machine key stay as they are, and what they list is swept once the
  machine key is back; staging of that run is still removed through its
  handle, and one a crash leaves behind is not swept. A line
  that does not verify (written or edited by a program, copied from
  another ledger, signed with another key, or of r2's unsigned format) is
  dropped without anything being opened for it. When the host first
  stages, it removes only what a verified line lists that still opens,
  without following a link, as the very folder recorded (same volume and
  file id), is older than a day and is not the kept paste; a line whose
  name is gone or is now another folder or a link is dropped and the
  folder left alone. A folder the ledger does not list is never removed.
  The ledger itself is used only as the very file the host made for this
  folder. It is made under a temporary name with a first line of its own
  (`jlledger2`, the file's own volume and file id, and an HMAC-SHA256 with
  the key over those and the folder's) and renamed into place, never over
  anything there; before every append or rewrite the host opens it, holds
  it (read sharing only) and checks that line against the file it has
  open. A link, a folder, a file being deleted, a file with a second name
  (a hard link, which would let the host write into another file), or a
  file whose first line does not fit (a plain file put under the name, a
  byte copy of the ledger, another folder's ledger moved here) is refused
  and left exactly as it is
  (`file.ledger=refused reason=link|folder|deleting|links|other_file`),
  and then nothing is staged. The r3 ledger (`.jlledger`) is no longer
  read: its staging folders stay until removed by hand.
- The clipboard is opened with the host's own message-only window
  (class `JerisLinkHostClipboard`, on one thread), so after
  EmptyClipboard the host's window owns what it writes.
- The Send to pipe checks both ends. The host makes the pipe owned by
  Administrators and takes a request only when the client is in the
  host's session (as Windows reports it for the pipe, and in the client's
  token) and its token's user is the host's user; anything else gets
  `not_trusted` and `sendto.refused reason=client`. `--send-to` talks only
  to a pipe in its own session, owned by Administrators or SYSTEM (an
  unelevated program cannot make that, so not one that took the name
  first) whose server process runs this very exe.

Limits in H5:

- The viewer holds Ctrl+V for a Windows host (HOST_INFO said Windows; a
  Mac host keeps Cmd+V): with new files on the viewer PC's clipboard it
  uploads them (kPaste), and once the host has set CF_HDROP it sends the
  Ctrl+V on, within 3 s, else its chip says "Ready, press Ctrl+V again".
  A Ctrl+V with new files is eaten while a transfer runs. Text Ctrl+V,
  Ctrl+V with Shift, Alt or Win as well (Ctrl+Shift+V, Ctrl+Alt+V for
  AltGr, Ctrl+Win+V), Win+V, Shift+Insert and right-click Paste are never
  held and go through as they are, also while a paste is held or a
  transfer runs, so a file paste does not start from those. While a press
  is held or refused, only that press's repeats and key-up and a new
  Ctrl+V are eaten: Ctrl let go and then a plain V, or Win+V, goes
  through. That rule is for a Windows host only: for a Mac host every V
  press is eaten while a Cmd+V is held or refused, as before H5. No host
  change.
- H7a: the host can also run as a Windows service (USAGE.md 2a): the
  service (LocalSystem, session 0, never listens) keeps one agent, the
  host itself as SYSTEM, in the console session, and starts a new one on
  a logon, logoff or user switch. The agent's file actions run as the
  user logged on there (SessionContext: that user's token from Windows,
  checked again before each action, refused once another logon has the
  session). The service refuses an exe in a folder anyone but SYSTEM,
  Administrators and TrustedInstaller may change. Still on
  WinSta0\Default only in H7a. H7b: the agent's capture and input threads
  follow the input desktop (OpenInputDesktop, SetThreadDesktop) onto the
  UAC prompt, the lock screen and the sign-in screen (desktop_gate_win.hpp,
  follow mode; SecureDesktop "pause" keeps the H7a gate). The capture
  thread opens it with GENERIC_ALL, as Microsoft's Desktop Duplication
  sample does (with less, DuplicateOutput was refused on a real adapter
  and the capture fell back to GDI); the input thread with only
  DESKTOP_READOBJECTS, DESKTOP_WRITEOBJECTS and DESKTOP_JOURNALPLAYBACK;
  neither with DF_ALLOWOTHERACCOUNTHOOK. JerisLinkHostDesktopTest checks
  both, as the user and (CI) as SYSTEM on the lock screen.
- Until H7 the host runs elevated in the user's session, started by hand.
  The user-rights token is made by the host, not taken from Windows (a
  process without SeTcbPrivilege gets the linked token only for
  identification). With the built-in Administrator or UAC off it is
  made from the host's own token (filtered), so file actions there are
  refused what only administrators may do; Explorer itself then runs as
  the user's shell runs (on such an account, High integrity), so a send
  is not opened and REVEAL does nothing there (`reason=shell_elevated`).
- No NOTICE paste_busy: the host does not hold Ctrl+V in Explorer while a
  transfer runs (the macOS host does for Cmd+V in Finder).
- Send to is a console program: a console window may flash briefly.

`stats.files` (once a second, only when a count moved): clipboard
sessions, text sent and received, file sessions and refusals, uploads and
failures, bytes in, announces, pulls, pushes, bytes out, Send to requests.
Other lines: `clipboard.session=open|closed`, `clipboard.tx|rx bytes=...`,
`file.session=open|closed|refused`, `file.upload=accepted|done|failed|
cancelled|rejected`, `file.announce`, `file.pull`, `file.push`,
`file.push_route`, `file.stage` (`swept where=... removed=... dropped=...
unverified=... failed=...`, `refused reason=user_may_not_write`,
`cleanup_failed`), `file.ledger` (`refused [where=...] reason=...`,
`kept where=... reason=run_key|none_key`, `failed transfer=...`),
`file.send_open=ok|skipped reason=shell_...|<reason>`,
`file.reveal=ok|unknown|none|skipped|refused reason=...`,
`file.open_folder=failed step=... hr=...` (`step=shell_changed`: the
desktop shell is no longer the process that was checked),
`files.user_context`, `files.ledger_key`, `sendto.pipe=on|off`,
`sendto.request items=... result=...`, `sendto.refused reason=client`.

## Build

```
cmake -S . -B build -A x64
cmake --build build --config Release
build\Release\JerisLinkHostTest.exe
build\Release\JerisLinkHostAuthTest.exe ..\protocol\auth_vectors.json
build\Release\JerisLinkHostFileTest.exe
build\Release\JerisLinkHost.exe --audio-probe 3
```

The build compiles the vendored libopus (`../third_party/opus`) the same
way the viewer does.

`JerisLinkHostFileTest` (H5) runs the upload receiver (paste and send,
bad names, folded duplicates, wrong hash, cancel, a takeover at landing),
the announcer (in-order reads, a gap, a file that grew or is gone) and
the Send to broker and sender (no viewer, old viewer, busy, takeover,
timeout) against an in-memory disk. On Windows it then works in a fresh
folder under `%TEMP%` with the clipboard and Explorer injected: names the
rules refuse, a junction refused by the primitives and skipped by an
Explorer copy, no write or rename over an existing name, a paste and two
sends (`r (2).txt`), Mark of the Web, a junction planted as the send
staging refused, a file swapped after the copy not served, Send to items
(a folder, a junction, a relative or missing path refused), and BCrypt
SHA-256. With the very user context the host uses (never the process's
own token; it checks the kind against the process's elevation type and,
inside it, no administrator, Medium at most, no privilege but
SeChangeNotifyPrivilege): a send into a folder only administrators may
add to is refused and what lands belongs to the user; staging cannot be
renamed away while held and goes through its handle; the ledger sweep
removes only its own folder, leaving one put under the name, a junction,
a folder it never recorded, and the folders of lines it did not sign for
this ledger with its key (a made-up mac, an unsigned line, another key,
a line moved from another ledger); a hard-linked ledger is refused and
its other file left as it was; a plain file, a byte copy of the ledger,
another folder's ledger or a folder under the ledger's name is refused
by the sweep and by staging, keeps every byte and its file id, and the
real ledger renamed back is used again; with a run key or no key the
machine key's ledger is left byte for byte and no ledger is made, and
the machine key sweeps it later; the key's owner and DACL are checked
(SDDL cases, and elevated, real keys under a scratch
`HKLM\SOFTWARE\JerisLinkHostTest\<pid>` that the test removes: a key
readable by Users or Everyone, owned by the user, or widened after it was
made is not used and its value is not written or changed); elevated, the
first use of a key loaded at once by 6 threads and 3 processes of the
test (12 rounds, under `HKLM\SOFTWARE\JerisLinkHostTest\<pid>-race`,
removed) has one writer and every one of them gets the value the
registry holds; a held key mutex times out to a run key and a mutex
Everyone may use is not waited on, neither writing the key; elevated, the
ledger key is the machine's and the user context cannot open it; the
shell check (no token, another user or session: unverified; elevated:
elevated; the desktop shell as the host asks, never yes while
impersonating) and a skipped send and REVEAL (the file lands, nothing is
opened); a send folder is shown only while
it is that folder and held (swapped for a junction, a file or another
folder, or gone: refused); a junction anywhere on a copied path or Send
to item is refused, also when swapped in after the copy; a file only
administrators may read is refused; the Send to pipe answers only a
client it trusts and the client refuses a pipe the user owns. Elevated,
the test writes the host's own ledger key in
`HKLM\SOFTWARE\JerisLinkHost\Ledger` if there is none yet. The clipboard
owner window is checked without touching the clipboard. `--clipboard`
checks the real clipboard and puts the text back; CI runs it on the
runner's own clipboard: the host's window owns its writes, a write's
sequence number read before `CloseClipboard` is the clipboard's number
after it (a text write sets `CF_LOCALE`, `CF_TEXT` and `CF_OEMTEXT`
itself, so the close adds none), and an undo takes back only the
host's own unchanged write, with the text read in that write's own
`OpenClipboard`. By hand:
`--reveal` lands three sends and lists the shell's windows: one the host's
own way (opened and revealed only when the desktop shell is fit, else
both skipped and no window), one told another process than the shell
(`step=shell_changed`, no window), and one told the desktop shell's own
pid (the folder's window must be explorer.exe's; it closes it), `--keep`
leaves the test folder, `--pipe-raw <pipe> <path>` and `--ask-host <pipe>
<path>` send one request (from another session, the running host must
answer `not_trusted`). The portable part builds and runs on Linux:

```
c++ -std=c++20 -o host_file_test host_file_test.cpp && ./host_file_test
```

`JerisLinkHostTest` checks the wire formats against the viewer's own
parsers (`../windows-client/video_receiver.hpp`, `h264_nal_summary.hpp`,
`host_info.hpp`, H4: `audio_jitter.hpp`) and key codes (`keymap.hpp`),
input decoding, pointer mapping, the colour values, (H4) the sound: MRA1
v2 against the viewer's parser, a tone in uneven blocks through the Opus
pipeline into the viewer's jitter buffer (level and channels kept, no
loss), the restart flag, silence, sample format conversion, the 0x45
request and its timeout, and the silence clock, (2026-11-29) the capture
pipeline's one-frame hand-off (`frame_slot.hpp`: newest wins, buffers
swapped round, a producer and a consumer on two threads, the takeover
rule, the still-desktop repeat for a new session, the capture thread's stop
ending a pacing wait and a readback poll within 500 ms) and the percentile its
stats use, `--capture-output` (`capture_output.hpp`: what it takes,
which output it picks on a two-display list, the `dda.no_output` text,
the pin: output removed and another in its index, reordered, plugged back,
the same name on another adapter, (2026-11-30) the same name and adapter
showing another monitor, on no monitor or cloned),
the DXGI error names and the wait before capture opens again, (H6) the
network quality: the 0x41/0x42 wire against the viewer's own encoders
(`jl::encodeNack`, `jl::encodeReceiverReport`), the resent copy (flag
0x04, byte for byte), the cache (age, frame and byte limits, sessions),
the repair budget, the repair queue (2048 packets and 2 MiB at most,
250 ms age at dequeue, a sender stalled for 10 s), the refusal asked
again after the pacer's wait (the repair and the session's waiting ones
dropped, another session's kept; a held NACK drops them too), the RTT
trend at under 35 fps (flat climbs; zero, not echoed, rising, falling
and a new session do not), the audio reserve, the pace rate and the ACK flags,
the viewer's ABR golden trace (`kAbrGolden`) on the shared controller and
through the host's own report path, the session reset and the
send-cadence slope gate, the test link, and three loopbacks through the
viewer's own receiver (`video_receiver.hpp`, strict recovery with NACK)
on a simulated link: chosen packets lost (one, a frame's tail, a whole
frame, a repair lost too, two in a row) all repaired, with no keyframe
asked for after the first and no loss left (with the host's NACK off,
the same losses end in keyframe requests), 3% random loss over 600
frames, and an 8 Mbit/s limit for 10 s where ABR steps down and then
back up to the ceiling; and, with the viewer's ping and the host's echo
on the simulated path, zero loss with a delay that only grows (no climb
at 60 or 30 fps) and a 12 Mbit/s bottleneck that queues without loss
(ABR steps down on the delay, the queue drains, at 60/60, 30/60 and
30/30 fps). On Windows it also runs a loopback through the
real MF encoder and (H6) a live rate change on it (16 to 4 Mbit/s, no IDR,
smaller P-frames). It injects no input and opens no sound
device.

The `windows-host` workflow runs `--video-bench` and `--probe` with
`--capture dda` on the GitHub runner. It skips a DDA step only when the
host says DDA cannot run there: exit 2, capture never opened, and one
`capture FAIL` line that is `dda.no_output` with no output at all,
`hr=0x887a0004 (unsupported)`, or a duplicate refused with
`access_denied` or `session_disconnected`. Any other non-zero exit fails
the step (`.github/scripts/windows-host-dda-ci.psm1`, tested by
`windows-host-dda-ci.test.ps1` in the same workflow).

`JerisLinkHostAuthTest` (H3) checks the password exchange against
`../protocol/auth_vectors.json`, CNG against the portable HMAC, the
lockout, blacklist, whitelist and takeover rules, the UDP tags and replay
window, the settings texts, and the viewer's own client code
(`../windows-client/conn_auth.hpp`) against this host over loopback. On
Windows it also runs the registry store under
`HKCU\Software\JerisTest\<unique>` (never HKLM) and deletes it. It also
builds and runs on Linux (the portable parts):

```
c++ -std=c++20 -I. -I.. -o auth_test auth_test.cpp && ./auth_test ../protocol/auth_vectors.json
```
