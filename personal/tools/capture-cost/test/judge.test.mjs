import assert from 'node:assert/strict';
import { test } from 'node:test';
import { interval, judge, judgeReal, markdown, markdownReal, notReal, percentile, read } from '../judge.mjs';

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
  // The clock around all four steps shows more than the steps together.
  const one1 = (source, i, ms) => ({
    kind: 'update', source, i, total: ms, within: [0, 0, 1600, 300], areas: 1, boxes: 1, reported, grown: reported + 9,
    changed: 400, bytes: 300, grow: 0, read: ms / 4, trim: ms / 4, pack: ms / 4, missed: 0,
  });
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

test('a layer that came late counts as 2000 ms, whenever it came', () => {
  const lines = run({ cold: (i) => (i < 6 ? 2000 : 50) });
  const late = Array.from({ length: 6 }, (_, i) => ({ kind: 'late', way: 'cold', i, desktop: 40, window: 2001 }));
  assert.deepEqual(judge([...lines, ...late]), judge(lines));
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
  // Time between the steps counts: each picture takes 6 ms, its steps 4.5 together.
  assert.deepEqual([judge(run({ update: () => 6 })).captured.total.p95, judge(run({ update: () => 6 })).B], [6, 'fail']);
  assert.equal(judge(run({ updates: 399 })).B, 'cannot tell');
  assert.equal(judge(run({ reported: 259_999 })).B, 'cannot tell');
  const still = run({ updates: 400 });
  still.find((l) => l.source === 'captured').changed = 0;
  assert.equal(judge(still).B, 'cannot tell');
});

const captured = (lines) => lines.filter((l) => l.source === 'captured');

test('missed pixels are counted in every picture', () => {
  const lines = run({ updates: 520 });
  const pictures = captured(lines);
  for (const p of pictures.slice(0, 100)) p.changed = 0; // nothing changed at all
  Object.assign(pictures[3], { missed: 7 }); // changed, but nowhere in the reported areas
  Object.assign(pictures[8], { missed: 5 });
  Object.assign(pictures[200], { missed: 2 }); // changed in them and elsewhere
  const r = judge(lines), u = r.captured;
  assert.equal(r.broken, null);
  assert.deepEqual([u.pictures, u.total.n, u.missed, u.missedIn], [520, 422, 14, 3]);
  assert.deepEqual(u.outside, { pictures: [3, 8], missed: 12 });
  assert.match(markdown(r), /captured pictures: 520; something changed in 422\. Pixels missed in all 520 together: 14 \(in 3 pictures\)/);
  assert.match(markdown(r), /only outside the reported areas: 2 of them, 12 pixels missed \(number 3, 8\)/);
  assert.doesNotMatch(markdown(judge(run())), /only outside/);
});

test('a picture that changed only outside the areas is a sample like any other', () => {
  const lines = run({ updates: 400, update: (i) => (i < 21 ? 9 : 2) });
  for (const p of captured(lines).slice(0, 21)) Object.assign(p, { changed: 0, missed: 1 });
  assert.deepEqual([judge(lines).captured.total.n, judge(lines).B], [400, 'fail']);
});

test('missed pixels are told even when no picture changed inside the areas', () => {
  const lines = run();
  for (const p of captured(lines)) p.changed = 0;
  assert.equal(judge(lines).B, 'cannot tell');
  assert.match(markdown(judge(lines)), /captured pictures: 500; something changed in 0\. Pixels missed in all 500 together: 0/);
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
  ]) noVerdict(judge(spoil(run())));
});

function noVerdict(r, why = /./) {
  assert.match(r.broken, why);
  assert.equal(r.decides, false);
  assert.deepEqual([r.A, r.B], ['cannot tell', 'cannot tell']);
  assert.match(markdown(r), /Does not count/);
  assert.doesNotMatch(markdown(r), /\b(pass|fail)\b/);
  assert.doesNotMatch(JSON.stringify(r), /"(pass|fail)"/);
}

