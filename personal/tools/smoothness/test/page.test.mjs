// node --test personal/tools/smoothness/test/page.test.mjs
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { loadCore, loadPage, render, sha256, goldenFromPage, FakeCanvas } from './page-core.mjs';

const JLS = loadCore();
const golden = JSON.parse(readFileSync(new URL('../golden.json', import.meta.url), 'utf8'));
const tiles = JLS.makeTiles((w, h) => new FakeCanvas(w, h));

// Independent mulberry32 in BigInt, to check the Math.imul version.
function mulberryRef(seed) {
  const M = 0xFFFFFFFFn;
  let a = BigInt(seed);
  return () => {
    a = (a + 0x6D2B79F5n) & M;
    let t = a;
    t = ((t ^ (t >> 15n)) * (t | 1n)) & M;
    t = (t ^ ((t + (((t ^ (t >> 7n)) * (t | 61n)) & M)) & M)) & M;
    return Number((t ^ (t >> 14n)) & M);
  };
}

// Reads the barcode of a frame the way a probe does, from cell centres.
function readWords(px, W, L) {
  const lum = (x, y) => { const i = (y * W + x) * 4; return (77 * px[i] + 150 * px[i + 1] + 29 * px[i + 2]) >> 8; };
  const out = [];
  for (let w = 0; w < 5; w++) {
    let v = 0;
    for (let c = 0; c < 20; c++) {
      const cx = L.barX + c * L.k + (L.k >> 1);
      const a = lum(cx, L.barY + 2 * w * L.k + (L.k >> 1));
      const b = lum(cx, L.barY + (2 * w + 1) * L.k + (L.k >> 1));
      assert.ok(Math.abs(a - b) > 200, 'row and inverse row differ');
      v = (v << 1) | (a < b ? 1 : 0);
    }
    out.push(v >>> 0);
  }
  return out;
}
const pixel = (px, W, x, y) => { const i = (y * W + x) * 4; return [px[i], px[i + 1], px[i + 2]]; };

test('golden.json is what the page draws now', () => {
  assert.deepEqual(JSON.parse(JSON.stringify(goldenFromPage(JLS))), golden);
});

test('prng is mulberry32', () => {
  for (const seed of [0, 1, 0x5EED0001, 0xFFFFFFFF]) {
    const a = JLS.prng(seed), b = mulberryRef(seed);
    for (let i = 0; i < 1000; i++) assert.equal(a(), b());
  }
});

test('gray code round trip and one bit per step', () => {
  for (let n = 0; n < 70000; n++) {
    assert.equal(JLS.ungray(JLS.gray(n)), n);
    const d = JLS.gray(n) ^ JLS.gray(n + 1);
    assert.equal(d & (d - 1), 0);
  }
  assert.equal(JLS.gray(0xFFFF) ^ JLS.gray(0), 0x8000);
});

test('layout sizes', () => {
  const L = JLS.layout(1920, 1080, 4);
  assert.equal(L.k, 16); assert.equal(L.B, 192); assert.equal(L.patchS, 160);
  assert.deepEqual([L.s1, L.s2, L.s4, L.box], [6, 4, 2, 120]);
  assert.deepEqual([...L.fx], [16, 1920 - 128, 16, 1920 - 128]);
  assert.deepEqual([...L.fy], [16, 16, 1080 - 128, 1080 - 128]);
  assert.ok(L.ok);
  const H = JLS.layout(4032, 2268, 8);
  assert.deepEqual([H.k, H.s1, H.s2, H.s4, H.box, H.patchS], [32, 12, 8, 4, 240, 320]);
  assert.ok(H.ok);
  assert.ok(!JLS.layout(799, 600, 4).ok);
  assert.ok(JLS.layout(800, 384, 4).ok);
  assert.ok(!JLS.layout(800, 383, 4).ok);
  assert.ok(!JLS.layout(1920, 1080, 16).ok);
});

