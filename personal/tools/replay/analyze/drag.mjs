// Window drag and filter switch. Definitions and pass lines: ../README.md.
import { PASS, Picture, percentile, verdict } from './recording.mjs';

const TOLERANCE = 40;      // of 255, for a colour the recorder checks; the same there
// The rules as they are now, and as they were first written. Both are applied
// to every recording, each on its own; what was loosened and why: ../README.md.
//   maxDelay: ms, the largest constant delay that is tried
//   slack: us, how much earlier or later the host may read the mouse
//   least: of 255, how magenta a pixel of the mark is at least
//   full: of 255, how magenta all of it is (null: as its strongest pixel)
const NOW = { maxDelay: 100, slack: 4_000, least: 255 - 2 * TOLERANCE, full: null };
const FIRST = { maxDelay: 50, slack: 0, least: 200, full: 255 };
const NEAR = 25_000;       // us, a picture this near shows a part of the way
const UNSEEN = 0.05;       // of the way
const LIMIT = 4;           // px
const REST = 250_000;      // us of rest before the final place counts
const MOVED = 10;          // px, less is a click, not a drag
const DRAGS = 20;
const BOUNCES = 1 / 20;
const SWITCHES = 20;
const SWITCH_LIMIT = 50;   // ms
const LINES = 0.10;        // of a part of the plain backdrop: the thin lines on it
const OFF = 32;            // of 255: a pixel this far off has changed
const SAMPLE = 8;          // every 8th frame of a drag is compared with the window at rest

