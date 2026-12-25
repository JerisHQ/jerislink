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
at beyond them is reported apart and changes no verdict. One change came later,
in how B reads and what it counts, and after its first run a correction of the
part with a window behind. Neither changed a line:
[what is new in B](#what-is-new-in-b). Each was written before the first
measurement with it.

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
   picture, and of each only what no earlier one has: nothing is read twice, and
   nothing that is in no area;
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
that were missed are counted, in every picture. One missed pixel is a fail,
however fast it was.

If macOS does not let the program capture, it says so and tries no other way:
A is "cannot tell" and B uses made-up pictures of the same size, with the same
areas. The made-up pictures are always run as well and are otherwise only
reported.

The time macOS needs to deliver the picture, and sending and drawing the
update, are not in these numbers.

#### With a window behind

On a real Mac something else is often drawn at the same time, and macOS reports
it although no pixel of it changes. So at 3840x2160 the program types 1000 more
characters, with a second window behind the text that macOS has to draw again in
every screen refresh and that always looks the same. The window with the text is
1600x300 pixels, without a title bar, at 1120, 900; the one behind is 986x1724 at
1912, 148, the size and the place of what macOS reported behind the text on a
real Mac with M4.

Here two ways to grow the areas go through every picture: the one above and the
old one, [with the areas joined](#what-is-new-in-b). Whichever reads a picture
first is slower, probably because it has to bring the pixels in and the other
one finds them there. So they take turns: they change places after every picture
in which something changed, and each is told by the pictures in which it was
first. Only the way above is judged. Its missed pixels count in all pictures.

This part has a verdict of its own, "B with a window behind", by the same rules:
at least 400 samples, p95 ≤ 5 ms, no missed pixel. It is "cannot tell" when the
areas macOS reports have a median below 1 800 000 pixels, because then macOS did
not report the window behind. Neither verdict of B replaces the other, and
there is none for both together.

The same two areas are also run on 500 made-up pictures, both ways, so that they
can be compared even when macOS does not report the window behind. That has no
verdict: these pictures lie in ordinary memory, not where macOS puts its own.

#### What is new in B

Up to commit 1f47f64 areas that overlap became the smallest box that holds them,
and all of that box was read. With the two windows above that is 3 086 320
pixels, for areas that have 1 958 512 and a text that has 480 000.

- **Areas are never joined now.** A box more costs a comparison and nothing else
  until something changes in it. Joining two reads all that is between them. So
  there is no case to look for in which joining is worth it. The one limit is
  room: a picture whose areas would need more than 256 boxes is read the old way,
  and one with more than 256 reported areas ends the run. The output does not say
  that a picture was read the old way; a test with 600 areas goes there, and
  nothing is missed.
- **The old way runs on the same pictures** in the part with a window behind.
  Its numbers are next to the new ones and decide nothing.
- **What is told apart now:** the pixels in the areas that macOS reports, where
  an overlap counts twice, and the pixels that were read. Before, only the first
  number was printed, and it was not what had been read.
- A missed pixel was only reported before. None has been seen so far.

[Run 51732440777](https://github.com/JerisHQ/jerislink/actions/runs/51732440777)
of commit e176157 was the first with this. It showed two mistakes in the test:

- The window behind drew itself again with every character, and macOS did not
  report it in any of 4790 pictures. The part was too easy: "cannot tell". Now two
  layers with the same picture are in that window, and the upper one comes and
  goes in every refresh.
- The old way always came second, and that made it look about twice as fast: p95
  2.5 against 4.9 ms, for the same 1 313 620 pixels in the part without a window
  behind. Its numbers in that run are no comparison. Now the two take turns, and
  without a window behind, where both read the same, only the new way runs.

The numbers of that run were known when this was written. So its verdict on B
stays, and only the part with a window behind was
[decided by another run](#which-runs-decide).

[Run 51735744355](https://github.com/JerisHQ/jerislink/actions/runs/51735744355)
of commit 95381eb is that other one. macOS reported the window behind this time,
without what the text hides of it, and no pixel was missed in 9383 pictures. Each
way over the 500 pictures in which it was first:

| | pixels read | p50 | p95 |
|---|--:|--:|--:|
| each area by itself | 1 958 512 | 4.551 ms | **7.175 ms**, fails |
| areas joined | 3 086 320 | 5.096 ms | 8.212 ms |

So 37 % fewer pixels take 13 % less time (p95), not 37 %. Most of what is left is
reading and comparing the window behind, in which nothing changes.

The lines, the least numbers of samples and all of A are as before.

## Which runs decide

Written down beforehand, for A and for B by itself. `judge.mjs` cannot know
this from an output; it only says whether a run is eligible.

| | decided by | |
|---|---|---|
| A | [run 51496318497](https://github.com/JerisHQ/jerislink/actions/runs/51496318497), the first complete one | fails |
| B, areas joined | [run 51501079537](https://github.com/JerisHQ/jerislink/actions/runs/51501079537), the first complete one of the corrected program, named before it was started | passes, p95 4.783 ms; not repeatable: 3 of 7 |
| B, each area by itself | [run 51732440777](https://github.com/JerisHQ/jerislink/actions/runs/51732440777), the first complete one of commit e176157, named before it was started | passes, p95 4.936 ms; not repeatable: 2 of 3 up to commit 7d9b47e, 4.889 and 6.613 ms in the repeats |
| B with a window behind | [run 51735744355](https://github.com/JerisHQ/jerislink/actions/runs/51735744355), the first complete one of commit 95381eb, named before it was started. In the run above macOS did not report that window: cannot tell | fails, p95 7.175 ms |

Every later run on GitHub is a repeat: it is listed and replaces none of them. So
is what a later run says about A: A is measured as before.

Each of the two verdicts "passes" is what that one run shows, and does not say
that B passes each time. These are the valid measurements at 3840x2160 on
GitHub's Apple silicon, the one that decides first:

- areas joined, up to commit 1f47f64: three of seven are within 5 ms, p95 4.783,
  4.106, 5.815, 6.160, 5.472, 4.847 and 11.301 ms;
- each area by itself, up to commit 7d9b47e: two of three are within 5 ms, p95
  4.936, 4.889 and 6.613 ms.

## The rules on a real Mac

Written before the first measurement on a real Mac and not changed after it.
The rules above stay as they are: the lines (50 ms, 5 %, 54 pictures a second,
5 ms), the numbers of samples and what counts as a complete run. A verdict from
here is told next to the one from GitHub's runner and does not replace it.

**These rules were for one series, with commit 1f47f64, and it is over.** On a
Mac with M4 all three runs counted. A fails: p95 77.0, 75.9 and 75.5 ms prepared,
105.9, 103.6 and 106.0 ms cold; the rate held. B, with the areas joined, fails:
p95 11.2, 11.6 and 11.5 ms, with 3 086 320 pixels read for most pictures. What
the program does since then changes neither verdict. A series with a later commit
is another one: nothing of it has been started, and what decides about the part
[with a window behind](#with-a-window-behind) in three runs has to be written
here before it is.

### What is run

- Three runs, and no more, of the whole program with the option `small`, one after
  the other, on one Mac with Apple silicon that is not a virtual machine. All
  three with the same built program, on the display of 3840x2160 pixels at
  60 Hz, HiDPI, that the program adds.
- `small` changes only the window that B types into: it is 1600x300 pixels and
  has no title bar. The runs on GitHub showed that macOS reports the whole
  window for a character, 1.3 million pixels of the larger one, and not the
  260 000 to 480 000 that B is about. A is the same with and without `small`.
- Nobody is connected to the Mac's screen, through the host or in any other way,
  from before the start of a run until after its end. This holds for the `quick`
  runs too. The host stays as it is.
- `quick` runs come first, to see that the permission and the display work, and
  that everything is as before after a run that ended and after one that was
  stopped by hand. Their numbers count for nothing.
- What else runs on the Mac is written down before the first start, with the
  load that it may cause. Every start waits for the same condition.

### Which runs count

- A run counts when it is complete by the rules above, is one of those
  described here, and nobody was connected during it.
- There are three starts and no fourth; the `quick` runs are not among them.
- **A run that breaks off**, is stopped, or fails a check does not count. It is
  listed with the reason and not made again: fewer than three count, and every
  verdict is "cannot tell".
- **Not at 60 Hz**, or not 3840x2160 HiDPI: the run does not count, and no other
  is started before the reason is known.
- **The one picture alone does not reach 54 pictures a second**: the run counts,
  is not made again, and its rate is "cannot tell", as above. Its time can still
  miss the line.
- **Stopped by hand:** who stopped it, when and why is written down before the
  next start. A run is not stopped because of its numbers: nobody sees them.
- Whether a run counts is found out and written down before its numbers are
  looked at. From the start on its output stays closed: its hash is written down
  first, then whether it counts, and nobody reads it in between. The numbers of
  all starts are shown together, after the third or when the series is closed.
- When they are shown, what was measured in the starts that do not count is
  listed too, also when they were stopped, and without a verdict.
- `judge.mjs --counts` checks only the file: complete, on such a Mac, at such a
  display. Who was connected and which build it was are not in the file. They
  come from [the record of the starts](#the-record), and without them no run
  counts.

### What decides

Every run gets its verdicts by itself, by the rules above. No numbers of
different runs are put together, and no run counts more than another. Then:

| | passes | fails | otherwise |
|---|---|---|---|
| A way of A (cold, prepared) | it passes in all three runs | it fails in all three | cannot tell |
| **A** | one way passes, the same one in all three runs | both ways fail | cannot tell |
| **B** | p95 ≤ 5 ms in all three runs | it misses the line in all three | cannot tell |

So runs that do not agree are "cannot tell", also two against one. The numbers
of all three are reported, with what was different.

A pass means that it is worth asking to build it into the host. It says nothing
about other Macs, and encoding, sending and drawing are not in it.

### The record

One JSON object a line for every start, in order, written when the run is over:

| | |
|---|---|
| `run` | 1, 2, 3, … without a gap |
| `app` | SHA-256 of the program in the app, taken before the start |
| `output`, `sha256` | the file with the output, next to the record, and its SHA-256 |
| `connected` | `no`, `yes`, or `unknown` when it could not be watched all the time |
| `stopped` | who, when and why, if somebody stopped it |
| `why` | `null` when the run counts, else the reason |

A last line `{"closed": {"who", "when", "why"}}` ends the series before the third
start. `judge.mjs --real` checks the record first: numbers, hashes, one build,
one Mac, and that each run counts or does not count for a reason that it finds
too. If anything does not fit, it says what, and shows no numbers.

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

An output belongs to the `judge.mjs` of the commit that made it: the one of
another commit may call it incomplete.

It covers the whole main display for about ten minutes, on a display that it
adds and makes the main one, and captures it. Nothing it captures is written to
disk: the output is times, counts and sizes. It never asks for the permission
to record the screen. Without it, it says so and runs only the made-up
pictures. When the program ends, however it ends, macOS takes the added display
away again.

On a real Mac, by the [rules for it](#the-rules-on-a-real-mac), it is opened as
the app that `build.sh` makes. So the permission is given to this app alone, in
System Settings, and it runs like any other app in front. `small` can stand
with or without `quick`:

```sh
open -n -W --stdout /tmp/1.jsonl "/tmp/capture-cost/Capture Cost.app" --args 3840 2160 1 small
node personal/tools/capture-cost/judge.mjs --counts /tmp/1.jsonl                          # only whether the file is complete
node personal/tools/capture-cost/judge.mjs --real /tmp/record.jsonl                       # all starts, and what they decide
```

`displays` tells whether all displays are as before the run, and can put them
back: which one is the main one, where they are, and their modes, until the login
session ends. It puts all of them back or changes nothing, and says why: when one
is gone, or its mode, when a display is there that is not in the list, or when
one mirrors another than before. It does not undo mirroring:

```sh
/tmp/capture-cost/displays list > /tmp/before.txt
/tmp/capture-cost/displays check /tmp/before.txt     # exits 1 and says what is different
/tmp/capture-cost/displays restore /tmp/before.txt
/tmp/capture-cost/displays other                     # a list with another mode, to try restore with; 3: it has none
```

Every build is another app to macOS unless `SIGN_IDENTITY` names a signing
identity: the permission then has to be given again.

| File | |
|---|---|
| `capture-cost.m` | the display, the windows, the captures; prints one JSON object a line |
| `displays.m` | the displays before and after a run, and putting them back |
| `shots.h`, `shots.c` | when a layer was there, and the 2 s for the whole request |
| `trim.h`, `trim.c` | grow, read, trim, pack |
| `judge.mjs` | the lines above, applied to that output; prints Markdown |
| `build.sh`, `Info.plist` | the program, its tests and the app |
| `test/` | tests of the trimming and the arrival times (C) and of the verdicts (Node) |
