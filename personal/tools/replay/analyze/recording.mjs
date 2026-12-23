// Reads one recording folder. Format: ../README.md.
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';

export class RecordingError extends Error {}

export function readMeta(dir) {
  const meta = JSON.parse(fs.readFileSync(path.join(dir, 'meta.json'), 'utf8'));
  if (meta.format !== 1) throw new RecordingError(`format ${meta.format}, expected 1`);
  return meta;
}

export function openScene(dir, meta, name) {
  const lines = (file) => fs.readFileSync(path.join(dir, file), 'utf8')
    .split('\n').filter(Boolean).map((line) => JSON.parse(line));
  const [width, height] = meta.stream;
  const frames = lines(`${name}.frames.jsonl`);
  for (let i = 1; i < frames.length; i++) {
    if (frames[i].t < frames[i - 1].t) throw new RecordingError(`${name}: frame ${i} is older than the one before`);
  }
  return {
    name, width, height, scale: meta.scale, menuBar: meta.menuBar, frames,
    events: lines(`${name}.events.jsonl`).sort((a, b) => a.t - b.t),
    complete: meta.scenes.some((s) => s.name === name && s.complete),
    fd: fs.openSync(path.join(dir, `${name}.pixels`), 'r'),
  };
}

export function closeScene(scene) { fs.closeSync(scene.fd); }

// The recorded picture. apply() turns it into the next stored frame.
export class Picture {
  constructor(scene) {
    this.scene = scene;
    this.width = scene.width;
    this.height = scene.height;
    this.data = Buffer.alloc(this.width * this.height * 4);
  }

  // changed (optional): called with (x, y, w, h, raw) for every box about to
  // be replaced, before its new pixels (raw) are in place.
  apply(frame, changed) {
    const row = this.width * 4;
    for (const [x, y, w, h, offset, length] of frame.boxes) {
      const packed = Buffer.alloc(length);
      if (fs.readSync(this.scene.fd, packed, 0, length, offset) !== length) {
        throw new RecordingError(`${this.scene.name}: the pixels file ends too early`);
      }
      const raw = zlib.inflateSync(packed);
      if (raw.length !== w * h * 4 || x < 0 || y < 0 || x + w > this.width || y + h > this.height) {
        throw new RecordingError(`${this.scene.name}: a box does not fit its pixels`);
      }
      if (changed) changed(x, y, w, h, raw);
      for (let r = 0; r < h; r++) raw.copy(this.data, (y + r) * row + x * 4, r * w * 4, (r + 1) * w * 4);
    }
  }
}

// Areas as whole pixels inside the picture, without overlap.
export function disjoint(rects, width, height) {
  const inside = rects.map(([x, y, w, h]) => [
    Math.max(0, Math.floor(x)), Math.max(0, Math.floor(y)),
    Math.min(width, Math.ceil(x + w)), Math.min(height, Math.ceil(y + h)),
  ]).filter(([x0, y0, x1, y1]) => x1 > x0 && y1 > y0);
  const edges = [...new Set(inside.flatMap(([, y0, , y1]) => [y0, y1]))].sort((a, b) => a - b);
  const out = [];
  for (let i = 0; i + 1 < edges.length; i++) {
    const top = edges[i];
    const bottom = edges[i + 1];
    const spans = inside.filter(([, y0, , y1]) => y0 <= top && y1 >= bottom)
      .map(([x0, , x1]) => [x0, x1]).sort((a, b) => a[0] - b[0]);
    const merged = [];
    for (const [x0, x1] of spans) {
      const last = merged[merged.length - 1];
      if (last && x0 <= last[1]) last[1] = Math.max(last[1], x1);
      else merged.push([x0, x1]);
    }
    for (const [x0, x1] of merged) {
      const above = out.find((r) => r[0] === x0 && r[2] === x1 - x0 && r[1] + r[3] === top);
      if (above) above[3] += bottom - top;
      else out.push([x0, top, x1 - x0, bottom - top]);
    }
  }
  return out;
}

export const area = (rects) => rects.reduce((sum, [, , w, h]) => sum + w * h, 0);

// Nearest rank: the smallest value with at least p of all values at or below it.
export function percentile(values, p) {
  if (values.length === 0) return null;
  const sorted = [...values].sort((a, b) => a - b);
  return sorted[Math.max(0, Math.ceil(p * sorted.length - 1e-9) - 1)];
}

export const PASS = 'pass';
export const FAIL = 'fail';
export const UNKNOWN = 'cannot tell';
export const verdict = (known, ok) => (known ? (ok ? PASS : FAIL) : UNKNOWN);
