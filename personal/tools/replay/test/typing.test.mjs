import test from 'node:test';
import assert from 'node:assert/strict';
import { alike, analyzeTyping, moved } from '../analyze/typing.mjs';
import { makeTyping } from './synth.mjs';
import { maker, near, run, text } from './help.mjs';

// The same rules without pictures: every key is on the screen before the next.
function rightGuesses(typed, need) {
  const known = new Set();
  let streak = 0;
  let right = 0;
  for (const c of typed) {
    if (c === '\n') { streak = 0; continue; }
    if (known.has(c)) { if (streak >= need) right++; streak++; }
    known.add(c);
  }
  return right;
}

test('typing: a plain echo is guessed right by the rules, and never wrong', () => {
  const m = maker();
  makeTyping(m, 'typing-english', text);
  const r = run(m, 'typing-english', analyzeTyping);
  assert.equal(r.keys, 500);
  assert.equal(r.usable, 500);
  assert.equal(Math.round(r.hit * 500), rightGuesses(text, 2));
  assert.equal(r.wrong, 0);
  assert.equal(r.colour, 0);
  assert.equal(r.verdict, 'pass');
  const numbers = ({ hit, wrong, colour, hidden, notDrawn, verdict }) => ({ hit, wrong, colour, hidden, notDrawn, verdict });
  assert.deepEqual(numbers(r.first), numbers(r), 'nothing here that the first rules judge differently');
  const other = (trip, need) => r.others.find((o) => o.trip === trip && o.need === need);
  assert.equal(Math.round(other(100, 1).hit * 500), rightGuesses(text, 1));
  assert.equal(Math.round(other(100, 3).hit * 500), rightGuesses(text, 3));
  assert.ok(other(150, 2).hit < r.hit, 'a longer round trip shows fewer');
  assert.ok(other(150, 2).wrong === 0);
  const all = r.hit + r.wrong + r.colour + r.hidden + Object.values(r.notDrawn).reduce((a, b) => a + b, 0) / 500;
  near(all, 1, 1e-9, 'every key counted once');
});

test('typing: nothing on the screen (password) is never shown as a guess', () => {
  const m = maker();
  const quiet = (k) => k >= 200 && k < 260;
  const typed = text.slice(0, 199) + '\n' + text.slice(0, 33) + text.slice(0, 26) + '\n' + text.slice(260);
  makeTyping(m, 'typing-terminal', typed.slice(0, 500), { edit: ({ k, char }) => (quiet(k) && char !== '\n' ? { echo: false } : {}) });
  const r = run(m, 'typing-terminal', analyzeTyping);
  assert.equal(r.wrong, 0);
  assert.equal(r.usable, 500);
});

test('typing: 57 % right fails, 62 % passes', () => {
  for (const [length, want] of [[6, 'fail'], [7, 'pass']]) {
    const m = maker();
    const typed = ('abcdefgh'.slice(0, length) + '\n').repeat(90).slice(0, 500);
    makeTyping(m, 'typing-english', typed);
    const r = run(m, 'typing-english', analyzeTyping);
    near(r.hit, (length - 2) / (length + 1), 0.02, 'hit');
    assert.equal(r.wrong, 0);
    assert.equal(r.verdict, want);
  }
});

test('typing: text the app adds by itself makes the guess wrong', () => {
  const m = maker();
  const at = [60, 131, 300];                             // past the first 2 of a line
  makeTyping(m, 'typing-code', text, { edit: ({ k }) => (at.includes(k) ? { extra: 'xy' } : {}) });
  const r = run(m, 'typing-code', analyzeTyping);
  assert.deepEqual(r.wrongKeys, at);
  assert.ok(r.hit < rightGuesses(text, 2) / 500, 'a wrong guess hides the next ones');
  assert.equal(r.verdict, 'pass');
  const often = maker();
  const many = [45, 80, 115, 150, 185, 220];
  makeTyping(often, 'typing-code', text, { edit: ({ k }) => (many.includes(k) ? { extra: 'xy' } : {}) });
  const bad = run(often, 'typing-code', analyzeTyping);
  assert.deepEqual(bad.wrongKeys, many);
  assert.equal(bad.verdict, 'fail');
});

test('typing: a key that does nothing makes its guess wrong, and the next one', () => {
  const m = maker();
  makeTyping(m, 'typing-code', text, { edit: ({ k }) => (k === 131 ? { echo: false } : {}) });
  const r = run(m, 'typing-code', analyzeTyping);
  // Key 132 comes 130 ms later. 100 ms of that is the round trip, and only
  // after 50 ms without a change is it known that nothing will come.
  assert.deepEqual(r.wrongKeys, [131, 132]);
});

