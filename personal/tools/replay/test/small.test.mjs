import test from 'node:test';
import assert from 'node:assert/strict';
import { analyzeTyping } from '../analyze/typing.mjs';
import { makeTyping } from './synth.mjs';
import { maker, run, text } from './help.mjs';

test('small updates: areas much larger than the change only fit when trimmed', () => {
  const m = maker();
  makeTyping(m, 'typing-english', text, { dirty: () => [[0, 0, 640, 360]] });
  const r = run(m, 'typing-english', analyzeTyping).small;
  assert.equal(r.covered, 1);
  assert.equal(r.verdict, 'fail');
  assert.equal(r.verdictTrimmed, 'pass');
});

test('small updates: plain text fits, noise does not', () => {
  const plain = maker();
  makeTyping(plain, 'typing-english', text);
  assert.equal(run(plain, 'typing-english', analyzeTyping).small.verdict, 'pass');
  const noisy = maker();
  makeTyping(noisy, 'typing-english', text, { noise: 100 });
  const n = run(noisy, 'typing-english', analyzeTyping).small;
  assert.equal(n.verdict, 'fail');
  assert.equal(n.verdictTrimmed, 'fail');
});

test('small updates: areas that miss the change: cannot tell', () => {
  const m = maker();
  makeTyping(m, 'typing-english', text, { dirty: ([x, y], s) => [[x * s, y * s, 3, 32]] });
  const r = run(m, 'typing-english', analyzeTyping).small;
  assert.ok(r.covered < 0.99);
  assert.equal(r.verdict, 'cannot tell');
});
