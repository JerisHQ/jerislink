import test from 'node:test';
import assert from 'node:assert/strict';
import { analyzeDrag, analyzeFilter } from '../analyze/drag.mjs';
import { makeDrags, makeSwitches } from './synth.mjs';
import { maker, near, run } from './help.mjs';

const delays = Array.from({ length: 40 }, (_, i) => (i % 2 === 0 ? 20 + i / 2 : 60));    // ms, out: 20..39

test('drag: a window that follows the mouse 23 ms late has no error, by either set of rules', () => {
  const m = maker();
  makeDrags(m, { lag: 23_000 });
  const r = run(m, 'drag', analyzeDrag);
  for (const by of [r, r.first]) {
    assert.equal(by.drags, 20);
    near(by.delayMs, 23, 1, 'delay');
    assert.ok(by.error.p95 < 0.3, `p95 ${by.error.p95}`);
    assert.ok(by.errorWithoutDelay.p95 > 2, `without the delay ${by.errorWithoutDelay.p95}`);
    assert.equal(by.bounces, 0);
    assert.equal(by.verdict, 'pass');
  }
  assert.equal(r.framesWithoutMark, 0);
  assert.ok(r.repainted.content.max < 0.05);
});

test('drag: a window that starts late keeps an offset, and fails', () => {
  const m = maker();
  const slop = 3;                                        // points, so 6 px
  makeDrags(m, { host: ({ dx, dy }) => {
    const d = Math.hypot(dx, dy);
    return d <= slop ? { dx: 0, dy: 0 } : { dx: dx - (dx / d) * slop, dy: dy - (dy / d) * slop };
  } });
  const r = run(m, 'drag', analyzeDrag);
  for (const by of [r, r.first]) {
    near(by.atRest.p50, 6, 0.1, 'offset');
    assert.ok(by.error.p95 > 4);
    assert.equal(by.bounces, 20);
    assert.equal(by.verdict, 'fail');
  }
});

test('drag: 1 bounce in 20 passes, 2 fail', () => {
  for (const [bouncing, want] of [[[4], 'pass'], [[4, 11], 'fail']]) {
    const m = maker();
    makeDrags(m, { host: ({ drag, dx, dy, released }) => ({ dx: dx + (released && bouncing.includes(drag) ? 4 : 0), dy }) });
    const r = run(m, 'drag', analyzeDrag);
    for (const by of [r, r.first]) {
      assert.equal(by.bounces, bouncing.length);
      near(by.atRest.max, 8, 0.3, 'last jump');
      assert.ok(by.error.p95 <= 4);
      assert.equal(by.verdict, want);
    }
  }
});

test('drag: the menu bar stops the title bar, and the prediction knows it', () => {
  const m = maker();
  makeDrags(m, { up: [2, 6, 10, 14, 18] });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
  assert.ok(r.errorWithoutMenuBarRule.max > 15, `without the rule ${r.errorWithoutMenuBarRule.max}`);
  assert.equal(r.bounces, 0);
  assert.equal(r.verdict, 'pass');
});

test('drag: a host that reads the mouse a little earlier or later: an error only by the first rules', () => {
  const m = maker();
  makeDrags(m, { lag: (n) => (n % 2 ? 19_500 : 26_500) });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
  assert.equal(r.bounces, 0);
  assert.equal(r.verdict, 'pass');
  assert.ok(r.first.error.p95 > 4, `first rules: p95 ${r.first.error.p95}`);
  assert.equal(r.first.verdict, 'fail');
});

test('drag: a window beside the way is an error, however the times vary', () => {
  const m = maker();
  const aside = (part) => (part > 0 && part < 1 ? 3 : 0);
  makeDrags(m, { lag: (n) => (n % 2 ? 19_500 : 26_500), host: ({ dx, dy, part }) => ({ dx: dx + aside(part), dy: dy - aside(part) }) });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.error.p50 > 4, `p50 ${r.error.p50}`);
  assert.equal(r.bounces, 0);
  assert.equal(r.verdict, 'fail');
});

