// Window drag and filter switch. Definitions and pass lines: ../README.md.
import { Picture, percentile, verdict } from './recording.mjs';

const MAX_DELAY = 50;      // ms, the largest constant delay that is tried
const LIMIT = 4;           // px
const REST = 250_000;      // us of rest before the final place counts
const MOVED = 10;          // px, less is a click, not a drag
const DRAGS = 20;
const BOUNCES = 1 / 20;
const SWITCHES = 20;
const SWITCH_LIMIT = 50;   // ms
const OFF = 32;            // of 255: a pixel this far off has changed
const SAMPLE = 8;          // every 8th frame of a drag is compared with the window at rest

// Centre of the window's magenta square, or null when it is not (all) there.
export function findMark(picture, size) {
  const { data, width, height } = picture;
  const magenta = (x, y) => {
    const i = (y * width + x) * 4;
    return Math.max(0, Math.min(data[i], data[i + 2]) - data[i + 1]);
  };
  const step = Math.max(1, Math.floor(size / 2));
  for (let y = step; y < height; y += step) {
    for (let x = step; x < width; x += step) {
      if (magenta(x, y) < 200) continue;
      const reach = Math.ceil(size) + 2;
      let sum = 0;
      let sumX = 0;
      let sumY = 0;
      for (let v = Math.max(0, y - reach); v < Math.min(height, y + reach); v++) {
        for (let u = Math.max(0, x - reach); u < Math.min(width, x + reach); u++) {
          const m = magenta(u, v);
          sum += m;
          sumX += m * (u + 0.5);
          sumY += m * (v + 0.5);
        }
      }
      const whole = Math.abs(sum / 255 - size * size) <= 0.05 * size * size;
      return whole ? { x: sumX / sum, y: sumY / sum } : null;
    }
  }
  return null;
}

// Last entry at or before t.
function at(list, t) {
  let low = 0;
  let high = list.length;
  while (low < high) {
    const mid = (low + high) >> 1;
    if (list[mid].t <= t) low = mid + 1;
    else high = mid;
  }
  return low > 0 ? list[low - 1] : null;
}

function findDrags(scene, places) {
  const mouse = scene.events.filter((e) => e.e === 'mouse');
  const windows = scene.events.filter((e) => e.e === 'window');
  const targets = scene.events.filter((e) => e.e === 'target');
  const last = Math.max(scene.frames.at(-1)?.t ?? 0, scene.events.at(-1)?.t ?? 0);
  const drags = [];
  for (let i = 1; i < mouse.length; i++) {
    if (!mouse[i].down || mouse[i - 1].down) continue;
    const press = mouse[i];
    let j = i;
    while (j + 1 < mouse.length && mouse[j].down) j++;
    if (mouse[j].down) break;                     // still held at the end
    const release = mouse[j];
    const nextPress = mouse.slice(j + 1).find((m) => m.down);
    const nextTarget = targets.find((e) => e.t > release.t);
    const end = Math.min(nextPress?.t ?? last, nextTarget?.t ?? last);
    const from = at(places, press.t);
    const window = at(windows, press.t);
    const to = at(places, end);
    if (!from || !window || !to) continue;
    if (Math.hypot(to.x - from.x, to.y - from.y) <= MOVED) continue;
    const moves = mouse.slice(i, j + 1).find((m) => m.x !== press.x || m.y !== press.y);
    drags.push({
      press, release, from, to, window, end,
      moved: moves?.t ?? release.t,
      rested: end - release.t >= REST,
      samples: mouse.slice(i, j + 1),
    });
  }
  return drags;
}

// Where the viewer would have drawn the mark for the mouse at time t.
function predict(drag, t, scene, clamp) {
  const m = at(drag.samples, Math.min(t, drag.release.t)) ?? drag.press;
  const { scale, menuBar } = scene;
  let top = drag.window.y + (m.y - drag.press.y);
  if (clamp) top = Math.max(top, menuBar);
  return {
    x: drag.from.x + (m.x - drag.press.x) * scale,
    y: drag.from.y + (top - drag.window.y) * scale,
  };
}

const distance = (a, b) => Math.hypot(a.x - b.x, a.y - b.y);

function errors(drags, places, scene, delay, clamp) {
  const out = [];
  for (const drag of drags) {
    for (const place of drag.places) {
      if (place.t > drag.release.t + delay) break;
      out.push(distance(place, predict(drag, place.t - delay, scene, clamp)));
    }
  }
  return out;
}

const mean = (list) => list.reduce((a, b) => a + b, 0) / list.length;

