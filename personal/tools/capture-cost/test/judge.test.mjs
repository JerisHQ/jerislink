import assert from 'node:assert/strict';
import { test } from 'node:test';
import { interval, judge, markdown, percentile } from '../judge.mjs';

const machine = {
  kind: 'machine', model: 'VirtualMac2,1', cpu: 'Apple M1 (Virtual)', cores: 3, memory: 7168, macOS: '26.0.0', build: 'X',
  pixels: [3840, 2160], points: [1920, 1080], hz: 60, quick: false,
};

/// A run in which everything holds; `change` spoils it.
function run({ cold = () => 40, prepared = () => 30, one = () => 60, two = () => 59, ready = () => 60, update = () => 2, updates = 500, reported = 480_000 } = {}) {
  const lines = [machine];
  for (let i = 0; i < 100; i++) {
    lines.push({ kind: 'layers', way: 'cold', i, list: 5, desktop: 20, window: cold(i) });
    lines.push({ kind: 'layers', way: 'prepared', i, list: 0, desktop: prepared(i), window: 10 });
  }
  for (let round = 0; round < 12; round++) {
    lines.push({ kind: 'rate', round, state: 'one', picture: one(round), window: null, refreshes: 60 });
    lines.push({ kind: 'rate', round, state: 'prepared', picture: ready(round), window: 1, refreshes: 60 });
    lines.push({ kind: 'rate', round, state: 'two', picture: 60, window: two(round), refreshes: 60 });
  }
  const one1 = (source, i, ms) => ({ kind: 'update', source, areas: 1, boxes: 1, reported, grown: reported + 9, changed: 400, bytes: 300, grow: 0, read: ms / 2, trim: ms / 4, pack: ms / 4, missed: 0 });
  for (let i = 0; i < updates; i++) lines.push(one1('captured', i, update(i)));
  for (let i = 0; i < 500; i++) lines.push(one1('made up', i, 1));
  lines.push({ kind: 'done' });
  return lines;
}

test('nearest rank', () => {
  const values = Array.from({ length: 100 }, (_, i) => 100 - i);
  assert.equal(percentile(values, 95), 95);
  assert.equal(percentile(values, 50), 50);
  assert.equal(percentile([7], 95), 7);
});

test("Student's t over 12 rounds", () => {
  const r = interval([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]);
  assert.equal(r.mean, 6.5);
  assert.ok(Math.abs(r.high - 6.5 - (2.201 * 3.605551) / Math.sqrt(12)) < 1e-6);
});

test('everything holds', () => {
  const r = judge(run());
  assert.deepEqual([r.broken, r.decides, r.A, r.B], [null, true, 'pass', 'pass']);
});

test('time: 5 of 100 may be late, 6 may not', () => {
  assert.equal(judge(run({ cold: (i) => (i < 5 ? 2000 : 50) })).cold.verdict, 'pass');
  assert.equal(judge(run({ cold: (i) => (i < 6 ? 2000 : 50) })).cold.verdict, 'fail');
  assert.equal(judge(run({ prepared: () => 50.01 })).prepared.verdict, 'fail');
});

test('one way is enough, both have to miss for a fail', () => {
  const one = judge(run({ cold: () => 90 }));
  assert.deepEqual([one.ways.cold, one.ways.prepared, one.A], ['fail', 'pass', 'pass']);
  assert.equal(judge(run({ cold: () => 90, prepared: () => 90 })).A, 'fail');
  // The rate of two layers is in both ways, that of the waiting capture only in one.
  assert.equal(judge(run({ two: () => 50 })).A, 'fail');
  assert.deepEqual(judge(run({ ready: () => 50 })).ways, { cold: 'pass', prepared: 'fail' });
});

test('rate: the slower layer counts, and 5 % inside the interval is no answer', () => {
  assert.ok(Math.abs(judge(run({ two: () => 57.6 })).two.drop.mean - 4) < 1e-9);
  assert.equal(judge(run({ two: () => 57.6 })).two.verdict, 'pass');
  assert.equal(judge(run({ two: () => 56.4 })).two.verdict, 'fail');
  assert.equal(judge(run({ two: (r) => (r % 2 ? 50 : 60) })).two.verdict, 'cannot tell');
  assert.equal(judge(run({ two: (r) => (r % 2 ? 50 : 60) })).A, 'cannot tell');
  assert.equal(judge(run({ one: () => 53, two: () => 53, ready: () => 53 })).two.verdict, 'cannot tell');
  // A late layer stays a fail, whatever the rate says.
  assert.equal(judge(run({ cold: () => 90, two: (r) => (r % 2 ? 50 : 60) })).ways.cold, 'fail');
});

test('updates: line, number and size', () => {
  assert.equal(judge(run({ update: (i) => (i < 25 ? 9 : 5) })).B, 'pass');
  assert.equal(judge(run({ update: (i) => (i < 26 ? 9 : 5) })).B, 'fail');
  assert.equal(judge(run({ updates: 399 })).B, 'cannot tell');
  assert.equal(judge(run({ reported: 259_999 })).B, 'cannot tell');
  const still = run({ updates: 400 });
  still.find((l) => l.source === 'captured').changed = 0;
  assert.equal(judge(still).B, 'cannot tell');
});

test('no permission: A cannot tell, B on made-up pictures', () => {
  const lines = run().filter((l) => !['layers', 'rate'].includes(l.kind) && l.source !== 'captured');
  lines.push({ kind: 'refused', why: 'no' });
  const r = judge(lines);
  assert.deepEqual([r.broken, r.A, r.B], [null, 'cannot tell', 'pass']);
  assert.match(markdown(r), /Capture refused/);
});

test('a run that breaks off has no verdict', () => {
  for (const spoil of [
    (l) => l.filter((x) => x.kind !== 'done'),
    (l) => [...l, { kind: 'failed', why: 'stopped' }],
    (l) => l.filter((x) => !(x.way === 'cold' && x.i === 7)),
    (l) => l.filter((x) => !(x.kind === 'rate' && x.round === 3)),
    (l) => l.filter((x) => x.kind !== 'machine'),
    () => [],
  ]) {
    const r = judge(spoil(run()));
    assert.ok(r.broken);
    assert.deepEqual([r.A, r.B], ['cannot tell', 'cannot tell']);
    assert.match(markdown(r), /Does not count/);
    assert.doesNotMatch(markdown(r), /\*\*(pass|fail)\*\*/);
  }
});

test('only the large picture on Apple silicon decides', () => {
  const on = (change) => judge([{ ...machine, ...change }, ...run().slice(1)]).decides;
  assert.equal(on({}), true);
  assert.equal(on({ cpu: 'Intel(R) Xeon(R)' }), false);
  assert.equal(on({ pixels: [1920, 1080] }), false);
  assert.equal(on({ points: [3840, 2160] }), false);
});