test('every sample once: another one twice does not make up for it', () => {
  const twice = (test, change) => {
    const lines = run();
    Object.assign(lines.find(test), change);
    return judge(lines);
  };
  noVerdict(twice((l) => l.way === 'cold' && l.i === 7, { i: 8 }), /^cold request 8 is there twice/);
  noVerdict(twice((l) => l.way === 'prepared' && l.i === 99, { i: 0 }), /^prepared request 0 is there twice/);
  noVerdict(twice((l) => l.way === 'cold' && l.i === 7, { way: 'prepared' }), /^cold request 7 is missing/);
  noVerdict(twice((l) => l.way === 'cold' && l.i === 99, { i: 100 }), /^cold request 100 does not belong there/);
  noVerdict(twice((l) => l.kind === 'rate' && l.round === 3 && l.state === 'two', { state: 'one' }), /^round 3 one is there twice/);
  noVerdict(twice((l) => l.kind === 'rate' && l.round === 3 && l.state === 'two', { round: 4 }), /^round 4 two is there twice/);
  noVerdict(twice((l) => l.source === 'made up' && l.i === 20, { i: 21 }), /^made-up picture 21 is there twice/);
  noVerdict(twice((l) => l.source === 'captured' && l.i === 20, { i: 21 }), /^captured picture 21 is there twice/);
  noVerdict(judge(run().filter((l) => !(l.source === 'captured' && l.i === 20))), /^captured picture 499 does not belong there/);
  noVerdict(judge([...run(), { ...run().find((l) => l.way === 'cold') }]), /^cold request 0 is there twice/);
});

test('a sample without a time does not count', () => {
  for (const source of ['captured', 'made up']) {
    for (const total of [undefined, null, NaN, -1]) {
      const lines = run();
      lines.find((l) => l.source === source && l.i === 5).total = total;
      noVerdict(judge(lines), /a picture has no time/);
    }
  }
  for (const layer of ['desktop', 'window']) {
    const lines = run();
    delete lines.find((l) => l.way === 'cold' && l.i === 5)[layer];
    noVerdict(judge(lines), /a request has no time/);
  }
});

test('a quick run shows its numbers and no verdict', () => {
  const few = (l) => l.kind === 'layers' ? l.i < 5 : l.kind === 'rate' ? l.round < 2 : l.kind === 'update' ? l.i < 20 : true;
  const r = judge([{ ...machine, quick: true }, ...run({ cold: () => 90 }).slice(1).filter(few)]);
  noVerdict(r, /^quick/);
  assert.match(markdown(r), /\*\*cold: both layers\*\* \| 5 \| 90\.0 \| \*\*90\.0\*\* \| 90\.0 \| – \|/);
  noVerdict(judge([{ ...machine, quick: true }, ...run().slice(1).filter((l) => l.kind !== 'done')]), /it broke off/);
});

test('refused, but the made-up pictures are not all there', () => {
  const lines = run().filter((l) => !['layers', 'rate'].includes(l.kind) && l.source !== 'captured' && l.i !== 3);
  noVerdict(judge([...lines, { kind: 'refused', why: 'no' }]), /^made-up picture 3 is missing/);
  noVerdict(judge([{ ...machine, quick: true }, ...lines.slice(1), { kind: 'refused', why: 'no' }]), /^quick/);
});

test('only the large picture on Apple silicon decides', () => {
  const on = (change) => judge([{ ...machine, ...change }, ...run().slice(1)]).decides;
  assert.equal(on({}), true);
  assert.equal(on({ cpu: 'Intel(R) Xeon(R)' }), false);
  assert.equal(on({ pixels: [1920, 1080] }), false);
  assert.equal(on({ points: [3840, 2160] }), false);
  for (const hz of [0, 30, 59, 120]) assert.equal(on({ hz }), false);
});

test('neither a small window nor a real Mac decides for the runner', () => {
  const on = (change) => judge([{ ...machine, ...change }, ...run().slice(1)]);
  assert.equal(on({ small: false }).decides, true);
  assert.equal(on({ small: true }).decides, false);
  assert.equal(on({ model: 'Mac16,10' }).decides, false);
  assert.match(markdown(on({ small: true })), /Only reported\./);
  assert.match(markdown(on(real)), /small window[^]*Only reported, unless it is one of the three/);
});

const real = { model: 'Mac16,10', cpu: 'Apple M4', cores: 10, small: true };
/// One run on a real Mac; `change` is about the machine. No two are the same.
let made = 0;
function onReal(options, change = {}) {
  const lines = run(options);
  lines[0] = { ...machine, ...real, ...change };
  lines.find((l) => l.kind === 'layers').list = 1 + made++ / 1000;
  return lines;
}
const together = (...options) => judgeReal(options.map((o) => onReal(o)));