// Share of the window's own pixels that look different after it moved:
// the title bar, and everything below it.
function repainted(rest, picture, drag, place, scene, title) {
  const { width, height, scale } = scene;
  const inset = 16;                                // points: rounded corners
  const dx = Math.round(place.x - drag.from.x);
  const dy = Math.round(place.y - drag.from.y);
  const w = drag.window;
  const part = (top, bottom) => {
    let all = 0;
    let off = 0;
    for (let y = Math.ceil(top * scale); y < Math.floor(bottom * scale); y++) {
      if (y < 0 || y >= height || y + dy < 0 || y + dy >= height) continue;
      for (let x = Math.ceil((w.x + inset) * scale); x < Math.floor((w.x + w.w - inset) * scale); x++) {
        if (x < 0 || x >= width || x + dx < 0 || x + dx >= width) continue;
        const a = (y * width + x) * 4;
        const b = ((y + dy) * width + x + dx) * 4;
        all++;
        if (Math.abs(rest[a] - picture.data[b]) > OFF || Math.abs(rest[a + 1] - picture.data[b + 1]) > OFF
          || Math.abs(rest[a + 2] - picture.data[b + 2]) > OFF) off++;
      }
    }
    return all ? off / all : 0;
  };
  return { title: part(w.y + 2, w.y + title - 1), content: part(w.y + title + 1, w.y + w.h - inset) };
}

export function analyzeDrag(scene, meta) {
  const size = meta.mark * scene.scale;
  const picture = new Picture(scene);
  const places = [];
  let lost = 0;
  for (const frame of scene.frames) {
    picture.apply(frame);
    const mark = findMark(picture, size);
    if (mark) places.push({ t: frame.t, x: mark.x, y: mark.y });
    else lost++;
  }
  const all = findDrags(scene, places);
  const drags = all.filter((d) => d.rested);
  for (const drag of drags) drag.places = places.filter((p) => p.t >= drag.moved && p.t <= drag.release.t + MAX_DELAY * 1000);
  const frames = drags.reduce((n, d) => n + d.places.length, 0);
  const known = scene.complete && drags.length >= DRAGS && frames >= DRAGS * 10;
  const result = { drags: drags.length, withoutRest: all.length - drags.length, frames, framesWithoutMark: lost };
  if (frames === 0) return { ...result, verdict: verdict(false) };

  let delay = 0;
  let best = Infinity;
  for (let ms = 0; ms <= MAX_DELAY; ms++) {
    const e = mean(errors(drags, places, scene, ms * 1000, true));
    if (e < best - 1e-9) { best = e; delay = ms; }
  }
  const p = (list) => ({ p50: percentile(list, 0.5), p95: percentile(list, 0.95), max: percentile(list, 1) });
  const off = drags.map((d) => distance(d.to, predict(d, d.release.t, scene, true)));
  const bounces = off.filter((d) => d > LIMIT).length;
  const error = p(errors(drags, places, scene, delay * 1000, true));
  Object.assign(result, {
    delayMs: delay,
    error,
    errorWithoutDelay: p(errors(drags, places, scene, 0, true)),
    errorWithoutMenuBarRule: p(errors(drags, places, scene, delay * 1000, false)),
    // About the same in every drag: macOS lets the pointer move a little
    // before the window starts to follow.
    atRest: p(off),
    bounces,
    verdict: verdict(known, error.p95 <= LIMIT && bounces <= BOUNCES * drags.length),
  });

  // Second pass: the window's own picture while it moves.
  const again = new Picture(scene);
  const title = [];
  const content = [];
  let d = 0;
  let rest = null;
  let n = 0;
  for (const frame of scene.frames) {
    while (d < drags.length && frame.t > drags[d].release.t) { d++; rest = null; }
    if (d < drags.length && frame.t >= drags[d].moved && !rest) { rest = Buffer.from(again.data); n = 0; }
    again.apply(frame);
    if (!rest || n++ % SAMPLE !== 0) continue;
    const place = places.find((q) => q.t === frame.t);
    if (!place) continue;
    const share = repainted(rest, again, drags[d], place, scene, meta.title);
    title.push(share.title);
    content.push(share.content);
  }
  result.repainted = { frames: title.length, title: p(title), content: p(content) };
  return result;
}

export function analyzeFilter(scene, meta) {
  const size = meta.mark * scene.scale;
  const picture = new Picture(scene);
  const switches = scene.events.filter((e) => e.e === 'filter');
  const seen = scene.frames.map((frame) => {
    picture.apply(frame);
    return { cb: frame.cb, window: findMark(picture, size) !== null };
  });
  const times = { out: [], back: [] };
  let missed = 0;
  switches.forEach((s, i) => {
    const until = switches[i + 1]?.t ?? Infinity;
    const first = seen.find((f) => f.cb > s.t && f.cb <= until && f.window === s.window);
    if (first) times[s.window ? 'back' : 'out'].push((first.cb - s.t) / 1000);
    else missed++;
  });
  const p = (list) => ({ n: list.length, p50: percentile(list, 0.5), p95: percentile(list, 0.95), max: percentile(list, 1) });
  const out = p(times.out);
  return {
    out, back: p(times.back), missed,
    verdict: verdict(scene.complete && missed === 0 && out.n >= SWITCHES, out.p95 <= SWITCH_LIMIT),
  };
}