// Centre of the window's magenta square, or null when it is not (all) there.
function findMark(picture, size, { least, full }) {
  const { data, width, height } = picture;
  const magenta = (x, y) => {
    const i = (y * width + x) * 4;
    return Math.max(0, Math.min(data[i], data[i + 2]) - data[i + 1]);
  };
  const step = Math.max(1, Math.floor(size / 2));
  for (let y = step; y < height; y += step) {
    for (let x = step; x < width; x += step) {
      if (magenta(x, y) < least) continue;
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
      const whole = Math.abs(sum / (full ?? most) - size * size) <= 0.05 * size * size;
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

const distance = (a, b) => Math.hypot(a.x - b.x, a.y - b.y);

// Every time the window was taken and let go. from, to: where its mark was last
// seen before the press, and before the end of the rest after the release.
// known: the newest picture shows the mark at both times, so it still is there.
function findDrags(scene, looks, places) {
  const mouse = scene.events.filter((e) => e.e === 'mouse');
  const windows = scene.events.filter((e) => e.e === 'window');
  const targets = scene.events.filter((e) => e.e === 'target');
  const last = Math.max(scene.frames.at(-1)?.t ?? 0, scene.events.at(-1)?.t ?? 0);
  const drags = [];
  for (let i = 0; i < mouse.length; i++) {
    if (!mouse[i].down || mouse[i - 1]?.down) continue;
    const press = mouse[i];
    let j = i;
    while (j + 1 < mouse.length && mouse[j].down) j++;
    if (mouse[j].down) break;                     // still held at the end
    const release = mouse[j];
    const nextPress = mouse.slice(j + 1).find((m) => m.down);
    const nextTarget = targets.find((e) => e.t > release.t);
    const end = Math.min(nextPress?.t ?? last, nextTarget?.t ?? last);
    const [from, to] = [press.t, end].map((t) => places[lastAt(places, t)]);
    const window = windows[lastAt(windows, press.t)];
    const moves = mouse.slice(i, j + 1).find((m) => m.x !== press.x || m.y !== press.y);
    drags.push({
      press, release, from, to, window, end,
      moved: moves?.t ?? release.t,
      far: Boolean(from && window && to) && distance(from, to) > MOVED,
      known: Boolean(window) && [press.t, end].every((t) => looks[lastAt(looks, t)]?.mark),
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

// How far the window is from where the viewer would have drawn it for the
// mouse at time t, or up to `slack` earlier or later.
function off(place, drag, t, scene, { slack, clamp }) {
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
const spread = (list) => ({ p50: percentile(list, 0.5), p95: percentile(list, 0.95), max: percentile(list, 1) });

// These drags by one set of rules: how late the host is, how far off the
// window is while it moves and at rest, and whether that is within the limits.
function measure(all, places, scene, { maxDelay, slack }) {
  const drags = all.map((drag) => ({
    ...drag, places: places.filter((p) => p.t >= drag.moved && p.t <= drag.release.t + maxDelay * 1000),
  }));
  const frames = drags.reduce((n, d) => n + d.places.length, 0);
  const result = { drags: drags.length, frames };
  if (frames === 0) return { ...result, ok: false };

  // The delay with the smallest mean error; of equal ones, the one with the
  // smallest error at exactly that delay.
  let delay = 0;
  let best = [Infinity, Infinity];
  for (let ms = 0; ms <= maxDelay; ms++) {
    const e = [slack, 0].map((us) => mean(errors(drags, scene, ms * 1000, { slack: us })));
    if (e[0] < best[0] - 1e-9 || (e[0] < best[0] + 1e-9 && e[1] < best[1])) { best = e; delay = ms; }
  }
  const error = spread(errors(drags, scene, delay * 1000, { slack }));
  const atRest = drags.map((d) => off(d.to, d, d.release.t, scene, { slack }));
  const bounces = atRest.filter((d) => d > LIMIT).length;
  return {
    ...result,
    delayMs: delay,
    error,
    errorWithoutDelay: spread(errors(drags, scene, 0, { slack: 0 })),
    errorWithoutMenuBarRule: spread(errors(drags, scene, delay * 1000, { slack, clamp: false })),
    // About the same in every drag: macOS lets the pointer move a little
    // before the window starts to follow.
    atRest: spread(atRest),
    bounces,
    unseen: unseen(drags, scene, delay * 1000),
    ok: error.p95 <= LIMIT && bounces <= BOUNCES * drags.length,
  };
}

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
  const [byNow, byFirst] = [NOW, FIRST].map((rules) => ({ rules, looks: [] }));
  for (const frame of scene.frames) {
    picture.apply(frame);
    for (const { rules, looks } of [byNow, byFirst]) looks.push({ t: frame.t, mark: findMark(picture, size, rules) });
  }
  for (const by of [byNow, byFirst]) {
    by.places = by.looks.filter((l) => l.mark).map(({ t, mark }) => ({ t, ...mark }));
    by.lost = by.looks.length - by.places.length;
    by.all = findDrags(scene, by.looks, by.places);
  }
  const enough = (m) => scene.complete && m.drags >= DRAGS && m.frames >= DRAGS * 10;

  const { places } = byNow;
  const whole = byNow.all.filter((d) => d.known && d.far);
  const drags = whole.filter((d) => d.rested);
  const withoutRest = whole.length - drags.length;
  const withoutPlace = byNow.all.filter((d) => !d.known).length;
  const { ok, ...now } = measure(drags, places, scene, NOW);
  // A drag from or to a place that is not known may have been a bounce.
  const sure = now.bounces + withoutPlace <= BOUNCES * (now.drags + withoutPlace);
  now.verdict = verdict(enough(now) && now.unseen <= UNSEEN && (sure || !ok), ok);

  // As first written: the place where the mark was last seen counts, so does
  // every drag, and each has to have its rest. What was added since only takes
  // a pass away: nearly all of the way has to be seen, and every place known.
  const all = byFirst.all.filter((d) => d.far);
  const { ok: firstOk, ...first } = measure(all, byFirst.places, scene, FIRST);
  const firstSure = first.unseen <= UNSEEN && byFirst.all.every((d) => d.known);
  first.verdict = verdict(enough(first) && all.every((d) => d.rested) && (firstSure || !firstOk), firstOk);
  first.framesWithoutMark = byFirst.lost;

  const result = { ...now, withoutRest, withoutPlace, framesWithoutMark: byNow.lost, first };
  if (drags.length === 0) return result;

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
  result.repainted = { frames: title.length, title: spread(title), content: spread(content) };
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

// Whether the plain backdrop is all over this place (points): in every part of
// it as large as the mark, nearly all pixels have the backdrop's colour.
function plain({ data, width, height }, { backdrop: [r, g, b], mark, scale }, place) {
  const size = Math.round(mark * scale);
  // Side by side from one edge; the last part ends at the other edge.
  const parts = (from, length) => {
    const [first, last] = [Math.round(from * scale), Math.round((from + length) * scale) - size];
    const list = [];
    for (let at = first; at < last; at += size) list.push(at);
    return [...list, last];
  };
  const far = (value, want) => Math.abs(value - want) > TOLERANCE;
  for (const top of parts(place.y, place.h)) {
    for (const left of parts(place.x, place.w)) {
      if (left < 0 || top < 0 || left + size > width || top + size > height) return false;
      let others = 0;
      for (let y = top; y < top + size; y++) {
        for (let i = (y * width + left) * 4, end = i + size * 4; i < end; i += 4) {
          if (far(data[i], b) || far(data[i + 1], g) || far(data[i + 2], r)) others++;
        }
      }
      if (others > LINES * size * size) return false;
    }
  }
  return true;
}

// How long every switch took to the first picture that shows it.
// windowIn(look): what a picture says about the window.
function timeSwitches(scene, looks, windowIn) {
  const switches = scene.events.filter((e) => e.e === 'filter');
  const times = { out: [], back: [] };
  let missed = 0;
  switches.forEach((s, i) => {
    const until = switches[i + 1]?.t ?? Infinity;
    const first = looks.find((l) => l.cb > s.t && l.cb <= until && windowIn(l) === (s.window ? 'there' : 'gone'));
    if (first) times[s.window ? 'back' : 'out'].push((first.cb - s.t) / 1000);
    else missed++;
  });
  const p = (list) => ({ n: list.length, ...spread(list) });
  const out = p(times.out);
  return {
    out, back: p(times.back), missed,
    verdict: verdict(scene.complete && missed === 0 && out.n >= SWITCHES, out.p95 <= SWITCH_LIMIT),
  };
}

export function analyzeFilter(scene, meta) {
  const size = meta.mark * scene.scale;
  const picture = new Picture(scene);
  const windows = scene.events.filter((e) => e.e === 'window');
  const looks = scene.frames.map((frame) => {
    picture.apply(frame);
    const [now, first] = [NOW, FIRST].map((rules) => findMark(picture, size, rules) !== null);
    const place = windows[lastAt(windows, frame.cb)];
    return {
      cb: frame.cb, now, first, right: right(picture, meta),
      empty: !(now && first) && Boolean(place) && plain(picture, meta, place),
    };
  });
  // A mark that is not (all) there is not enough for "gone": something may
  // cover it, or half of the window may be left.
  const by = (rules) => (look) => {
    if (!look.right) return 'wrong';
    if (look[rules]) return 'there';
    return look.empty ? 'gone' : 'unclear';
  };
  const now = timeSwitches(scene, looks, by('now'));
  // As first written it was enough. What was added since only takes a pass away.
  const asWritten = timeSwitches(scene, looks, (look) => (look.first ? 'there' : 'gone'));
  const first = asWritten.verdict === PASS ? timeSwitches(scene, looks, by('first')) : asWritten;
  const count = (what) => looks.filter((look) => by('now')(look) === what).length;
  return { ...now, wrong: count('wrong'), unclear: count('unclear'), first };
}
