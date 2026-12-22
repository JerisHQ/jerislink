import test from 'node:test';
import assert from 'node:assert/strict';
import { analyzeDrag, analyzeFilter } from '../analyze/drag.mjs';
import { makeDrags, makeSwitches } from './synth.mjs';
import { maker, near, run } from './help.mjs';

test('drag: a window that follows the mouse 23 ms late has no error', () => {
  const m = maker();
  makeDrags(m, { lag: 23_000 });
  const r = run(m, 'drag', analyzeDrag);
  assert.equal(r.drags, 20);
  near(r.delayMs, 23, 1, 'delay');
  assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
  assert.ok(r.errorWithoutDelay.p95 > 2, `without the delay ${r.errorWithoutDelay.p95}`);
  assert.equal(r.bounces, 0);
  assert.equal(r.framesWithoutMark, 0);
  assert.ok(r.repainted.content.max < 0.05);
  assert.equal(r.verdict, 'pass');
});

test('drag: a window that starts late keeps an offset, and fails', () => {
  const m = maker();
  const slop = 3;                                        // points, so 6 px
  makeDrags(m, { host: ({ dx, dy }) => {
    const d = Math.hypot(dx, dy);
    return d <= slop ? { dx: 0, dy: 0 } : { dx: dx - (dx / d) * slop, dy: dy - (dy / d) * slop };
  } });
  const r = run(m, 'drag', analyzeDrag);
  near(r.atRest.p50, 6, 0.1, 'offset');
  assert.ok(r.error.p95 > 4);
  assert.equal(r.bounces, 20);
  assert.equal(r.verdict, 'fail');
});

test('drag: 1 bounce in 20 passes, 2 fail', () => {
  for (const [bouncing, want] of [[[4], 'pass'], [[4, 11], 'fail']]) {
    const m = maker();
    makeDrags(m, { host: ({ drag, dx, dy, released }) => ({ dx: dx + (released && bouncing.includes(drag) ? 4 : 0), dy }) });
    const r = run(m, 'drag', analyzeDrag);
    assert.equal(r.bounces, bouncing.length);
    near(r.atRest.max, 8, 0.3, 'last jump');
    assert.ok(r.error.p95 <= 4);
    assert.equal(r.verdict, want);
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

test('drag: a host that reads the mouse a little earlier or later is no error', () => {
  const m = maker();
  makeDrags(m, { lag: (n) => (n % 2 ? 19_500 : 26_500) });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.errorAtOneDelay.p95 > 4, `at one delay ${r.errorAtOneDelay.p95}`);
  assert.ok(r.error.p95 < 0.3, `p95 ${r.error.p95}`);
  assert.equal(r.bounces, 0);
  assert.equal(r.verdict, 'pass');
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
    assert.ok(r.unseen > 0.1 && r.unseen < 0.4, `${gone}: ${r.unseen} of the way`);
    assert.equal(r.verdict, 'cannot tell', gone);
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

test('drag: a host 95 ms late passes, one 115 ms late does not', () => {
  for (const [late, want] of [[95, 'pass'], [115, 'fail']]) {
    const m = maker();
    makeDrags(m, { lag: late * 1000 });
    const r = run(m, 'drag', analyzeDrag);
    if (want === 'pass') near(r.delayMs, late, 1, 'delay');
    assert.equal(r.verdict, want, `${late} ms late`);
  }
});

test('drag: the mark counts in every colour the recorder lets through', () => {
  for (const [colour, lost] of [[[245, 14, 245], false], [[215, 40, 215], false], [[190, 40, 190], true]]) {
    const m = maker();
    makeDrags(m, { colour });
    const r = run(m, 'drag', analyzeDrag);
    assert.equal(r.framesWithoutMark > 0, lost, `${colour}: ${r.framesWithoutMark} frames without the mark`);
    assert.equal(r.verdict, lost ? 'cannot tell' : 'pass');
  }
});

test('drag: a delay that keeps changing is an error', () => {
  const m = maker();
  makeDrags(m, { lag: (n) => (n % 6 < 3 ? 5_000 : 45_000) });
  const r = run(m, 'drag', analyzeDrag);
  assert.ok(r.error.p95 > 4, `p95 ${r.error.p95}`);
  assert.equal(r.verdict, 'fail');
});

test('drag: a drag without a rest after it does not count; fewer than 20 left: cannot tell', () => {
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
  }
});

test('filter: time to the first picture with the window gone', () => {
  const delays = Array.from({ length: 40 }, (_, i) => (i % 2 === 0 ? 20 + i / 2 : 60));    // out: 20..39
  const m = maker();
  makeSwitches(m, delays);
  const r = run(m, 'filter', analyzeFilter);
  assert.deepEqual([r.out.n, r.out.p50, r.out.p95, r.out.max], [20, 29, 38, 39]);
  assert.deepEqual([r.back.n, r.back.p50], [20, 60]);
  assert.equal(r.verdict, 'pass');
  const slow = maker();
  makeSwitches(slow, delays.map((d, i) => (i === 0 || i === 2 ? 51 : d)));
  assert.equal(run(slow, 'filter', analyzeFilter).verdict, 'fail');
  const black = maker();
  makeSwitches(black, delays.map(() => 80), { black: 10 });
  const b = run(black, 'filter', analyzeFilter);
  assert.deepEqual([b.out.n, b.out.p50, b.wrong, b.verdict], [20, 80, 40, 'fail']);
  const few = maker();
  makeSwitches(few, delays.slice(0, 38));
  assert.equal(run(few, 'filter', analyzeFilter).verdict, 'cannot tell');
});
