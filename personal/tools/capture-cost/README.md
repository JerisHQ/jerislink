# Capture cost

A stand-alone test program for a Mac. It answers two questions before anything
is built into the host:

- **A. Two layers.** For a window drag that the viewer draws itself, the host
  has to capture the dragged window and the desktop *without* that window at
  the same time. How long after the request are both there, and does the
  picture rate suffer?
- **B. Small updates.** To send a small change as pixels instead of waiting for
  the video encoder, the host has to read the changed areas, grow them, trim
  them to what really changed and compress that. How long does that take?

It does not use, change or talk to the host, the viewer or the protocol, and it
is in no release. It shows and captures windows it draws itself.

## The rules

Written before the first measurement and not changed after it. Anything looked
at beyond them is reported apart and changes no verdict.

### Where

- GitHub's Apple silicon runner (`macos-latest`) decides. The Intel runner
  (`macos-26-intel`) runs the same program and is only reported. If no Apple
  silicon run completes, the verdicts are "cannot tell".
- On a display of 3840x2160 pixels at 60 Hz, HiDPI (1920x1080 points), added by
  the program, because the runner's own is small. 1920x1080 pixels without
  HiDPI is run as well and is only reported.
- The first run of the finished program with all its samples counts. A run that
  breaks off, or whose own checks fail, does not count and is listed with the
  reason. Later runs are repeats: listed, and they replace nothing.
- These are virtual machines. A pass means that it is worth asking to measure
  on a real Mac. It does not mean that a real Mac passes.

### A. Two layers

The picture as it is today is one capture of the whole display, set up like the
host's: 60 pictures a second, `420v`, queue depth 3, full size. Something moves
in the window and on the desktop in every refresh, so that both layers always
have new pictures.

Two ways to get to two layers. Each has its own verdict:

- **Cold**: nothing is prepared. The clock starts before the list of windows is
  asked for. The running capture changes its filter to "without the window",
  and a second capture, of the window alone, starts.
- **Prepared**: the list, the filter and the running capture of the window are
  there before the clock starts, as if the host had got ready when the pointer
  came to the title bar. Only the filter changes.

A layer is there when its first good picture has arrived in the program: shown
at or after the request, the desktop seen where the window was (desktop layer),
the window's mark seen (window layer).

| | |
|---|---|
| Time samples | 100 requests for each way, taking turns, with the window in another place and a random pause before each |
| Time value | from the request to the later one of the two layers. Not there after 2 s counts as 2000 ms |
| **Time line** | **p95 ≤ 50 ms** (nearest rank) |
| Rate samples | 12 rounds. Each has 4 s of every state, in changing order: one picture; one picture with the window's capture running (prepared); two layers |
| Rate value | drop of a round = 1 − pictures a second in the state / pictures a second of the one picture in the same round. Of two layers, the slower one counts |
| **Rate line** | **mean drop ≤ 5 %** |
| Cannot tell (rate) | the 95 % interval of the mean drop (Student's t over the 12 rounds) has 5 % inside it, or the one picture alone does not reach 54 pictures a second |

Cold has to hold the rate line with two layers. Prepared has to hold it with
two layers and also with one picture and the window's capture running. A way
passes when it holds both lines, fails when it misses one, and is "cannot tell"
otherwise. **A passes when at least one of the two ways passes on its own**: the
host needs only one.

Encoding and sending the second layer are not in these numbers.

### B. Small updates

The program types 500 characters into a window of its own. Each one redraws an
area of 1600x300 pixels, as large as the areas macOS reported for typing in an
earlier recording (260 000 to 480 000 pixels), while only the character and the
caret change. A second capture delivers the display as `BGRA`, because lossless
pixels cannot come from the host's `420v`; the capture of A keeps running.

For every picture, one after the other on the thread that receives it:

1. **grow**: the areas macOS reports, 3 pixels larger on each side, inside the
   picture, those that overlap made one;
2. **read**: copy these areas from the picture into memory;
3. **trim**: compare them with the previous picture, find the smallest box in
   each that holds every change, and keep that box for the next comparison;
4. **pack**: the boxes as RGB through zlib, level 1.

| | |
|---|---|
| Samples | every picture in which something changed. Fewer than 400: cannot tell |
| Value | from the start of step 1 to the end of step 4 |
| **Line** | **p95 ≤ 5 ms** (nearest rank) |
| Cannot tell | also when the areas macOS reports have a median below 260 000 pixels: the test would be too easy |

After the clock stops, the whole picture is compared with the kept one. Pixels
that were missed are counted and reported.

If macOS does not let the program capture, it says so and tries no other way:
A is "cannot tell" and B uses made-up pictures of the same size, with the same
areas. The made-up pictures are always run as well and are otherwise only
reported.

The time macOS needs to deliver the picture, and sending and drawing the
update, are not in these numbers.

## Running it

The [workflow](../../../.github/workflows/capture-cost.yml) builds and runs it
on GitHub's runners for every change in this folder. By hand, on macOS 14 or
newer:

```sh
personal/tools/capture-cost/build.sh /tmp/capture-cost
/tmp/capture-cost/trim-test && /tmp/capture-cost/shots-test && /tmp/capture-cost/capture-cost self-test
/tmp/capture-cost/capture-cost 3840 2160 1 | tee /tmp/run.jsonl   # quick as 4th argument: a few samples
node personal/tools/capture-cost/judge.mjs /tmp/run.jsonl
```

It covers the whole main display for about seven minutes, on a display that it
adds and makes the main one, and captures it. Nothing it captures is written to
disk: the output is times, counts and sizes. It never asks for the permission
to record the screen. Without it, it says so and runs only the made-up
pictures.

| File | |
|---|---|
| `capture-cost.m` | the display, the windows, the captures; prints one JSON object a line |
| `shots.h`, `shots.c` | when a layer was there, and the 2 s for the whole request |
| `trim.h`, `trim.c` | grow, read, trim, pack |
| `judge.mjs` | the lines above, applied to that output; prints Markdown |
| `test/` | tests of the trimming and the arrival times (C) and of the verdicts (Node) |