test('typing: another letter than the typed one makes the guess wrong', () => {
  const m = maker();
  const at = 131;
  makeTyping(m, 'typing-code', text, { edit: ({ k }) => (k === at ? { as: 'x' } : {}) });
  const r = run(m, 'typing-code', analyzeTyping);
  // The viewer now takes that picture for the typed letter, until it sees the next one.
  assert.deepEqual(r.wrongKeys, [at, text.indexOf(text[at], at + 1)]);
});

test('typing: a thin letter is right wherever it falls between the pixels, though not by the first rules', () => {
  const m = maker();
  makeTyping(m, 'typing-english', text, { thin: true });
  const r = run(m, 'typing-english', analyzeTyping);
  assert.equal(r.wrong, 0);
  assert.equal(Math.round(r.hit * 500), rightGuesses(text, 2));
  assert.equal(r.verdict, 'pass');
  assert.ok(r.first.wrong > 0.05, `first rules: ${r.first.wrong} wrong`);
  assert.equal(r.first.verdict, 'fail');
});

test('typing: a new colour is counted apart, once for each character', () => {
  const m = maker();
  makeTyping(m, 'typing-code', text, { colour: (k) => (k < 272 ? [30, 30, 30] : [200, 30, 160]) });
  const r = run(m, 'typing-code', analyzeTyping);
  let streak = 0;
  const seen = new Set();
  let want = 0;
  [...text].forEach((c, k) => {
    if (c === '\n') { streak = 0; return; }
    if (k >= 272 && c !== ' ' && !seen.has(c)) { seen.add(c); if (streak >= 2) want++; }
    streak++;
  });
  assert.equal(Math.round(r.colour * 500), want);
  assert.equal(r.wrong, 0);
});

test('typing: the rest of the line has to move too', () => {
  for (const over of [[], [50]]) {
    const m = maker();
    makeTyping(m, 'typing-code', text.slice(0, 100), { tail: 'abcdefgh', edit: ({ k }) => ({ over: over.includes(k) }) });
    const r = run(m, 'typing-code', analyzeTyping);
    assert.ok(r.hit > 0.3, `hit ${r.hit}`);
    assert.deepEqual(r.wrongKeys, over);
  }
});

test('typing: ink from the character before and the line above does not count, except by the first rules', () => {
  for (const tail of ['', 'abcdefgh']) {
    const m = maker();
    makeTyping(m, 'typing-english', text, { spill: true, tail });
    const r = run(m, 'typing-english', analyzeTyping);
    assert.equal(r.wrong, 0);
    assert.equal(Math.round(r.hit * 500), rightGuesses(text, 2));
    assert.equal(r.verdict, 'pass');
    assert.ok(r.first.wrong > 0.01, `first rules: ${r.first.wrong} wrong`);
    assert.equal(r.first.verdict, 'fail');
  }
});

test('typing: ink in the top pixels of the rest of the line is text only by the first rules', () => {
  const m = maker();
  const typed = text.replaceAll('e', ')');
  makeTyping(m, 'typing-code', typed, { foot: true });
  const r = run(m, 'typing-code', analyzeTyping);
  const before = 'closing bracket or quote before text';
  assert.deepEqual([r.wrong, Math.round(r.hit * 500), r.notDrawn[before]], [0, rightGuesses(typed, 2), undefined]);
  assert.ok(r.first.notDrawn[before] > 0, 'first rules: no closing bracket drawn');
  assert.equal(r.first.hit, 0, 'first rules: the rest of the line should have moved, so no guess is right');
});

test('typing: text cut short, or shown after the next key: cannot tell', () => {
  const few = maker();
  makeTyping(few, 'typing-english', text.slice(0, 480));
  assert.equal(run(few, 'typing-english', analyzeTyping).verdict, 'cannot tell');
  const stopped = maker();
  makeTyping(stopped, 'typing-english', text, { complete: false });
  assert.equal(run(stopped, 'typing-english', analyzeTyping).verdict, 'cannot tell');
  const late = maker();
  makeTyping(late, 'typing-english', text, { late: 140_000 });
  const r = run(late, 'typing-english', analyzeTyping);
  assert.ok(r.usable < 490, `usable ${r.usable}`);
  assert.equal(r.verdict, 'cannot tell');
});

test('ink moved by part of a pixel stays alike', () => {
  const cell = { w: 5, h: 3, ink: Float32Array.from([0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0]) };
  assert.deepEqual([...moved(cell, 1, 0)].slice(0, 5), [0, 0, 0, 1, 0]);
  assert.deepEqual([...moved(cell, 0.5, 0)].slice(0, 5), [0, 0, 0.5, 0.5, 0]);
  near(alike(moved(cell, 0.5, 0), moved(cell, 0.5, 0)), 1, 1e-6, 'same');
  assert.equal(alike(cell.ink, new Float32Array(15)), 0);
});