test('drag: a part of the way that no picture shows: cannot tell', () => {
  const middle = ({ part }) => part > 0.4 && part < 0.6;
  for (const gone of ['hidden', 'lost']) {
    const m = maker();
    makeDrags(m, { host: (h) => ({ ...h, [gone]: middle(h) }) });
    const r = run(m, 'drag', analyzeDrag);
    assert.ok(r.error.p95 < 0.3, `${gone}: p95 ${r.error.p95}`);
    for (const by of [r, r.first]) {
      assert.ok(by.unseen > 0.1 && by.unseen < 0.4, `${gone}: ${by.unseen} of the way`);
      assert.equal(by.verdict, 'cannot tell', gone);
    }
  }
  const m = maker();
  makeDrags(m, { host: (h) => ({ ...h, lost: Math.round(h.t / (1e6 / 60)) % 2 === 0 }) });        // every other frame
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.unseen < 0.01, `${r.unseen} of the way`);
  assert.equal(r.verdict, 'pass');
});

test('drag: a mark that is half covered does not count as seen', () => {
  const m = maker();
  makeDrags(m, { host: ({ dx, dy, part }) => ({ dx, dy, half: part > 0.5 && part < 0.54 }) });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.framesWithoutMark >= 10, `${r.framesWithoutMark} without the mark`);
  assert.ok(r.error.max < 1, `max ${r.error.max}`);
  assert.equal(r.verdict, 'pass');
});

test('drag: a mark that is not whole at rest: that place is not known, nor where the next drag starts', () => {
  const from = (n) => ({ drag, part }) => drag === n && part > 0.7;
  const jump = (list) => ({ drag, released }) => (released && list.includes(drag) ? 4 : 0);
  // The last drag may have been a bounce. After 1 bounce it might be the 2nd of 21.
  for (const [what, n, drags, bounces, want] of [
    ['hidden', 20, 21, [], 'pass'], ['half', 20, 21, [], 'pass'],
    ['hidden', 20, 21, [4], 'cannot tell'], ['hidden', 20, 21, [4, 11], 'fail'],
    ['hidden', 19, 21, [], 'cannot tell'], ['half', 4, 22, [], 'cannot tell'],
  ]) {
    const m = maker();
    makeDrags(m, { drags, host: (h) => ({ dx: h.dx + jump(bounces)(h), dy: h.dy, [what]: from(n)(h) }) });
    const r = run(m, 'drag', analyzeDrag);
    const unknown = n + 1 < drags ? 2 : 1;
    assert.deepEqual([r.drags, r.withoutPlace, r.withoutRest, r.bounces, r.verdict], [drags - unknown, unknown, 0, bounces.length, want], `${what} ${n}`);
    assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
    // The first rules take the last place where the mark was seen. That makes
    // bounces, so it can be a fail, but never a pass.
    assert.equal(r.first.drags, drags);
    assert.ok(r.first.bounces >= bounces.length + 1, `first rules: ${r.first.bounces} bounces`);
    assert.equal(r.first.verdict, r.first.bounces > 1 ? 'fail' : 'cannot tell');
  }
});

test('drag: a window that went off the screen and was put back in the middle: one place that is not known', () => {
  for (const [back, drags, want] of [[[4], 21, 'pass'], [[4, 9], 22, 'cannot tell']]) {
    const m = maker();
    makeDrags(m, { drags, back, host: (h) => ({ ...h, half: back.includes(h.drag) && h.part > 0.7 }) });
    const r = run(m, 'drag', analyzeDrag);
    assert.deepEqual([r.drags, r.withoutPlace, r.bounces, r.verdict], [20, back.length, 0, want]);
    assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
    // Where it was last seen is on the way, so for the first rules it bounced.
    assert.deepEqual([r.first.drags, r.first.bounces, r.first.verdict], [drags, back.length, back.length > 1 ? 'fail' : 'cannot tell']);
  }
});

test('drag: without the place of the window: cannot tell, by either set of rules', () => {
  const m = maker();
  makeDrags(m, { window: false });
  const r = run(m, 'drag', analyzeDrag);
  assert.deepEqual([r.drags, r.withoutPlace, r.verdict, r.first.verdict], [0, 20, 'cannot tell', 'cannot tell']);
});

