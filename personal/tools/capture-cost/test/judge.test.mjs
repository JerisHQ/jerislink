import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { test } from 'node:test';
import { checkRecord, interval, judge, judgeReal, markdown, markdownReal, markdownRecord, notReal, percentile, read } from '../judge.mjs';

const machine = {
  kind: 'machine', model: 'VirtualMac2,1', cpu: 'Apple M1 (Virtual)', cores: 3, memory: 7168, macOS: '26.0.0', build: 'X',
  pixels: [3840, 2160], points: [1920, 1080], hz: 60, quick: false,
};

/// A run in which everything holds; `change` spoils it.
function run({ cold = () => 40, prepared = () => 30, one = () => 60, two = () => 59, ready = () => 60, update = () => 2, updates = 500, reported = 480_000,
  behind = () => 3, reportedBehind = 2_179_864 } = {}) {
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
  const numbers = (ms, areas, grown) => ({
    total: ms, areas, boxes: 1, grown, changed: 400, bytes: 300, grow: 0, read: ms / 4, trim: ms / 4, pack: ms / 4, missed: 0,
  });
  const line = (source, i, ms) => ({ kind: 'update', source, i, given: 1, reported, within: [0, 0, 1600, 300], ...numbers(ms, 1, reported + 9) });
  for (let i = 0; i < 500; i++) lines.push(line('made up', i, 1));
  // Both ways take turns at being first, and the one that comes second is far too fast.
  const both = (source, i) => ({
    ...line(source, i, 0), ...numbers(i % 2 ? 0.2 : behind(i), 4, 1_958_512), given: 2, reported: reportedBehind,
    first: i % 2 ? 'joined' : 'apart', joined: numbers(i % 2 ? 11 : 0.1, 1, 3_086_320),
  });
  for (let i = 0; i < 500; i++) lines.push(both('made up behind', i));
  for (let i = 0; i < updates; i++) lines.push(line('captured', i, update(i)));
  lines.push({ kind: 'ended', source: 'captured', pictures: updates + 1 });
  for (let i = 0; i < 900; i++) lines.push(both('behind', i));
  lines.push({ kind: 'ended', source: 'behind', pictures: 901 });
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
  assert.deepEqual([r.broken, r.eligible, r.A, r.B], [null, true, 'pass', 'pass']);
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

const from = (lines, source) => lines.filter((l) => l.kind === 'update' && l.source === source);
const captured = (lines) => from(lines, 'captured');

test('missed pixels are counted in every picture', () => {
  const lines = run({ updates: 520 });
  const pictures = captured(lines);
  for (const p of pictures.slice(0, 100)) p.changed = 0; // nothing changed at all
  Object.assign(pictures[3], { missed: 7 }); // changed, but nowhere in the reported areas
  Object.assign(pictures[8], { missed: 5 });
  Object.assign(pictures[200], { missed: 1 }); // changed in them and elsewhere
  const r = judge(lines), u = r.captured;
  assert.equal(r.broken, null);
  assert.deepEqual([u.pictures, u.total.n, u.missed, u.missedIn], [520, 422, 13, 3]);
  assert.deepEqual(u.outside, { pictures: [3, 8], missed: 12 });
  assert.match(markdown(r), /captured pictures: 520; something changed in 422\. Pixels missed in all 520 together: 13 \(in 3 pictures\)/);
  assert.match(markdown(r), /only outside the reported areas: 2 of them, 12 pixels missed \(number 3, 8\)/);
  assert.doesNotMatch(markdown(judge(run())), /only outside/);
});

test('a picture that changed only outside the areas is a sample like any other', () => {
  const lines = run({ updates: 400, update: (i) => (i < 21 ? 9 : 2) });
  for (const p of captured(lines).slice(0, 21)) Object.assign(p, { changed: 0, missed: 1 });
  assert.deepEqual([judge(lines).captured.total.n, judge(lines).B], [400, 'fail']);
});

test('one missed pixel is a fail, however fast it was', () => {
  // Behind also in 7, which the other way read first.
  for (const [source, i] of [['captured', 7], ['behind', 6], ['behind', 7]]) {
    const lines = run();
    from(lines, source)[i].missed = 1;
    const r = judge(lines);
    assert.deepEqual([r.broken, r.B, r.behind.verdict], [null, source === 'captured' ? 'fail' : 'pass', source === 'behind' ? 'fail' : 'pass']);
  }
  // Too few samples or too easy: a pass is then in doubt, a missed pixel is not.
  const few = run({ updates: 399, reported: 1000 });
  assert.equal(judge(few).B, 'cannot tell');
  captured(few)[7].missed = 1;
  assert.equal(judge(few).B, 'fail');
  // With the areas joined it is told, and judges nothing.
  const lines = run();
  from(lines, 'behind')[6].joined.missed = 1;
  assert.deepEqual([judge(lines).behind.verdict, judge(lines).behind.joined.missed], ['pass', 1]);
  assert.match(markdown(judge(lines)), /Pixels missed with the areas joined: 1\./);
});

test('a window behind: judged by itself, by the same line', () => {
  const verdicts = (options) => { const r = judge(run(options)); return [r.broken, r.B, r.behind.verdict]; };
  assert.deepEqual(verdicts({}), [null, 'pass', 'pass']);
  assert.deepEqual(verdicts({ behind: () => 5 }), [null, 'pass', 'pass']);
  assert.deepEqual(verdicts({ behind: () => 5.01 }), [null, 'pass', 'fail']);
  assert.deepEqual(verdicts({ update: () => 6 }), [null, 'fail', 'pass']);
  // macOS did not say that the window behind was drawn: it is not the case that was asked for.
  assert.deepEqual(verdicts({ reportedBehind: 1_799_999 }), [null, 'pass', 'cannot tell']);
  const often = run({ reportedBehind: 480_000 });
  from(often, 'behind')[898].reported = 9_000_000;
  assert.equal(judge(often).behind.verdict, 'cannot tell');
  // Of the samples only those count in which it was first: 400 are enough, 399 are not.
  for (const [n, verdict] of [[400, 'pass'], [399, 'cannot tell']]) {
    const lines = run(), first = from(lines, 'behind').filter((l) => l.first === 'apart');
    for (const l of first.slice(n)) l.changed = 0;
    assert.deepEqual([judge(lines).broken, judge(lines).behind.total.n, judge(lines).behind.verdict], [null, n, verdict]);
  }
  // A quick run shows its numbers here too, and no verdict.
  assert.equal(judge([{ ...machine, quick: true }, ...run().slice(1)]).behind.verdict, 'cannot tell');
  assert.match(markdown(judge(run({ reportedBehind: 480_000 }))), /Too easy: macOS reported 480000 pixels \(median\), and 1800000 are asked for/);
  assert.match(markdown(judge(run({ behind: () => 6 }))), /A: \*\*pass\*\*\. B: \*\*pass\*\*\. B with a window behind: \*\*fail\*\*\.$/);
});

test('the smaller display has no window behind', () => {
  const small = [{ ...machine, pixels: [1920, 1080], points: [1920, 1080] }, ...run().slice(1).filter((l) => !['behind', 'made up behind'].includes(l.source))];
  const r = judge(small);
  assert.deepEqual([r.broken, r.B, r.behind, r.madeUpBehind], [null, 'pass', null, null]);
  assert.doesNotMatch(markdown(r), /window behind/);
  noVerdict(judge([machine, ...small.slice(1)]), /\(behind\)$/);
});

test('both ways next to each other, and only one is judged', () => {
  const r = judge(run()), printed = markdown(r);
  const at = printed.indexOf('B, pictures with a window behind'), part = printed.slice(at, printed.indexOf('B, made-up pictures'));
  // Each by the pictures in which it was first; the times of the second one are nowhere.
  assert.deepEqual([r.behind.pictures, r.behind.changedIn, r.behind.total.n, r.behind.joined.total.n], [900, 900, 450, 450]);
  assert.match(part, /something changed in 900\. .*[^]*the 450 samples in which it was first\. Right: the areas joined, the 450 in which/);
  assert.doesNotMatch(part, /0\.[12]00/);
  assert.match(part, /\| \*\*all four, by one clock, ms\*\* \| 3\.000 \| \*\*3\.000\*\* \| 3\.000 \| pass \| 11\.000 \| 11\.000 \| 11\.000 \|/);
  assert.match(part, /\| areas macOS reported \| 2 \| 2 \| 2 \|  \|  \|  \|  \|/);
  assert.match(part, /\| pixels in them, shared ones counted twice \| 2179864 \| 2179864 \| 2179864 \|  \|  \|  \|  \|/);
  assert.match(part, /\| areas read \| 4 \| 4 \| 4 \|  \| 1 \| 1 \| 1 \|/);
  assert.match(part, /\| \*\*pixels read\*\* \| 1958512 \| 1958512 \| 1958512 \|  \| 3086320 \| 3086320 \| 3086320 \|/);
  for (const step of ['grow', 'read', 'trim', 'pack']) assert.match(part, new RegExp(`\\| ${step}, ms \\| \\d`));
  for (const source of ['behind', 'made up behind']) {
    // Slow with the areas joined changes nothing, but it has to be there, and which way was first.
    const slow = run();
    for (const l of from(slow, source)) l.joined.total = 99;
    assert.equal(judge(slow).behind.verdict, 'pass');
    delete from(slow, source)[3].joined;
    noVerdict(judge(slow), /^a picture has no time with the areas joined/);
    for (const first of [undefined, 'both']) {
      const lines = run();
      from(lines, source)[3].first = first;
      noVerdict(judge(lines), /^a picture does not say which way read it first/);
    }
  }
  // Only here one side is judged: with the made-up pictures and in a run that broke off neither is.
  assert.match(part, /Only the left side is judged\./);
  const madeUp = printed.slice(printed.indexOf('B, made-up pictures with a window behind'));
  assert.match(madeUp, /Neither side is judged\.[^]*\| not judged \|/);
  assert.doesNotMatch(madeUp, /left side/);
  assert.doesNotMatch(markdown(judge(run().slice(0, -1))), /left side/);
  // Where the areas are the same for both, only one was measured.
  assert.match(printed, /captured pictures: 500;[^]*\n500 samples, every area read by itself\./);
});

test('made-up pictures with a window behind decide nothing', () => {
  const lines = run();
  for (const l of from(lines, 'made up behind')) l.total = 99;
  const r = judge(lines), printed = markdown(r);
  assert.deepEqual([r.broken, r.B, r.behind.verdict, r.madeUpBehind.verdict], [null, 'pass', 'pass', undefined]);
  const part = printed.slice(printed.indexOf('B, made-up pictures with a window behind: 500;'));
  assert.match(part, /\*\*99\.000\*\* \| 99\.000 \| not judged \| 11\.000 \|/);
  noVerdict(judge(run().filter((l) => !(l.source === 'made up behind' && l.i === 9))), /^made-up picture with a window behind 9 is missing/);
});

test('missed pixels are told even when no picture changed inside the areas', () => {
  const lines = run();
  for (const p of captured(lines)) p.changed = 0;
  assert.equal(judge(lines).B, 'cannot tell');
  assert.match(markdown(judge(lines)), /captured pictures: 500; something changed in 0\. Pixels missed in all 500 together: 0/);
});

test('no permission: A cannot tell, B on made-up pictures', () => {
  const lines = run().filter((l) => !['layers', 'rate', 'ended'].includes(l.kind) && !['captured', 'behind'].includes(l.source));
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
  assert.equal(r.eligible, false);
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
  noVerdict(judge(run().filter((l) => !(l.source === 'captured' && l.i === 20))), /^captured picture 20 is missing/);
  noVerdict(judge([...run(), { ...run().find((l) => l.way === 'cold') }]), /^cold request 0 is there twice/);
});

test('the last picture is missing, although the run says that it is done', () => {
  const without = (...some) => run().filter((l) => !(l.kind === 'update' && l.source === 'captured' && some.includes(l.i)));
  assert.equal(judge(without()).broken, null);
  noVerdict(judge(without(499)), /^captured picture 499 is missing/);
  noVerdict(judge(without(498, 499)), /^captured picture 498 is missing/);
  assert.match(notReal([{ ...machine, ...real }, ...without(499).slice(1)]), /^captured picture 499 is missing/);
  const ended = (change) => judge(run().flatMap((l) => (l.kind === 'ended' ? change(l) : [l])));
  noVerdict(ended(() => []), /^the end of the capture is there 0 times/);
  noVerdict(ended((l) => [l, l]), /^the end of the capture is there 2 times/);
  noVerdict(ended((l) => [{ ...l, pictures: l.pictures - 1 }]), /^captured picture 499 does not belong there/);
  noVerdict(ended((l) => (l.source === 'behind' ? [] : [l])), /^the end of the capture is there 0 times, not once \(behind\)/);
  noVerdict(ended((l) => (l.source === 'behind' ? [{ ...l, pictures: 902 }] : [l])), /^picture with a window behind 900 is missing/);
  for (const pictures of [undefined, null, '501', 500.5, 0]) noVerdict(ended((l) => [{ ...l, pictures }]), /does not say how many/);
  for (const source of ['captured', 'behind']) {
    const late = run(), end = late.findIndex((l) => l.kind === 'ended' && l.source === source);
    [late[end - 1], late[end]] = [late[end], late[end - 1]];
    noVerdict(judge(late), new RegExp(`^a picture came after the end of the capture \\(${source}\\)`));
  }
});

test('a sample without a time does not count', () => {
  for (const source of ['captured', 'made up']) {
    for (const total of [undefined, null, NaN, -1]) {
      const lines = run();
      lines.find((l) => l.kind === 'update' && l.source === source && l.i === 5).total = total;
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

test('only the large picture on Apple silicon is eligible', () => {
  const on = (change) => judge([{ ...machine, ...change }, ...run().slice(1)]).eligible;
  assert.equal(on({}), true);
  assert.equal(on({ cpu: 'Intel(R) Xeon(R)' }), false);
  assert.equal(on({ pixels: [1920, 1080] }), false);
  assert.equal(on({ points: [3840, 2160] }), false);
  for (const hz of [0, 30, 59, 120]) assert.equal(on({ hz }), false);
});

test('neither a small window nor a real Mac is eligible on the runner', () => {
  const on = (change) => judge([{ ...machine, ...change }, ...run().slice(1)]);
  assert.equal(on({ small: false }).eligible, true);
  assert.equal(on({ small: true }).eligible, false);
  assert.equal(on({ model: 'Mac16,10' }).eligible, false);
  assert.match(markdown(on({ small: true })), /Only reported\./);
  assert.match(markdown(on(real)), /small window[^]*A real Mac: README\.md says how its three starts/);
  // GitHub's Intel runner does not say that it is a virtual machine.
  assert.match(markdown(on({ model: 'Macmini6,2', cpu: 'Intel(R) Core(TM) i7-8700B CPU @ 3.20GHz' })), /Only reported\./);
  // A repeat looks the same as the run before it: no output says that it decides.
  assert.match(markdown(on({})), /Eligible: /);
  for (const change of [{}, { small: true }, real]) assert.doesNotMatch(markdown(on(change)), /one that decides|one of the three/);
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
  const refused = onReal().filter((l) => !['layers', 'rate', 'ended'].includes(l.kind) && !['captured', 'behind'].includes(l.source));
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
  assert.match(text, /### Start 3/);
  assert.match(text, /\| A cold \| pass \| fail \| pass \| \*\*cannot tell\*\* \|\n\| A prepared \| pass \| pass \| pass \| \*\*pass\*\* \|\n\| A \|  \|  \|  \| \*\*pass\*\* \|\n\| B \| pass \| pass \| fail \| \*\*cannot tell\*\* \|/);
});

test('a file that ends in the middle of a line', () => {
  const text = onReal().map((l) => JSON.stringify(l)).join('\n');
  assert.equal(notReal(read(text)), null);
  assert.match(notReal(read(text.slice(0, -3))), /^it broke off/);
  assert.throws(() => read('{"kind":\n{"kind":"done"}'));
});

test('the lines of the rate: 5 % and 54 pictures a second', () => {
  const two = (fps, alone = 60) => judge(run({ one: () => alone, two: () => fps, ready: () => alone })).two.verdict;
  assert.deepEqual([two(57.06), two(56.94)], ['pass', 'fail']);
  assert.deepEqual([two(54, 54), two(53.9, 53.9)], ['pass', 'cannot tell']);
});

test('one way that misses and one without an answer are no answer', () => {
  const r = judge(run({ cold: () => 90, ready: (i) => (i % 2 ? 60 : 54) }));
  assert.deepEqual([r.ways.cold, r.ways.prepared, r.A], ['fail', 'cannot tell', 'cannot tell']);
});

// MARK: the record of the starts on a real Mac

const app = 'a'.repeat(64), hash = (text) => createHash('sha256').update(text).digest('hex');
const text = (lines) => lines.map((l) => JSON.stringify(l)).join('\n');
const stopped = { who: 'the owner', when: '2026-12-25 10:03', why: 'needed the Mac' };
const noDone = (lines) => lines.filter((l) => l.kind !== 'done');
/// One start: its output, and what the record says about it.
const start = (output = text(onReal()), change = {}) => ({ output, connected: 'no', why: null, app, ...change });
/// The record of these starts; `spoil` changes it.
function recorded(starts, closed, spoil = () => {}) {
  const record = starts.map(({ output, ...entry }, i) => ({ run: i + 1, output: `${i + 1}/out.jsonl`, sha256: hash(output), ...entry }));
  if (closed) record.push({ closed });
  spoil(record);
  return checkRecord(record, (entry) => starts[entry.run - 1]?.output ?? null);
}
const three = () => [start(), start(), start()];
function noNumbers(r, why) {
  assert.match(r.why, why);
  assert.match(markdownRecord(r), /^The record is not in order, so no numbers: /);
  assert.equal(markdownRecord(r).split('\n').length, 1);
}

test('a record in order: three that count decide', () => {
  const r = recorded(three());
  assert.deepEqual([r.why, r.counting], [null, [1, 2, 3]]);
  const printed = markdownRecord(r);
  assert.match(printed, /\| start \| counts \|\n\| --- \| --- \|\n\| 1 \| yes \|/);
  assert.match(printed, /\| B \| pass \| pass \| pass \| \*\*pass\*\* \|/);
});

test('one that does not count leaves it open, and all are listed with their numbers', () => {
  const broke = start(text(noDone(onReal({ cold: () => 77 })).slice(0, 41)), { connected: 'no', why: 'stopped', stopped });
  const joined = start(text(onReal({ update: () => 3.21 })), { connected: 'yes', why: 'somebody was connected' });
  const r = recorded([broke, start(text(onReal({ update: () => 9 }))), joined]);
  assert.deepEqual([r.why, r.counting], [null, [2]]);
  const printed = markdownRecord(r);
  assert.match(printed, /\| 1 \| no: stopped by the owner, 2026-12-25 10:03: needed the Mac \|/);
  assert.match(printed, /\| 3 \| no: somebody was connected \|/);
  assert.match(printed, /Only 1 of 3 runs count: A: \*\*cannot tell\*\*\. B: \*\*cannot tell\*\*/);
  // What they had measured is there, without a verdict.
  const others = printed.slice(printed.indexOf('### Start 1, does not count'));
  assert.match(others, /\| A, cold: both layers, ms \| 20 \| 77\.0 \| 77\.0 \| 77\.0 \|/);
  assert.match(others, /\| B, captured: all four steps, ms \| 0 \| – \| – \| – \|/);
  assert.match(others, /### Start 3, does not count[^]*\| B, captured: all four steps, ms \| 500 \| 3\.210 \| 3\.210 \| 3\.210 \|/);
  // With a window behind: without the pictures that the other way had already read.
  assert.match(others, /\| B, behind: all four steps, ms \| 450 \| 3\.000 \| 3\.000 \| 3\.000 \|/);
  assert.match(others, /\| B, made up behind: all four steps, ms \| 250 \| 3\.000 \| 3\.000 \| 3\.000 \|/);
  assert.doesNotMatch(others, /\b(pass|fail)\b/);
});

test('three that do not agree decide nothing', () => {
  const r = recorded([start(), start(), start(text(onReal({ update: () => 9 })))]);
  assert.deepEqual([r.why, r.counting], [null, [1, 2, 3]]);
  assert.match(markdownRecord(r), /\| B \| pass \| pass \| fail \| \*\*cannot tell\*\* \|/);
});

test('no numbers before three were started or the record is closed, and none for a fourth', () => {
  const broke = () => start(text(noDone(onReal())), { why: 'it broke off' });
  noNumbers(recorded([start(), start()]), /^2 of 3 starts, and the record is not closed/);
  noNumbers(recorded([]), /^0 of 3/);
  noNumbers(recorded([start(), broke()]), /^2 of 3/);
  for (const r of [recorded([start(), start(), broke()], stopped), recorded([start(), start(), broke()])]) {
    assert.equal(r.why, null);
    assert.match(markdownRecord(r), /Only 2 of 3 runs count: A: \*\*cannot tell\*\*\. B: \*\*cannot tell\*\*/);
    assert.match(markdownRecord(r), /### Start 1, not used[^]*### Start 2, not used[^]*### Start 3, does not count/);
    assert.doesNotMatch(markdownRecord(r), /\b(pass|fail)\b/);
  }
  assert.match(markdownRecord(recorded([start()], stopped)), /Closed by the owner, 2026-12-25 10:03: needed the Mac/);
  noNumbers(recorded([start()], { who: 'x', when: '', why: 'y' }), /^closed without who, when and why/);
  noNumbers(recorded(three(), null, (r) => r.unshift({ closed: stopped })), /after the record was closed/);
  noNumbers(recorded([...three(), start()]), /^4 starts, at most 3/);
});

test('a record that does not fit has no numbers', () => {
  const spoiled = (i, change) => recorded(three(), null, (record) => Object.assign(record[i], change));
  noNumbers(spoiled(1, { run: 3 }), /^start 2: the record says number 3/);
  noNumbers(spoiled(2, { app: 'b'.repeat(64) }), /^start 3: not the same build as start 1/);
  for (const other of [undefined, null, '', 'abc']) noNumbers(spoiled(0, { app: other }), /^start 1: it does not say which build/);
  noNumbers(spoiled(1, { sha256: 'c'.repeat(64) }), /^start 2: its output is not the one/);
  noNumbers(spoiled(1, { sha256: undefined }), /^start 2: its output is not the one/);
  for (const connected of [undefined, null, 'none', false]) noNumbers(spoiled(1, { connected }), /^start 2: it does not say whether somebody/);
  for (const connected of ['yes', 'unknown']) noNumbers(spoiled(1, { connected }), /^start 2: written down as counting, but: /);
  noNumbers(spoiled(1, { stopped }), /^start 2: written down as counting, but: stopped by the owner/);
  for (const key of ['who', 'when', 'why']) noNumbers(spoiled(1, { why: 'x', stopped: { ...stopped, [key]: ' ' } }), /^start 2: stopped without who, when and why/);
  // A run that is in order cannot be left out, whatever is written next to it.
  noNumbers(spoiled(1, { why: 'too slow' }), /^start 2: written down as not counting \(too slow\), but nothing is wrong/);
  noNumbers(spoiled(1, { why: undefined }), /^start 2: written down as not counting/);
  noNumbers(recorded([start(), start(text(noDone(onReal()))), start()]), /^start 2: written down as counting, but: it broke off/);
  noNumbers(checkRecord([{ run: 1, app, connected: 'no', why: null, sha256: app }], () => null), /^start 1: its output is not there/);
  noNumbers(recorded([start(), start(), start(text(onReal({}, { build: 'Y' })))]), /not from the same Mac/);
  const twice = start();
  noNumbers(recorded([twice, start(), twice]), /^one run is there twice/);
});
