// Made-up recordings in the recorder's format, with known answers.
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';

export function random(seed) {
  let a = seed >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = a;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

export class Canvas {
  constructor(width, height, [r, g, b] = [255, 255, 255]) {
    this.width = width;
    this.height = height;
    this.data = Buffer.alloc(width * height * 4, Buffer.from([b, g, r, 255]));
  }

  // Fills a rectangle; edges may lie inside a pixel.
  fill(x0, y0, w, h, [r, g, b]) {
    const x1 = Math.min(this.width, x0 + w);
    const y1 = Math.min(this.height, y0 + h);
    const whole = [Math.max(0, Math.ceil(x0)), Math.floor(x1)];
    const pixel = Buffer.from([b, g, r, 255]);
    for (let y = Math.max(0, Math.floor(y0)); y < y1; y++) {
      const down = Math.min(y + 1, y1) - Math.max(y, y0);
      for (let x = Math.max(0, Math.floor(x0)); x < x1; x++) {
        if (down === 1 && x === whole[0] && whole[1] > whole[0]) {
          this.data.fill(pixel, (y * this.width + x) * 4, (y * this.width + whole[1]) * 4);
          x = whole[1] - 1;
          continue;
        }
        const part = down * (Math.min(x + 1, x1) - Math.max(x, x0));
        const i = (y * this.width + x) * 4;
        this.data[i] = Math.round(this.data[i] + (b - this.data[i]) * part);
        this.data[i + 1] = Math.round(this.data[i + 1] + (g - this.data[i + 1]) * part);
        this.data[i + 2] = Math.round(this.data[i + 2] + (r - this.data[i + 2]) * part);
      }
    }
  }
}

const BAND = 64;
const BACKDROP = [40, 60, 70];
const WINDOW = { w: 90, h: 54 };              // points
const WHITE = [235, 235, 235];
const MARK = 20;                              // points from the window's edges

export class Maker {
  constructor(dir, meta) {
    fs.mkdirSync(dir, { recursive: true });
    this.dir = dir;
    this.meta = {
      format: 1, tool: 'org.jeris.jerislink.replay-recorder', kind: 'made up', scenes: [], complete: true, mark: 10, title: 14, caret: [0, 122, 255], caretWidth: 1, menuBar: 12, scale: 2,
      backdrop: BACKDROP,
      patches: [{ colour: [255, 0, 0], x: 6, y: 20 }, { colour: [255, 255, 0], x: 314, y: 170 }], ...meta,
    };
  }

  scene(name) {
    const [width, height] = this.meta.stream;
    const events = [];
    const frames = [];
    const packs = [];
    let last = Buffer.alloc(width * height * 4);
    let offset = 0;
    return {
      event: (t, e, fields) => events.push({ t: Math.round(t), e, ...fields }),
      show: (t, canvas, { dirty, cb = t + 3000, stored = true } = {}) => {
        const boxes = [];
        const changed = [];
        for (let y = 0; stored && y < height; y += BAND) {
          const h = Math.min(BAND, height - y);
          let from = width;
          let to = -1;
          for (let v = y; v < y + h; v++) {
            const o = v * width * 4;
            if (canvas.data.compare(last, o, o + width * 4, o, o + width * 4) === 0) continue;
            for (let x = 0; x < width; x++) {
              if (canvas.data.readUInt32LE(o + x * 4) !== last.readUInt32LE(o + x * 4)) {
                from = Math.min(from, x);
                to = Math.max(to, x);
              }
            }
          }
          if (to < 0) continue;
          const w = to - from + 1;
          const raw = Buffer.concat(Array.from({ length: h }, (_, v) => {
            const o = ((y + v) * width + from) * 4;
            return canvas.data.subarray(o, o + w * 4);
          }));
          const pack = zlib.deflateSync(raw, { level: 1 });
          boxes.push([from, y, w, h, offset, pack.length]);
          changed.push([from, y, w, h]);
          packs.push(pack);
          offset += pack.length;
        }
        if (stored) last = Buffer.from(canvas.data);
        frames.push({ t: Math.round(t), cb: Math.round(cb), dirty: dirty ?? changed, boxes, stored });
      },
      end: (t, complete = true) => {
        events.push({ t: Math.round(t), e: 'end' });
        const lines = (list) => list.map((v) => JSON.stringify(v) + '\n').join('');
        fs.writeFileSync(path.join(this.dir, `${name}.events.jsonl`), lines(events));
        fs.writeFileSync(path.join(this.dir, `${name}.frames.jsonl`), lines(frames));
        fs.writeFileSync(path.join(this.dir, `${name}.pixels`), Buffer.concat(packs));
        this.meta.scenes.push({ name, complete, frames: frames.length });
        this.meta.complete &&= complete;
        fs.writeFileSync(path.join(this.dir, 'meta.json'), JSON.stringify(this.meta));
      },
    };
  }
}

const FRAME = 1e6 / 60;

// Drags of a small window. `host` says where the host puts it:
// host({ drag, t, dx, dy, part, released }) returns the window's move in points
// (part: how much of the drag's time is over), and may add { hidden: true }
// (the mark is not in the picture), { half: true } (half of it is covered),
// { lost: true } (no picture at all) or { colour } (of the mark in this one).
// back: after these drags there is a new target, and then the window is put
// back in the middle.
// window: whether the place of the window is written down.
export function makeDrags(maker, {
  drags = 20, lag = 23_000, rest = 400_000, host = (h) => h, up = [], back = [], colour = [255, 0, 255], window = true, complete = true,
} = {}) {
  const { scale, mark, menuBar } = maker.meta;
  const scene = maker.scene('drag');
  const next = random(7);
  let at = { x: 30, y: 60 };
  let t = 100_000;
  const show = (when, { x, y }, look = {}) => {
    const c = new Canvas(...maker.meta.stream, BACKDROP);
    c.fill(x * scale, y * scale, WINDOW.w * scale, WINDOW.h * scale, WHITE);
    if (!look.hidden) c.fill((x + MARK) * scale, (y + MARK) * scale, mark * scale, mark * scale, look.colour ?? colour);
    if (look.half) c.fill((x + MARK + mark / 2) * scale, (y + MARK) * scale, mark * scale / 2, mark * scale, WHITE);
    scene.show(when, c);
    if (window) scene.event(Math.max(0, when - 2000), 'window', { x, y, ...WINDOW });
  };
  show(1000, at);
  let frame = 50_000;
  for (let n = 0; n < drags; n++) {
    const to = up.includes(n) ? { x: 60 + 40 * next(), y: 2 } : { x: 20 + 180 * next(), y: 20 + 80 * next() };
    const press = { x: at.x + 30, y: at.y + 6 };
    const samples = [{ t, ...press, down: true }];
    const steps = 60;
    for (let i = 1; i <= steps; i++) {
      const ease = 0.5 - Math.cos((Math.PI * i) / steps) / 2;
      samples.push({ t: t + 40_000 + i * 8_000, x: press.x + (to.x - at.x) * ease, y: press.y + (to.y - at.y) * ease, down: true });
    }
    const last = samples.at(-1);
    const release = { ...last, t: last.t + 30_000, down: false };
    samples.push(release);
    for (const s of samples) scene.event(s.t, 'mouse', { x: s.x, y: s.y, down: s.down });
    const mouseAt = (when) => samples.filter((s) => s.t <= when).at(-1) ?? samples[0];
    const end = release.t + (typeof rest === 'function' ? rest(n) : rest);
    let shown = at;
    for (; frame < end; frame += FRAME) {
      const late = typeof lag === 'function' ? lag(Math.round(frame / FRAME)) : lag;
      const m = mouseAt(Math.min(frame - late, release.t));
      const part = (frame - late - t) / (release.t - t);
      const move = host({ drag: n, dx: m.x - press.x, dy: m.y - press.y, part, released: part >= 1, t: frame });
      const place = { x: at.x + move.dx, y: Math.max(menuBar, at.y + move.dy) };
      if (move.lost || (place.x === shown.x && place.y === shown.y)) continue;
      shown = place;
      show(frame, place, move);
    }
    at = shown;
    if (end - release.t >= 250_000 && n + 1 < drags) scene.event(end, 'target', { n: n + 1 });
    t = end + 1000;
    if (back.includes(n)) {
      at = { x: 110, y: 60 };
      show(end + 20_000, at);
      t = end + 500_000;
    }
  }
  scene.end(t, complete);
}

// Filter switches with the given delays in milliseconds: out, back, out, ...
// (null: the picture after that switch never comes).
// A picture shows the window ('there'), the backdrop where it was ('gone'),
// nothing at all ('black'), the window with one half of its mark covered
// ('half') or all of it ('covered'), or the backdrop where the mark was and
// the rest of the window ('hole'). [x, y, w, h]: the backdrop, with only this
// part of the window left (points from the window's corner).
// first: [ms, one of these], a picture that comes before the right one.
// out: what the pictures show from then on instead of 'gone'.
// colour: of the mark.
export function makeSwitches(maker, delays, { first, out = 'gone', window = true, colour = [255, 0, 255], complete = true } = {}) {
  const { scale, mark, patches } = maker.meta;
  const scene = maker.scene('filter');
  const place = { x: 80, y: 40, ...WINDOW };
  const paint = (what, tick) => {
    if (what === 'black') return new Canvas(...maker.meta.stream, [0, 0, 0]);
    const c = new Canvas(...maker.meta.stream, BACKDROP);
    const fill = (x, y, w, h, colour) => c.fill(x * scale, y * scale, w * scale, h * scale, colour);
    for (let x = 63; x < c.width / scale; x += 63) fill(x, 0, 1 / scale, c.height / scale, [90, 110, 120]);
    for (let y = 63; y < c.height / scale; y += 63) fill(0, y, c.width / scale, 1 / scale, [90, 110, 120]);
    fill(5 + (tick % 20) / 2, 5, 4, 4, [250, 250, 250]);
    for (const patch of patches) fill(patch.x - 4, patch.y - 4, 8, 8, patch.colour);
    if (what === 'gone') return c;
    const [left, top, w, h] = Array.isArray(what) ? what : [0, 0, place.w, place.h];
    fill(place.x + left, place.y + top, w, h, WHITE);
    const [x, y] = [place.x + MARK, place.y + MARK];
    if (what === 'there' || what === 'half') fill(x, y, mark, mark, colour);
    if (what === 'half') fill(x, y, mark / 2, mark, WHITE);
    if (what === 'hole') fill(x, y, mark, mark, BACKDROP);
    return c;
  };
  let t = 100_000;
  let there = true;
  let tick = 0;
  const show = (at, what) => scene.show(at - 5000, paint(what, tick++), { cb: at });
  scene.show(1000, paint('there', tick++));
  for (const delay of delays) {
    const [before, after] = there ? ['there', out] : [out, 'there'];
    there = !there;
    if (window) scene.event(t - 1, 'window', place);
    scene.event(t, 'filter', { n: tick, window: there });
    show(t + 1000, before);                                 // still on its way: old filter
    if (first) show(t + first[0] * 1000, first[1]);
    if (delay !== null) show(t + delay * 1000, after);
    t += 350_000;
  }
  scene.end(t, complete);
}

// A character: four bars whose place depends on the character, inside its line.
function glyph(char) {
  const next = random(char.codePointAt(0) * 7919 + 13);
  return Array.from({ length: 4 }, () => [0.08 + 0.55 * next(), 0.12 + 0.5 * next(), 0.12 + 0.25 * next(), 0.08 + 0.3 * next()]);
}

// Types `text` in one line after another ("\n" starts a line).
// edit({ k, char, line, col }) may return { echo: false } (nothing appears),
// { extra: 'xy' } (the app adds text before the caret), { colour },
// { as: 'x' } (another character appears), or { over: true } (the character
// replaces the next one, the rest stays).
// tail: text that stands to the right of the caret from the start.
// spill: every second character of the alphabet leaves some ink in the cell
// after it and in the line below.
// thin: every character is one line, one pixel wide and never between two pixels.
// foot: something above every line reaches into its top pixels, near the right
// edge of the field and far from the text, and never moves.
export function makeTyping(maker, name, text, {
  gap = 130_000, late = 12_000, edit = () => ({}), dirty, colour = () => [30, 30, 30], tail = '', spill = false, thin = false, foot = false, noise = 0, complete = true,
} = {}) {
  const { scale, caret, caretWidth } = maker.meta;
  const scene = maker.scene(name);
  const field = [8, 14, maker.meta.stream[0] / scale - 16, maker.meta.stream[1] / scale - 20];
  const advance = 7.23;
  const height = 16;
  const lines = [[]];
  const next = random(99);
  const place = () => [field[0] + lines.at(-1).length * advance, field[1] + (lines.length - 1) * height, height];
  const paint = () => {
    const c = new Canvas(...maker.meta.stream, [250, 250, 250]);
    const put = (char, x, y, ink) => {
      if (char === ' ') return;
      if (thin) {
        const [[gx, gy, , gh]] = glyph(char);
        c.fill(Math.round((x + gx * advance) * scale), Math.round((y + gy * height) * scale), 1, Math.round(gh * height * scale), ink);
        return;
      }
      for (const [gx, gy, gw, gh] of glyph(char)) c.fill((x + gx * advance) * scale, (y + gy * height) * scale, gw * advance * scale, gh * height * scale, ink);
      if (!spill || char.codePointAt(0) % 2) return;
      c.fill(Math.floor((x + advance) * scale), (y + 0.4 * height) * scale, 1, 0.2 * height * scale, [130, 130, 130]);
      c.fill(Math.floor(x * scale), (y + height) * scale, advance, 1, [130, 130, 130]);
    };
    lines.forEach((line, row) => line.forEach(({ char, ink }, col) => put(char, field[0] + col * advance, field[1] + row * height, ink)));
    const [x, y] = place();
    [...tail].forEach((char, i) => put(char, x + i * advance, y, [30, 30, 30]));
    if (foot) lines.forEach((_, row) => c.fill((field[0] + field[2]) * scale - 12, (field[1] + row * height) * scale, 10, 1, [130, 130, 130]));
    c.fill(Math.floor(x * scale), y * scale, caretWidth * scale + 1, height * scale, caret);
    return c;
  };
  let t = 200_000;
  scene.show(1000, paint());
  [...text].forEach((char, k) => {
    const before = place();
    const { echo = true, extra = '', as = char, over = false, colour: ink } = edit({ k, char, line: lines.length - 1, col: lines.at(-1).length }) ?? {};
    if (char === '\n') lines.push([]);
    else if (echo) for (const c of as + extra) lines.at(-1).push({ char: c, ink: ink ?? colour(k) });
    if (over) tail = tail.slice(1);
    if (lines.length * height > field[3]) lines.splice(0, lines.length, [], []);
    scene.event(t, 'key', { n: k, key: char === '\n' ? 'Return' : char, before, after: place(), field });
    if (echo) {
      const c = paint();
      if (noise) {
        const [x, y] = place();
        for (let v = 0; v < height * scale; v++) {
          for (let u = 0; u < noise; u++) c.fill(Math.floor(x * scale) + 8 + u, Math.floor(y * scale) + v, 1, 1, [255 * next(), 255 * next(), 255 * next()]);
        }
      }
      scene.show(t + late, c, { dirty: dirty?.(place(), scale) });
    }
    t += gap;
  });
  scene.end(t, complete);
  return { advance, field };
}