test('drag: a mark that no last picture of a drag shows: cannot tell, by either set of rules', () => {
  for (const what of ['hidden', 'half']) {
    const m = maker();
    makeDrags(m, { drags: 24, host: (h) => ({ ...h, [what]: h.part > 0.93 }) });
    const r = run(m, 'drag', analyzeDrag);
    assert.deepEqual([r.drags, r.withoutPlace, r.verdict], [0, 24, 'cannot tell']);
    assert.deepEqual([r.first.drags, r.first.bounces, r.first.verdict], [24, 0, 'cannot tell'], 'the last place seen is near enough');
  }
});

test('drag: a scene that was not finished: cannot tell, by either set of rules', () => {
  const m = maker();
  makeDrags(m, { complete: false });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.error.p95 < 0.3 && r.bounces === 0);
  assert.deepEqual([r.verdict, r.first.verdict], ['cannot tell', 'cannot tell']);
});

test('drag: how late the host may be: 100 ms, and 50 ms by the first rules', () => {
  for (const [late, want, first] of [[45, 'pass', 'pass'], [95, 'pass', 'fail'], [115, 'fail', 'fail']]) {
    const m = maker();
    makeDrags(m, { lag: late * 1000 });
    const r = run(m, 'drag', analyzeDrag);
    for (const [by, verdict] of [[r, want], [r.first, first]]) {
      if (verdict === 'pass') near(by.delayMs, late, 1, 'delay');
      assert.equal(by.verdict, verdict, `${late} ms late`);
    }
  }
});

test('the mark counts in every colour the recorder lets through, by the first rules only in nearly pure magenta', () => {
  for (const [colour, now, first] of [
    [[250, 4, 250], true, true], [[245, 14, 245], true, false], [[215, 40, 215], true, false], [[190, 40, 190], false, false],
  ]) {
    const m = maker();
    makeDrags(m, { colour });
    makeSwitches(m, delays, { colour });
    const drag = run(m, 'drag', analyzeDrag);
    const filter = run(m, 'filter', analyzeFilter);
    for (const [by, seen] of [[drag, now], [drag.first, first]]) {
      assert.equal(by.framesWithoutMark === 0, seen, `${colour}: ${by.framesWithoutMark} frames without the mark`);
      assert.equal(by.verdict, seen ? 'pass' : 'cannot tell', `drag, ${colour}`);
    }
    for (const [by, seen] of [[filter, now], [filter.first, first]]) assert.equal(by.verdict, seen ? 'pass' : 'cannot tell', `filter, ${colour}`);
  }
  // Too dull for the first rules on a part of the way, and where the last drag ends.
  const dull = maker();
  const isDull = ({ drag, part }) => (part > 0.4 && part < 0.6) || (drag === 19 && part > 0.7);
  makeDrags(dull, { host: (h) => ({ ...h, colour: isDull(h) ? [215, 40, 215] : undefined }) });
  const drag = run(dull, 'drag', analyzeDrag);
  assert.ok(drag.unseen < 0.01 && drag.first.unseen > 0.1, `not seen: ${drag.unseen}, ${drag.first.unseen} of the way`);
  assert.deepEqual([drag.bounces, drag.verdict], [0, 'pass']);
  assert.deepEqual([drag.first.bounces, drag.first.verdict], [1, 'cannot tell']);
  // Too slow, by the only rules that can see the square.
  const slow = maker();
  makeSwitches(slow, delays.map(() => 60), { colour: [215, 40, 215] });
  const { verdict, first } = run(slow, 'filter', analyzeFilter);
  assert.deepEqual([verdict, first.verdict], ['fail', 'cannot tell']);
});

test('drag: a delay that keeps changing is an error', () => {
  const m = maker();
  makeDrags(m, { lag: (n) => (n % 6 < 3 ? 5_000 : 45_000) });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.error.p95 > 4, `p95 ${r.error.p95}`);
  assert.equal(r.verdict, 'fail');
});

test('drag: a drag without a rest after it does not count; fewer than 20 left, or by the first rules: cannot tell', () => {
  // The window jumps back when it is let go in drags 3 and 9, which have no rest.
  const rest = (n) => (n === 3 || n === 9 ? 150_000 : 400_000);
  const host = ({ drag, dx, dy, released }) => ({ dx: dx + (released && rest(drag) < 250_000 ? 30 : 0), dy });
  for (const [drags, want] of [[22, 'pass'], [21, 'cannot tell']]) {
    const m = maker();
    makeDrags(m, { drags, rest, host });
    const r = run(m, 'drag', analyzeDrag);
    assert.deepEqual([r.drags, r.withoutRest, r.bounces], [drags - 2, 2, 0]);
    assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
    assert.equal(r.verdict, want);
    assert.deepEqual([r.first.drags, r.first.verdict], [drags, 'cannot tell']);
  }
});

