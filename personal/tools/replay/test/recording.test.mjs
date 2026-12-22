import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { Picture, area, disjoint, percentile, readMeta } from '../analyze/recording.mjs';
import { analyzeFilter } from '../analyze/drag.mjs';
import { analyze } from '../analyze/run.mjs';
import { Canvas, makeDrags, makeSwitches } from './synth.mjs';
import { maker, run } from './help.mjs';

test('percentiles are nearest rank', () => {
  const list = [5, 1, 4, 2, 3, 6, 7, 8, 9, 10];
  assert.equal(percentile(list, 0.5), 5);
  assert.equal(percentile(list, 0.95), 10);
  assert.equal(percentile(Array.from({ length: 20 }, (_, i) => i + 1), 0.95), 19);
  assert.equal(percentile([], 0.5), null);
});

test('overlapping areas are counted once and stay inside the picture', () => {
  const rects = disjoint([[0, 0, 10, 10], [5, 5, 10, 10], [95, 95, 20, 20], [200, 0, 5, 5]], 100, 100);
  assert.equal(area(rects), 100 + 75 + 25);
  const seen = new Set();
  for (const [x, y, w, h] of rects) {
    for (let v = y; v < y + h; v++) for (let u = x; u < x + w; u++) {
      assert.ok(!seen.has(v * 1000 + u), 'no pixel twice');
      seen.add(v * 1000 + u);
    }
  }
  assert.deepEqual(disjoint([[1.2, 1.2, 1, 1]], 10, 10), [[1, 1, 2, 2]]);
});

test('every stored picture comes back exactly', () => {
  const m = maker();
  const scene = m.scene('drag');
  const pictures = [];
  const c = new Canvas(640, 360);
  for (let i = 0; i < 6; i++) {
    c.fill(37 * i, 29 * i, 50, 70, [40 * i, 255 - 40 * i, 7 * i]);
    scene.show(1000 * (i + 1), c);
    pictures.push(Buffer.from(c.data));
  }
  scene.end(7000);
  run(m, 'drag', (s) => {
    const p = new Picture(s);
    s.frames.forEach((frame, i) => { p.apply(frame); assert.ok(p.data.equals(pictures[i]), `picture ${i}`); });
  });
});

test('a cut pixels file is an error, not a result', () => {
  const m = maker();
  makeSwitches(m, [20, 20]);
  fs.truncateSync(path.join(m.dir, 'filter.pixels'), 40);
  assert.throws(() => run(m, 'filter', analyzeFilter), /ends too early/);
});

test('run: one result for each scene, and a missing scene is not a pass', () => {
  const m = maker();
  makeSwitches(m, Array.from({ length: 40 }, () => 20));
  const r = analyze(m.dir);
  assert.equal(r.scenes.filter.verdict, 'pass');
  assert.equal(r.scenes.drag, undefined);
  assert.equal(r.verdicts['window drag'], 'cannot tell');
  assert.equal(r.verdicts['typing'], 'cannot tell');
  assert.ok(r.text.includes('cannot tell'));
});

test('run: a scene that cannot be read is no result, and the others stay', () => {
  const m = maker();
  makeDrags(m, { drags: 2 });
  makeSwitches(m, Array.from({ length: 40 }, () => 20));
  const file = path.join(m.dir, 'drag.frames.jsonl');
  const frames = fs.readFileSync(file, 'utf8').trim().split('\n').map((line) => JSON.parse(line));
  frames[7].t = frames[5].t;
  fs.writeFileSync(file, frames.map((f) => JSON.stringify(f) + '\n').join(''));
  const r = analyze(m.dir);
  assert.equal(r.verdicts['window drag'], 'cannot tell');
  assert.equal(r.verdicts['filter switch'], 'pass');
  assert.match(r.text, /drag: frame 7 is older than the one before/);
});

test('typing.json: three documents of 500 keys', () => {
  const docs = JSON.parse(fs.readFileSync(new URL('../typing.json', import.meta.url), 'utf8'));
  assert.deepEqual(Object.keys(docs), ['english', 'code', 'terminal']);
  for (const steps of Object.values(docs)) {
    assert.equal(steps.reduce((n, s) => n + (s.type ? [...s.type].length : 0), 0), 500);
  }
});
