# Replay recorder and offline analysis

Answers three questions from one recording made on a Mac host, before anything
is built into the viewer or the host:

1. **Window drag.** If the viewer moved a dragged window itself, from the mouse
   it already knows, how far would it be from where the host puts the window?
2. **Typing.** If the viewer drew a typed character before the host's picture
   arrives, how often would it be right, and how often wrong?
3. **Small updates.** How many typing updates would fit in a few KB, lossless,
   instead of waiting for the video encoder?

Test tools only: nothing here is built into the product, and nothing here
changes the host, the viewer or the protocol.

| Path | What it is |
| --- | --- |
| `recorder/` | Mac app (AppKit, ScreenCaptureKit, no dependencies) that shows the test scenes and records them. `build.sh` builds and signs it. |
| `typing.json` | The three typing documents: English, code, terminal, 500 keys each. |
| `analyze/run.mjs` | Reads one recording and prints the results (Node 20+, no dependencies). |
| `test/` | Self-tests on made-up recordings with known answers. |

## What the recorder records, and what it does not

- The picture holds only the recorder's own windows: the capture filter
  includes this app alone, over a full-screen backdrop the app draws. Other
  windows, the menu bar, the Dock, notifications and the pointer are not in it.
  Four colour patches on the backdrop are checked on the first frame; if they
  are not where they should be, the recording stops and its folder is removed.
- It does not listen to the keyboard. The typing scenes change the text of
  their own text view from `typing.json`, and the recorder writes down the time
  of each change. No event tap, no Accessibility, no Input Monitoring.
- While a drag is recorded it reads the pointer's position and the left button
  a thousand times a second, and the frame of its own test window.
- It needs one permission, Screen Recording, and asks for it only when its
  button is pressed. It has no network code.
- Recordings go to `recordings/` next to the app: readable by the user only,
  left out of Time Machine, removed with the app's own button. They stay on
  that Mac; only the numbers `run.mjs` prints leave it.

## Build and record

```
SIGN_IDENTITY="<codesigning identity>" personal/tools/replay/recorder/build.sh <output folder>
```

Without `SIGN_IDENTITY` the app is signed ad hoc, and macOS then asks for the
permission again after every build. Open the app from Finder, allow Screen
Recording, make the 5-second trial, then the recording: about 2 minutes by hand
(20 window drags, 20 seconds of scrolling) and about 5 minutes that run by
themselves (typing, filter switches).

```
node personal/tools/replay/analyze/run.mjs <recordings/yyyyMMdd-HHmmss>
```

## Measures and pass lines

Written before any recording was made. "px" is a pixel of the recorded picture,
which has the size of the host's video (3840 wide on a 4K-class screen).
Percentiles are nearest rank. When the data a verdict needs is missing, the
verdict is "cannot tell", never "pass".

### Window drag

The viewer would draw the window at *mouse + grab offset*, where the offset is
the window's place minus the mouse's when the button went down. The window's
true place is read from the picture (the centre of a magenta square in the
window), not from the window list.

- **Error.** The host's picture is always a little late, and that delay is not a
  prediction error, so each frame is compared with the prediction for the mouse
  *L* ms earlier. *L* is one number for the whole recording, 0–50 ms, the one
  with the smallest mean error. The mouse stands still from the release on. The
  title bar cannot go above the menu bar, and the prediction knows that. Frames
  from the first movement to the release plus *L* count. The error without *L*,
  and without the menu-bar rule, is printed too.
- **Bounce.** After the release and 250 ms of rest, the window is more than 4 px
  from the prediction.
- **Pass:** error p95 ≤ 4 px, and at most 1 bounce per 20 drags. Fewer than 20
  drags: cannot tell.
- Also printed, no pass line: how much of the window's own picture changes when
  it moves (title bar and content apart), because a viewer would move the
  picture it has.

Limits: the test window cannot be resized, so macOS never tiles it on release,
and the backdrop is a still picture.

**Filter switch.** To show what is behind the window, the host would take the
window out of its capture when the drag starts. Time from asking for the new
filter to the callback of the first frame without the window. **Pass:** p95 ≤ 50 ms
over 20 switches. Putting it back is printed too. The recorder's filter includes
one app; a host's filter would exclude one window, which may differ.

### Typing

A model of a viewer that draws ahead, replayed key by key. At each key it knows
only the frames shown at least one round trip earlier (100 ms; 50 and 150 are
printed too), where the caret was in them, and which keys are still on the way.