test('which runs count on a real Mac', () => {
  assert.equal(notReal(onReal()), null);
  for (const [change, why] of [
    [{ hz: 59 }, /^not at 60 Hz: 59/], [{ hz: 120 }, /^not at 60 Hz/], [{ hz: 0 }, /^not at 60 Hz/],
    [{ pixels: [1920, 1080] }, /^not 3840x2160 HiDPI/], [{ points: [3840, 2160] }, /^not 3840x2160 HiDPI/],
    [{ small: false }, /small/], [{ small: undefined }, /small/], [{ model: 'VirtualMac2,1' }, /^a virtual machine/],
    [{ cpu: 'Intel(R) Core(TM) i7' }, /^not Apple silicon/], [{ quick: true }, /^quick/],
  ]) assert.match(notReal(onReal({}, change)), why);
  assert.match(notReal(onReal().filter((l) => l.kind !== 'done')), /^it broke off/);
  assert.match(notReal([...onReal(), { kind: 'failed', why: 'stopped' }]), /^stopped/);
  assert.match(notReal(onReal().filter((l) => !(l.way === 'cold' && l.i === 7))), /^cold request 7 is missing/);
  assert.match(notReal([]), /nothing about the machine/);
  const refused = onReal().filter((l) => !['layers', 'rate'].includes(l.kind) && l.source !== 'captured');
  assert.match(notReal([...refused, { kind: 'refused', why: 'no' }]), /^capture refused: no/);
  // Too slow alone is a run like any other.
  assert.equal(notReal(onReal({ one: () => 53 })), null);
});

test('three runs: what all of them say', () => {
  const good = {}, late = { cold: () => 90, prepared: () => 90 }, slow = { update: () => 6 };
  const verdicts = (r) => [r.why, r.A, r.B];
  assert.deepEqual(verdicts(together(good, good, good)), [null, 'pass', 'pass']);
  assert.deepEqual(verdicts(together(late, late, late)), [null, 'fail', 'pass']);
  assert.deepEqual(verdicts(together(slow, slow, slow)), [null, 'pass', 'fail']);
  // Two against one, either way round and in every place, is no answer.
  for (const three of [[good, good, late], [good, late, good], [late, good, good], [late, late, good]]) {
    assert.deepEqual(verdicts(together(...three)), [null, 'cannot tell', 'pass']);
  }
  for (const three of [[good, good, slow], [slow, good, good], [slow, slow, good]]) {
    assert.deepEqual(verdicts(together(...three)), [null, 'pass', 'cannot tell']);
  }
});

test('three runs: A needs the same way in all of them', () => {
  const cold = { ready: () => 50 }, prepared = { cold: () => 90 };
  assert.deepEqual(together(cold, cold, cold).ways, { cold: 'pass', prepared: 'fail' });
  assert.equal(together(cold, cold, cold).A, 'pass');
  assert.deepEqual([together(prepared, prepared, prepared).A, together({}, prepared, prepared).A], ['pass', 'pass']);
  // Each run passes by itself, but not twice the same way.
  const mixed = together(cold, prepared, cold);
  assert.deepEqual([mixed.results.map((r) => r.A), mixed.ways, mixed.A],
    [['pass', 'pass', 'pass'], { cold: 'cannot tell', prepared: 'cannot tell' }, 'cannot tell']);
});

test('three runs: one picture that is too slow leaves the rate open, not the time', () => {
  const slow = { one: () => 53, two: () => 53, ready: () => 53 }, late = { cold: () => 90, prepared: () => 90 };
  assert.equal(together({}, {}, slow).A, 'cannot tell');
  assert.equal(together(late, late, { ...late, ...slow }).A, 'fail');
});

test('three runs: too few or odd ones have no verdict', () => {
  const none = (r, why) => {
    assert.match(r.why, why);
    assert.deepEqual([r.A, r.B, r.ways], ['cannot tell', 'cannot tell', undefined]);
    assert.match(markdownReal(r), /### The three together\n\nNo verdict: /);
  };
  none(together({}, {}), /^2 runs, not 3/);
  none(together({}, {}, {}, {}), /^4 runs, not 3/);
  none(judgeReal([onReal(), onReal({}, { hz: 59 }), onReal()]), /^run 2: not at 60 Hz: 59$/);
  none(judgeReal([onReal(), onReal(), onReal({}, { build: 'Y' })]), /not from the same Mac/);
  const twice = onReal();
  none(judgeReal([twice, onReal(), twice]), /one run is there twice/);
});

test('three runs, as they are printed', () => {
  const text = markdownReal(together({}, { cold: () => 90 }, { update: () => 6 }));
  assert.match(text, /### Run 3/);
  assert.match(text, /\| A cold \| pass \| fail \| pass \| \*\*cannot tell\*\* \|\n\| A prepared \| pass \| pass \| pass \| \*\*pass\*\* \|\n\| A \|  \|  \|  \| \*\*pass\*\* \|\n\| B \| pass \| pass \| fail \| \*\*cannot tell\*\* \|/);
});

test('a file that ends in the middle of a line', () => {
  const text = onReal().map((l) => JSON.stringify(l)).join('\n');
  assert.equal(notReal(read(text)), null);
  assert.match(notReal(read(text.slice(0, -3))), /^it broke off/);
  assert.throws(() => read('{"kind":\n{"kind":"done"}'));
});