test('words pack the state', () => {
  const w = JLS.words({ id: 0x12345, mode: 4, missed: 0x10001, keyCount: 17, lag10: 99999, W: 4032, H: 2268, dpr4: 8 });
  assert.equal(w[0], (JLS.gray(0x2345) << 4) | 4);
  assert.equal(w[1], (1 << 4) | 1);
  assert.equal(w[2], (65535 << 4) | 0xA);
  assert.equal(w[3], (4032 << 4) | 8);
  assert.equal(w[4], (2268 << 4) | JLS.VERSION);
  assert.equal(JLS.words({ id: 0, mode: 0, missed: 0, keyCount: 0, lag10: -5, W: 1, H: 1, dpr4: 1 })[2], 0xA);
  for (const v of w) assert.ok(v < (1 << 20));
});

test('frame: barcode, finders, patch read back', () => {
  for (const c of JLS.GOLDEN_CASES) {
    const st = JLS.goldenState(c);
    const px = render(JLS, st, tiles);
    const L = JLS.layout(c.W, c.H, c.dpr4);
    assert.deepEqual(readWords(px, c.W, L), [...JLS.words(st)], c.name);
    // Finder: along its middle row, 1:1:3:1:1 of k (black white black white black).
    for (let f = 0; f < 4; f++) {
      const y = L.fy[f] + 3 * L.k + 1;
      const seq = [];
      for (let x = L.fx[f] - L.k; x < L.fx[f] + 8 * L.k; x++) seq.push(pixel(px, c.W, x, y)[0] < 128 ? 1 : 0);
      const runs = [];
      for (const b of seq) { if (runs.length && runs[runs.length - 1][0] === b) runs[runs.length - 1][1]++; else runs.push([b, 1]); }
      const k = L.k;
      assert.deepEqual(runs, [[0, k], [1, k], [0, k], [1, 3 * k], [0, k], [1, k], [0, k]], c.name + ' finder ' + f);
    }
    const mid = pixel(px, c.W, L.patchX + (L.patchS >> 1), L.patchY + (L.patchS >> 1));
    assert.deepEqual(mid, c.patch ? [0, 0, 0] : [255, 255, 255], c.name + ' patch');
  }
});

test('frame: modes move by the stated step', () => {
  const W = 800, H = 600, L = JLS.layout(W, H, 4);
  for (const [mode, step] of [[1, L.s1], [4, L.s4]]) {
    const st = { ...JLS.goldenState({ mode, id: 300, W, H, dpr4: 4, patch: 0 }) };
    const a = render(JLS, st, tiles), b = render(JLS, { ...st, id: 301 }, tiles);
    for (const y of [L.B, L.B + 100, H - 10 * L.k]) {
      for (let x = 0; x + step < W; x += 7) assert.deepEqual(pixel(b, W, x, y), pixel(a, W, x + step, y), 'mode ' + mode);
    }
  }
  const st0 = JLS.goldenState({ mode: 3, id: 1, W, H, dpr4: 4, patch: 0 });
  assert.equal(sha256(render(JLS, st0, tiles).subarray(L.B * W * 4)), sha256(render(JLS, { ...st0, id: 999 }, tiles).subarray(L.B * W * 4)));
  // Light box: left edge at id * s2, bouncing.
  const boxLeft = (id) => {
    const px = render(JLS, { ...st0, mode: 2, id }, tiles);
    const y = L.B + Math.floor((H - L.B - L.box) / 2) + 5;
    for (let x = 0; x < W; x++) if (pixel(px, W, x, y)[0] === 240) return x;
    return -1;
  };
  assert.equal(boxLeft(0), 0);
  assert.equal(boxLeft(10), 10 * L.s2);
  const range = W - L.box;
  assert.equal(boxLeft(range / L.s2), range);
  assert.equal(boxLeft(range / L.s2 + 1), range - L.s2);
});

test('frame: too small a canvas is all red', () => {
  const px = render(JLS, JLS.goldenState({ mode: 1, id: 0, W: 400, H: 300, dpr4: 4, patch: 0 }), tiles);
  assert.deepEqual(pixel(px, 400, 200, 150), [200, 0, 0]);
});

test('sha256hex matches node crypto', () => {
  for (const n of [0, 1, 55, 56, 63, 64, 65, 1000]) {
    const b = new Uint8Array(n).map((_, i) => (i * 31 + 7) & 255);
    assert.equal(JLS.sha256hex(b), sha256(b));
  }
});