- It draws a character with the picture of the same character from an earlier
  frame, at the predicted caret, in its own colours, and moves the rest of the
  line to the right. It starts every document knowing no characters, and learns
  one from each frame in which the caret moved right by no more than the line is
  high.
- It draws nothing for Return, Tab, Backspace and arrows, for a character it has
  not seen, for a closing bracket or quote with text right after the caret, less
  than 1.5 line heights from the right edge of the text field, or while the place
  of the caret is unknown because such a key is still on the way.
- It hides its guesses until 2 in a row were right (1 and 3 are printed too), and
  starts again after a wrong guess, Return, Tab or an arrow.
- **Right:** the drawn character looks like the real one (cosine similarity of
  the ink ≥ 0.80, up to 1 px aside), so does the rest of the line, and the caret
  is within 2 px. A space is right when its cell is blank. Right shape in another
  colour (off by more than 64 of 255) is counted apart, neither right nor wrong.
- **Hit rate:** right and shown, of all keys. **Wrong rate:** wrong and shown, of
  all keys. A key that changes nothing is known to have done so after 50 ms.
- **Pass:** hit rate ≥ 60 % and wrong rate ≤ 1 %, in each of the three documents.
- A key whose change is not on the screen before the next key is unusable; more
  than 2 % of them: cannot tell.

Limits: the caret's place is exact here, a real host would have to ask the app
through Accessibility. The code editor and the terminal are imitations (keyword
colours, auto-indent, auto-closed brackets; output, Tab completion, a password
prompt without echo). No input method, no autocorrect.

### Small updates

For the frame that shows each key (the first one with the caret at its new
place): the areas macOS reports as changed (`dirtyRects`, overlaps once), as RGB,
zlib level 1, plus 16 bytes per area.

- **Pass:** ≤ 8 KB (8192 bytes) in at least 80 % of these frames, and in at least
  80 % of all changed frames while typing.
- The same with each area trimmed to the pixels that really changed is printed
  too: if only that passes, the host would have to trim.
- The reported areas must cover the pixels that really changed (≥ 99 %);
  otherwise: cannot tell.

For every scene the share of the picture reported as changed is printed (median,
p95), and for scrolling also how much of the view was already on the screen.

## Format

A recording is a folder. Times (`t`) are microseconds from its start. Places in
events are points, origin top left; places in frames are px. `meta.json` has
`scale` (px per point).

- `meta.json`: `format` (1), `kind` (`capture` or `selftest`), `stream`
  `[width, height]`, `scale`, `menuBar` (bottom edge), `mark` (side of the
  magenta square), `title` (height of the test window's title bar), `caret`
  (colour, `[r, g, b]`) and `caretWidth`, all lengths in points; `macos`,
  `display`, `scenes` (name, complete, frames), `complete`.
- `<scene>.events.jsonl`, one object per line, `e` says what:
  `mouse` (`x`, `y`, `down`), `window` (`x`, `y`, `w`, `h`), `target` (`n`, box),
  `key` (`n`, `key`, `before` and `after` caret `[x, y, h]`, `field`
  `[x, y, w, h]`: where text can be, with plain background left of it),
  `scroll` (`y`, `view` height), `filter` (`n`, `window`: whether the window
  should be in the picture).
- `<scene>.frames.jsonl`: `t` (shown), `cb` (callback), `dirty` (reported areas),
  `boxes` (`[x, y, w, h, offset, length]`: what changed since the last stored
  frame), `stored` (false: pixels left out; scrolling keeps every 4th frame).
- `<scene>.pixels`: the boxes, BGRA, each its own zlib stream. Applying them in
  order gives every stored picture back exactly.

Scenes: `drag`, `scroll`, `typing-english`, `typing-code`, `typing-terminal`,
`filter`.

## Self-tests

```
node --test personal/tools/replay/test/*.test.mjs
```

The recorder's own self-test draws the real test views off screen on a made-up
clock and writes a recording in the same format. It never uses ScreenCaptureKit,
never asks for a permission and shows nothing:

```
"<output folder>/JerisLink Replay Recorder.app/Contents/MacOS/recorder" --self-test <new folder>
node personal/tools/replay/test/selftest-check.mjs <new folder>
```

It proves the format, the text views, the drawing and the analysis together. It
does not prove the capture itself: the 5-second trial does that.
