// Loads the core of jlsmooth-page.html (between BEGIN CORE and END CORE)
// into Node, and a minimal pixel-exact 2D canvas for it to draw on.
import { readFileSync } from 'node:fs';
import { createHash } from 'node:crypto';
import vm from 'node:vm';

export const pagePath = new URL('../jlsmooth-page.html', import.meta.url);

export function loadCore() {
  const html = readFileSync(pagePath, 'utf8');
  const m = /\/\/ BEGIN CORE\n([\s\S]*?)\/\/ END CORE/.exec(html);
  if (!m) throw new Error('no BEGIN CORE / END CORE in jlsmooth-page.html');
  const sandbox = { module: { exports: null } };
  vm.runInNewContext(m[1], sandbox, { filename: 'jlsmooth-page.html#core' });
  return sandbox.module.exports;
}

// Supports only what the page uses: fillStyle 'rgb(r,g,b)', fillRect,
// drawImage(canvas, x, y) at 1:1, createImageData, putImageData and
// getImageData of the whole canvas. Setting width or height clears it, as in
// a browser.
export class FakeCanvas {
  constructor(w = 300, h = 150) { this._w = w; this._h = h; this.style = {}; this._ctx = null; this._alloc(); }
  _alloc() { this.data = new Uint8ClampedArray(this._w * this._h * 4); }
  get width() { return this._w; }
  set width(v) { this._w = v; this._alloc(); }
  get height() { return this._h; }
  set height(v) { this._h = v; this._alloc(); }
  getContext() { if (!this._ctx) this._ctx = new FakeCtx(this); return this._ctx; }
}

class FakeCtx {
  constructor(c) { this.c = c; this.rgb = [0, 0, 0]; this.imageSmoothingEnabled = true; }
  set fillStyle(s) {
    const m = /^rgb\((\d+),(\d+),(\d+)\)$/.exec(s);
    if (!m) throw new Error('fillStyle not rgb(r,g,b): ' + s);
    this.rgb = [+m[1], +m[2], +m[3]];
  }
  get fillStyle() { return 'rgb(' + this.rgb.join(',') + ')'; }
  fillRect(x, y, w, h) {
    for (const v of [x, y, w, h]) if (!Number.isInteger(v)) throw new Error('fillRect not on integers: ' + [x, y, w, h]);
    const { width: W, height: H, data: d } = this.c;
    const x0 = Math.max(0, x), y0 = Math.max(0, y), x1 = Math.min(W, x + w), y1 = Math.min(H, y + h);
    for (let yy = y0; yy < y1; yy++) {
      for (let xx = x0; xx < x1; xx++) {
        const i = (yy * W + xx) * 4;
        d[i] = this.rgb[0]; d[i + 1] = this.rgb[1]; d[i + 2] = this.rgb[2]; d[i + 3] = 255;
      }
    }
  }
  drawImage(src, x, y) {
    if (arguments.length !== 3) throw new Error('drawImage only at 1:1');
    if (!Number.isInteger(x) || !Number.isInteger(y)) throw new Error('drawImage not on integers');
    const { width: W, height: H, data: d } = this.c;
    const x0 = Math.max(0, x), y0 = Math.max(0, y), x1 = Math.min(W, x + src.width), y1 = Math.min(H, y + src.height);
    for (let yy = y0; yy < y1; yy++) {
      const si = ((yy - y) * src.width + (x0 - x)) * 4;
      d.set(src.data.subarray(si, si + (x1 - x0) * 4), (yy * W + x0) * 4);
    }
  }
  createImageData(w, h) { return { width: w, height: h, data: new Uint8ClampedArray(w * h * 4) }; }
  putImageData(img, x, y) {
    if (x !== 0 || y !== 0 || img.width !== this.c.width || img.height !== this.c.height) throw new Error('putImageData only whole canvas');
    this.c.data.set(img.data);
  }
  getImageData(x, y, w, h) {
    if (x !== 0 || y !== 0 || w !== this.c.width || h !== this.c.height) throw new Error('getImageData only whole canvas');
    return { width: w, height: h, data: new Uint8ClampedArray(this.c.data) };
  }
}

export function render(JLS, st, tiles) {
  const c = new FakeCanvas(st.W, st.H);
  JLS.drawFrame(c.getContext('2d'), st, tiles || JLS.makeTiles((w, h) => new FakeCanvas(w, h)));
  return c.data;
}

// Runs the whole page script (not just the core) against a fake window and
// document. Returns the page canvas, the key handler and a function that
// runs the next animation frame at a given time in ms.
export function loadPage({ search = '', dpr = 1, innerWidth = 800, innerHeight = 600 } = {}) {
  const html = readFileSync(pagePath, 'utf8');
  const m = /<script>\n([\s\S]*?)<\/script>/.exec(html);
  if (!m) throw new Error('no <script> in jlsmooth-page.html');
  const els = { c: new FakeCanvas(), selftest: { textContent: '' } };
  const listeners = {};
  let rafQueue = [];
  const sandbox = {
    URLSearchParams,
    location: { search },
    document: {
      getElementById: (id) => els[id],
      createElement: (t) => { if (t !== 'canvas') throw new Error(t); return new FakeCanvas(); },
    },
    window: {
      devicePixelRatio: dpr, innerWidth, innerHeight,
      addEventListener: (t, fn) => { (listeners[t] = listeners[t] || []).push(fn); },
    },
    requestAnimationFrame: (fn) => { rafQueue.push(fn); return rafQueue.length; },
  };
  vm.runInNewContext(m[1], sandbox, { filename: 'jlsmooth-page.html' });
  return {
    els, canvas: els.c,
    key(code, timeStamp, repeat = false) {
      let prevented = false;
      for (const fn of listeners.keydown || []) fn({ code, timeStamp, repeat, preventDefault() { prevented = true; } });
      return prevented;
    },
    frame(ts) { const q = rafQueue; rafQueue = []; for (const fn of q) fn(ts); },
    resize(w, h, d) { sandbox.window.innerWidth = w; sandbox.window.innerHeight = h; if (d) sandbox.window.devicePixelRatio = d; for (const fn of listeners.resize || []) fn(); },
  };
}

export const sha256 = (buf) => createHash('sha256').update(buf).digest('hex');

// Everything golden.json pins, from the page's own code.
export function goldenFromPage(JLS) {
  const tiles = JLS.makeTiles((w, h) => new FakeCanvas(w, h));
  const prng = {};
  for (const seed of JLS.SEEDS) {
    const r = JLS.prng(seed);
    prng['0x' + seed.toString(16).toUpperCase()] = Array.from({ length: 8 }, () => r());
  }
  const gray = [0, 1, 2, 3, 255, 256, 4095, 40000, 65535].map((n) => [n, JLS.gray(n)]);
  const cases = JLS.GOLDEN_CASES.map((c) => {
    const st = JLS.goldenState(c);
    return { ...c, missed: st.missed, keyCount: st.keyCount, lag10: st.lag10, words: Array.from(JLS.words(st)), sha256: sha256(render(JLS, st, tiles)) };
  });
  return {
    note: 'Written by test/gen-golden.mjs from jlsmooth-page.html. Checked by test/page.test.mjs (Node), test/run-tests.ps1 (JlSmooth.cs) and test/browser-check.mjs (a real browser). sha256 is over the RGBA bytes of the frame.',
    version: JLS.VERSION,
    tile: JLS.T,
    prng,
    gray,
    tiles: { heavy: sha256(tiles.heavy.data), still: sha256(tiles.still.data) },
    cases,
  };
}
