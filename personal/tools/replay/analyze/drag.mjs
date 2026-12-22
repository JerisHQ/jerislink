// Window drag and filter switch. Definitions and pass lines: ../README.md.
import { Picture, percentile, verdict } from './recording.mjs';

const MAX_DELAY = 100;     // ms, the largest constant delay that is tried
const SLACK = 4_000;       // us, the host may read the mouse this much earlier or later
const NEAR = 25_000;       // us, a picture this near shows a part of the way
const UNSEEN = 0.05;       // of the way
const LIMIT = 4;           // px
const REST = 250_000;      // us of rest before the final place counts
const MOVED = 10;          // px, less is a click, not a drag
const DRAGS = 20;
const BOUNCES = 1 / 20;
const SWITCHES = 20;
const SWITCH_LIMIT = 50;   // ms
const TOLERANCE = 40;      // of 255, for a colour the recorder checks; the same there
const MAGENTA = 255 - 2 * TOLERANCE;    // the least there is in a square the recorder accepts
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
      if (magenta(x, y) < MAGENTA) continue;
      const reach = Math.ceil(size) + 2;
      let most = 0;
      let sum = 0;
      let sumX = 0;
      let sumY = 0;
      for (let v = Math.max(0, y - reach); v < Math.min(height, y + reach); v++) {
        for (let u = Math.max(0, x - reach); u < Math.min(width, x + reach); u++) {
          const m = magenta(u, v);
          most = Math.max(most, m);
          sum += m;
          sumX += m * (u + 0.5);
          sumY += m * (v + 0.5);
        }
      }
      const whole = Math.abs(sum / most - size * size) <= 0.05 * size * size;
      return whole ? { x: sumX / sum, y: sumY / sum } : null;
    }
  }
  return null;
}

// Index of the last entry at or before t, or -1.
function lastAt(list, t) {
  let low = 0;
  let high = list.length;
  while (low < high) {
    const mid = (low + high) >> 1;
    if (list[mid].t <= t) low = mid + 1;
    else high = mid;
  }
  return low - 1;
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
    const from = places[lastAt(places, press.t)];
    const window = windows[lastAt(windows, press.t)];
    const to = places[lastAt(places, end)];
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

// Where the viewer would have drawn the mark for this place of the mouse.
function predict(drag, m, { scale, menuBar }, clamp = true) {
  let top = drag.window.y + (m.y - drag.press.y);
  if (clamp) top = Math.max(top, menuBar);
  return {
    x: drag.from.x + (m.x - drag.press.x) * scale,
    y: drag.from.y + (top - drag.window.y) * scale,
  };
}

const distance = (a, b) => Math.hypot(a.x - b.x, a.y - b.y);

// How far the window is from where the viewer would have drawn it for the
// mouse at time t, or up to `slack` earlier or later.
function off(place, drag, t, scene, { slack = SLACK, clamp } = {}) {
  let i = Math.max(0, lastAt(drag.samples, t - slack));
  let least = Infinity;
  do least = Math.min(least, distance(place, predict(drag, drag.samples[i], scene, clamp)));
  while (drag.samples[++i]?.t <= t + slack);
  return least;
}

const errors = (drags, scene, delay, options) => drags.flatMap((drag) => drag.places
  .filter((place) => place.t <= drag.release.t + delay)
  .map((place) => off(place, drag, place.t - delay, scene, options)));

// Share of the way that no picture with the mark shows.
function unseen(drags, scene, delay) {
  let way = 0;
  let missing = 0;
  for (const drag of drags) {
    const spots = drag.samples.map((m) => predict(drag, m, scene));
    for (let i = 1; i < spots.length; i++) {
      const step = distance(spots[i], spots[i - 1]);
      const t = drag.samples[i].t + delay;
      way += step;
      if (step > 0 && !drag.places.some((p) => Math.abs(p.t - t) <= NEAR)) missing += step;
    }
  }
  return missing / way;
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

  // The delay with the smallest mean error; of equal ones, the one with the
  // smallest error at exactly that delay.
  let delay = 0;
  let best = [Infinity, Infinity];
  for (let ms = 0; ms <= MAX_DELAY; ms++) {
    const e = [{}, { slack: 0 }].map((options) => mean(errors(drags, scene, ms * 1000, options)));
    if (e[0] < best[0] - 1e-9 || (e[0] < best[0] + 1e-9 && e[1] < best[1])) { best = e; delay = ms; }
  }
  const p = (list) => ({ p50: percentile(list, 0.5), p95: percentile(list, 0.95), max: percentile(list, 1) });
  const atRest = drags.map((d) => off(d.to, d, d.release.t, scene));
  const bounces = atRest.filter((d) => d > LIMIT).length;
  const error = p(errors(drags, scene, delay * 1000));
  const missing = unseen(drags, scene, delay * 1000);
  Object.assign(result, {
    delayMs: delay,
    error,
    errorAtOneDelay: p(errors(drags, scene, delay * 1000, { slack: 0 })),
    errorWithoutDelay: p(errors(drags, scene, 0, { slack: 0 })),
    errorWithoutMenuBarRule: p(errors(drags, scene, delay * 1000, { clamp: false })),
    // About the same in every drag: macOS lets the pointer move a little
    // before the window starts to follow.
    atRest: p(atRest),
    bounces,
    unseen: missing,
    verdict: verdict(known && missing <= UNSEEN, error.p95 <= LIMIT && bounces <= BOUNCES * drags.length),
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

// Whether the backdrop's patches are where they should be. A picture without
// them (black, say) tells nothing about the window.
function right(picture, { patches, scale }) {
  return patches.every(({ colour, x, y }) => {
    const i = (Math.floor(y * scale) * picture.width + Math.floor(x * scale)) * 4;
    return colour.every((v, k) => Math.abs(picture.data[i + 2 - k] - v) <= TOLERANCE);
  });
}

export function analyzeFilter(scene, meta) {
  const size = meta.mark * scene.scale;
  const picture = new Picture(scene);
  const switches = scene.events.filter((e) => e.e === 'filter');
  const all = scene.frames.map((frame) => {
    picture.apply(frame);
    return { cb: frame.cb, right: right(picture, meta), window: findMark(picture, size) !== null };
  });
  const seen = all.filter((f) => f.right);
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
    out, back: p(times.back), missed, wrong: all.length - seen.length,
    verdict: verdict(scene.complete && missed === 0 && out.n >= SWITCHES, out.p95 <= SWITCH_LIMIT),
  };
}