test('page ?selftest=1 reports the golden hashes', () => {
  const p = loadPage({ search: '?selftest=1' });
  const r = JSON.parse(p.els.selftest.textContent);
  assert.equal(r.version, golden.version);
  assert.deepEqual(r.cases, golden.cases.map((c) => ({ name: c.name, sha256: c.sha256 })));
});

test('page runtime: a digit key starts a new lag average', () => {
  const p = loadPage({ search: '?mode=0', dpr: 1, innerWidth: 1000, innerHeight: 600 });
  const L = JLS.layout(1000, 600, 4);
  const lag10 = () => readWords(p.canvas.data, 1000, L)[2] >>> 4;
  p.frame(1000);
  p.key('KeyJ', 1000); p.frame(1016);
  p.key('KeyJ', 1024); p.frame(1032);
  assert.equal(lag10(), 120, 'mean of 16 and 8 ms');
  p.key('Digit0', 1040); p.frame(1048);
  assert.equal(lag10(), 0, 'the same content key again clears it');
  p.key('KeyJ', 1060); p.frame(1064);
  assert.equal(lag10(), 40, 'only the keys of this set');
  p.key('KeyJ', 1070); p.key('Digit2', 1075); p.frame(1080);
  assert.equal(lag10(), 100, 'a J key on the same frame counts for the new set');
});

test('page runtime: only an empty lag average reads 0', () => {
  const p = loadPage({ search: '?mode=0', dpr: 1, innerWidth: 1000, innerHeight: 600 });
  const L = JLS.layout(1000, 600, 4);
  const lag10 = () => readWords(p.canvas.data, 1000, L)[2] >>> 4;
  p.frame(1000);
  assert.equal(lag10(), 0, 'no key yet');
  p.key('KeyJ', 1017); p.frame(1016);
  assert.equal(lag10(), 1, 'a key with no lag at all');
  p.frame(1032);
  assert.equal(lag10(), 1, 'and it stays');
  p.key('Digit0', 1040); p.frame(1048);
  assert.equal(lag10(), 0, 'empty again after a content key');
});

test('page runtime: size, J key, digits, missed frames, lag', () => {
  const p = loadPage({ search: '?mode=2', dpr: 2, innerWidth: 1000, innerHeight: 600 });
  assert.equal(p.canvas.width, 2000); assert.equal(p.canvas.height, 1200);
  assert.equal(p.canvas.style.width, '1000px');
  const L = JLS.layout(2000, 1200, 8);
  const read = () => {
    const w = readWords(p.canvas.data, 2000, L);
    const patch = pixel(p.canvas.data, 2000, L.patchX + 5, L.patchY + 5)[0] === 0 ? 1 : 0;
    return { id: JLS.ungray(w[0] >>> 4), mode: w[0] & 15, missed: w[1] >>> 4, keys: w[1] & 15, lag10: w[2] >>> 4, W: w[3] >>> 4, dpr4: w[3] & 15, H: w[4] >>> 4, ver: w[4] & 15, patch };
  };
  p.frame(1000);
  assert.deepEqual(read(), { id: 1, mode: 2, missed: 0, keys: 0, lag10: 0, W: 2000, dpr4: 8, H: 1200, ver: JLS.VERSION, patch: 0 });
  assert.ok(p.key('KeyJ', 1005));
  assert.ok(p.key('KeyJ', 1006, true), 'auto-repeat is swallowed and not counted');
  p.frame(1000 + 16.667);
  let r = read();
  assert.deepEqual([r.id, r.keys, r.patch, r.lag10], [2, 1, 1, 117]);
  p.key('Digit4', 1020);
  p.key('KeyX', 1021);
  p.frame(1000 + 4 * 16.667); // two vsyncs missed
  r = read();
  assert.deepEqual([r.id, r.mode, r.missed, r.patch], [3, 4, 2, 1]);
  p.key('KeyJ', 1060); p.key('KeyJ', 1061);
  p.frame(1000 + 5 * 16.667);
  r = read();
  assert.deepEqual([r.keys, r.patch], [3, 1]);
  p.key('Digit9', 1090);
  p.frame(1000 + 6 * 16.667);
  assert.equal(read().mode, 4);
  p.resize(1200, 700, 1);
  p.frame(1000 + 7 * 16.667);
  assert.deepEqual([p.canvas.width, p.canvas.height], [1200, 700]);
});