test('filter: time to the first picture with the window gone', () => {
  const m = maker();
  makeSwitches(m, delays);
  const r = run(m, 'filter', analyzeFilter);
  assert.deepEqual([r.out.n, r.out.p50, r.out.p95, r.out.max], [20, 29, 38, 39]);
  assert.deepEqual([r.back.n, r.back.p50], [20, 60]);
  assert.deepEqual([r.missed, r.wrong, r.unclear, r.verdict], [0, 0, 0, 'pass']);
  const { out, back, missed, verdict } = r;
  assert.deepEqual(r.first, { out, back, missed, verdict }, 'nothing here that the first rules judge differently');
  for (const [list, options, want] of [
    [delays.map((d, i) => (i === 0 || i === 2 ? 51 : d)), {}, 'fail'],
    [delays.slice(0, 38), {}, 'cannot tell'],
    [delays, { complete: false }, 'cannot tell'],
  ]) {
    const other = maker();
    makeSwitches(other, list, options);
    const o = run(other, 'filter', analyzeFilter);
    assert.deepEqual([o.verdict, o.first.verdict], [want, want]);
  }
});

test('filter: a picture that does not show the plain backdrop is no window gone', () => {
  for (const what of ['black', 'half', 'covered', 'hole']) {
    const m = maker();
    makeSwitches(m, delays.map(() => 80), { first: [10, what] });
    const r = run(m, 'filter', analyzeFilter);
    assert.deepEqual([r.out.n, r.out.p50, r.out.max, r.back.p50], [20, 80, 80, 80], what);
    assert.deepEqual([r.wrong, r.unclear], what === 'black' ? [40, 0] : [0, 40], what);
    assert.equal(r.verdict, 'fail', what);
    // As first written it was, after 10 ms. That is no longer enough for a pass.
    assert.deepEqual([r.first.out.p95, r.first.verdict], [80, 'fail'], what);
  }
});

test('filter: a small rest of the window is no window gone, wherever it is', () => {
  for (const x of [0, 42, 85]) {
    for (const y of [0, 24, 49]) {
      const m = maker();
      makeSwitches(m, [80, 80], { first: [10, [x, y, 5, 5]] });
      const r = run(m, 'filter', analyzeFilter);
      assert.deepEqual([r.out.n, r.out.p50, r.unclear], [1, 80, 2], `${x},${y}`);
    }
  }
});

test('filter: a window that never makes room for the backdrop: cannot tell', () => {
  for (const out of ['black', 'half', 'covered', 'hole', 'there']) {
    const m = maker();
    makeSwitches(m, delays, { out });
    const r = run(m, 'filter', analyzeFilter);
    assert.deepEqual([r.out.n, r.missed, r.verdict], [0, 20, 'cannot tell'], out);
    assert.deepEqual([r.first.out.n, r.first.verdict], [0, 'cannot tell'], out);
  }
  // A fail by the first rules stays one, also when the present ones cannot tell.
  const m = maker();
  makeSwitches(m, delays.map(() => 60), { out: 'half' });
  const r = run(m, 'filter', analyzeFilter);
  assert.deepEqual([r.verdict, r.first.out.p95, r.first.verdict], ['cannot tell', 60, 'fail']);
});

test('filter: without the place of the window: cannot tell', () => {
  const m = maker();
  makeSwitches(m, delays, { window: false });
  const r = run(m, 'filter', analyzeFilter);
  assert.deepEqual([r.out.n, r.back.n, r.verdict], [0, 20, 'cannot tell']);
});

test('filter: one switch without a picture before the next: cannot tell, though 20 are left', () => {
  for (const [without, out, back] of [[4, 20, 21], [5, 21, 20]]) {
    const m = maker();
    makeSwitches(m, Array.from({ length: 42 }, (_, i) => (i === without ? null : 20)));
    const r = run(m, 'filter', analyzeFilter);
    assert.deepEqual([r.out.n, r.back.n, r.missed, r.verdict], [out, back, 1, 'cannot tell']);
  }
});
