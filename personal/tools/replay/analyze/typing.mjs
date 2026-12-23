// Typing and small updates. Definitions and pass lines: ../README.md.
import zlib from 'node:zlib';
import { Picture, disjoint, percentile, verdict } from './recording.mjs';

const TRIPS = [50, 100, 150];    // ms, simulated round trips
const NEEDS = [1, 2, 3];         // right guesses in a row before one is shown
const TRIP = 100;
const NEED = 2;
const ALIKE = 0.80;              // cosine similarity of the ink
const ASIDE = 1;                 // px
const CARET_OFF = 2;             // px
const COLOUR_OFF = 64;           // of 255
const EDGE = 1.5;                // line heights
const BLANK = 0.15;              // most ink a blank cell may have, of 1
const HIT = 0.60;
const WRONG = 0.01;
const USABLE = 0.98;
const KEYS = 500;
const SMALL = 8192;              // bytes
const AREA_HEAD = 16;            // bytes per area
const SMALL_SHARE = 0.80;
const COVERED = 0.99;
const TAIL = 200_000;            // us after the last key that still count as typing
const NO_CHANGE = 50_000;        // us after which a key that changed nothing counts as seen

// The rules as they are now, and as they were first written. Both are applied
// to every recording, each by a viewer of its own that learns, guesses and is
// judged by its own rules alone; what was loosened and why: ../README.md.
//   rim: px at the edge of a cell or line that may hold a neighbour's ink
//   softened: letters are softened before they are compared
const NOW = { rim: 2, softened: true };
const FIRST = { rim: 0, softened: false };

const NOT_DRAWN = new Set(['Return', 'Tab', 'Backspace', 'Left', 'Right', 'Up', 'Down']);
const RESETS = new Set(['Return', 'Tab', 'Left', 'Right', 'Up', 'Down']);
const CLOSERS = new Set([')', ']', '}', '"', "'"]);

// No ink, apart from what a neighbour may have left in the rim.
function isBlank({ ink, w, h }, { rim }) {
  const side = Math.min(rim, (w - 1) >> 1);
  const edge = Math.min(rim, (h - 1) >> 1);
  for (let y = edge; y < h - edge; y++) {
    for (let x = side; x < w - side; x++) if (ink[y * w + x] >= BLANK) return false;
  }
  return true;
}

// Ink: how far each pixel is from the background, 0 to 1, and its mean colour.
export function inkOf(picture, background, x, y, w, h) {
  const ink = new Float32Array(w * h);
  const colour = [0, 0, 0];
  let sum = 0;
  for (let v = 0; v < h; v++) {
    for (let u = 0; u < w; u++) {
      const px = x + u;
      const py = y + v;
      if (px < 0 || py < 0 || px >= picture.width || py >= picture.height) continue;
      const i = (py * picture.width + px) * 4;
      let far = 0;
      for (let c = 0; c < 3; c++) far = Math.max(far, Math.abs(picture.data[i + c] - background[c]));
      const value = far / 255;
      ink[v * w + u] = value;
      sum += value;
      for (let c = 0; c < 3; c++) colour[c] += value * picture.data[i + c];
    }
  }
  return { ink, w, h, sum, colour: colour.map((c) => (sum > 0 ? c / sum : 0)) };
}

// The ink moved by a part of a pixel, as a viewer would draw it.
export function moved(cell, dx, dy) {
  const { ink, w, h } = cell;
  const get = (x, y) => (x < 0 || y < 0 || x >= w || y >= h ? 0 : ink[y * w + x]);
  const out = new Float32Array(w * h);
  const x0 = Math.floor(-dx);
  const y0 = Math.floor(-dy);
  const fx = -dx - x0;
  const fy = -dy - y0;
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      out[y * w + x] = (1 - fy) * ((1 - fx) * get(x + x0, y + y0) + fx * get(x + x0 + 1, y + y0))
        + fy * ((1 - fx) * get(x + x0, y + y0 + 1) + fx * get(x + x0 + 1, y + y0 + 1));
    }
  }
  return out;
}

// The ink with some of it spread over the pixels around, 1-2-1 each way. The
// picture of a thin letter depends on where between the pixels it lies.
export function soft(ink, w, h) {
  const get = (x, y) => (x < 0 || y < 0 || x >= w || y >= h ? 0 : ink[y * w + x]);
  const out = new Float32Array(w * h);
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      let sum = 0;
      for (let v = -1; v <= 1; v++) {
        for (let u = -1; u <= 1; u++) sum += (2 - Math.abs(u)) * (2 - Math.abs(v)) * get(x + u, y + v);
      }
      out[y * w + x] = sum / 16;
    }
  }
  return out;
}

export function alike(a, b) {
  let ab = 0;
  let aa = 0;
  let bb = 0;
  for (let i = 0; i < a.length; i++) {
    ab += a[i] * b[i];
    aa += a[i] * a[i];
    bb += b[i] * b[i];
  }
  return aa > 0 && bb > 0 ? ab / Math.sqrt(aa * bb) : 0;
}

const cellWidth = (x, advance) => Math.max(1, Math.floor(x + advance - 0.5) - Math.floor(x));

// The picture of one typed character, cut where the caret was before it.
function cut(picture, background, [x, y, h], advance) {
  const left = Math.floor(x);
  const top = Math.floor(y);
  const cell = inkOf(picture, background, left, top, cellWidth(x, advance), Math.round(h));
  return { ...cell, advance, fx: x - left, fy: y - top };
}

// How a drawn character compares with the real picture at the same place.
export function compare(picture, background, glyph, x, y, rules) {
  const left = Math.floor(x);
  const top = Math.floor(y);
  const { w, h } = glyph;
  const real = (aside) => inkOf(picture, background, left + aside, top, w, h);
  if (isBlank(glyph, rules)) return { alike: isBlank(real(0), rules) ? 1 : 0, colour: 0 };
  const look = (ink) => (rules.softened ? soft(ink, w, h) : ink);
  const drawn = look(moved(glyph, x - left - glyph.fx, y - top - glyph.fy));
  let best = { alike: 0, colour: 0 };
  for (let aside = -ASIDE; aside <= ASIDE; aside++) {
    const { ink, colour } = real(aside);
    const score = alike(drawn, look(ink));
    if (score > best.alike) best = { alike: score, colour: Math.max(...colour.map((c, i) => Math.abs(c - glyph.colour[i]))) };
  }
  return best;
}

// A viewer that draws ahead of the host, for one round trip and one number of
// right guesses before it shows any.
class Viewer {
  constructor(trip, need, rules = NOW) {
    Object.assign(this, { trip, need, rules, known: new Map(), confirmed: -1, epoch: 0, streak: 0, guesses: [], scores: [] });
    this.count = { right: 0, wrong: 0, colour: 0, hidden: 0 };
    this.why = {};
    this.wrongKeys = [];
  }

  press(k, keys, start) {
    const key = keys[k];
    while (this.confirmed + 1 < k && keys[this.confirmed + 1].seen <= key.t - this.trip * 1000) {
      this.confirmed++;
      const done = keys[this.confirmed];
      const guess = this.guesses[this.confirmed];
      if (guess.outcome && guess.epoch === this.epoch) {
        if (guess.outcome === 'wrong') { this.epoch++; this.streak = 0; }
        else this.streak++;
      }
      if (done.glyph) this.known.set(done.key, done.glyph);
    }
    if (RESETS.has(key.key)) { this.epoch++; this.streak = 0; }
    this.guesses[k] = this.guess(k, keys, start);
  }

  // What one key would do with the caret at x: a character to draw, or why not.
  step({ key, field }, x, base) {
    if (NOT_DRAWN.has(key)) return { why: 'key that is never drawn' };
    const glyph = this.known.get(key);
    if (!glyph) return { why: 'character not seen yet' };
    if (CLOSERS.has(key) && base.textAfter.get(this.rules)) return { why: 'closing bracket or quote before text' };
    if (x + glyph.advance + EDGE * base.after[2] > field[0] + field[2]) return { why: 'near the right edge' };
    return { glyph };
  }

  guess(k, keys, start) {
    const base = this.confirmed >= 0 ? keys[this.confirmed] : start;
    let [x] = base.after;
    for (let i = this.confirmed + 1; i < k; i++) {        // still on their way
      const { glyph } = this.step(keys[i], x, base);
      if (!glyph) return { why: 'place of the caret unknown' };
      x += glyph.advance;
    }
    const { glyph, why } = this.step(keys[k], x, base);
    if (!glyph) return { why };
    return { glyph, x, y: base.after[1], epoch: this.epoch, shown: this.streak >= this.need };
  }

  judge(k, key, outcomeOf) {
    const guess = this.guesses[k];
    if (guess.glyph) guess.outcome = outcomeOf(guess);
    if (!key.usable) return;
    if (!guess.glyph) this.why[guess.why] = (this.why[guess.why] ?? 0) + 1;
    else if (!guess.shown) this.count.hidden++;
    else {
      this.count[guess.outcome]++;
      if (guess.outcome === 'wrong') this.wrongKeys.push(k);
    }
  }
}

// What a frame really changes: number of pixels, how many of them macOS
// reported, and the reported areas trimmed to them.
function changes(picture, frame, areas) {
  const boxes = areas.map(() => [Infinity, Infinity, -1, -1]);
  let all = 0;
  let covered = 0;
  picture.apply(frame, (x, y, w, h, raw) => {
    for (let v = 0; v < h; v++) {
      const row = ((y + v) * picture.width + x) * 4;
      if (raw.compare(picture.data, row, row + w * 4, v * w * 4, (v + 1) * w * 4) === 0) continue;
      for (let u = 0; u < w; u++) {
        const a = (v * w + u) * 4;
        const b = row + u * 4;
        if (raw[a] === picture.data[b] && raw[a + 1] === picture.data[b + 1] && raw[a + 2] === picture.data[b + 2]) continue;
        all++;
        const i = areas.findIndex(([ax, ay, aw, ah]) => x + u >= ax && x + u < ax + aw && y + v >= ay && y + v < ay + ah);
        if (i < 0) continue;
        covered++;
        const box = boxes[i];
        box[0] = Math.min(box[0], x + u);
        box[1] = Math.min(box[1], y + v);
        box[2] = Math.max(box[2], x + u + 1);
        box[3] = Math.max(box[3], y + v + 1);
      }
    }
  });
  return {
    all, covered,
    trimmed: boxes.filter(([, , x1]) => x1 >= 0).map(([x0, y0, x1, y1]) => [x0, y0, x1 - x0, y1 - y0]),
  };
}

// Bytes to send these areas as they are.
export function packed(picture, areas) {
  let bytes = 0;
  for (const [x, y, w, h] of areas) {
    const rgb = Buffer.allocUnsafe(w * h * 3);
    let o = 0;
    for (let v = y; v < y + h; v++) {
      for (let i = (v * picture.width + x) * 4, end = i + w * 4; i < end; i += 4) {
        rgb[o++] = picture.data[i + 2];
        rgb[o++] = picture.data[i + 1];
        rgb[o++] = picture.data[i];
      }
    }
    bytes += zlib.deflateSync(rgb, { level: 1 }).length + AREA_HEAD;
  }
  return bytes;
}

export function analyzeTyping(scene, meta) {
  const s = scene.scale;
  const picture = new Picture(scene);
  const scaled = (list) => list.map((v) => v * s);
  const keys = scene.events.filter((e) => e.e === 'key')
    .map((e) => ({ t: e.t, key: e.key, before: scaled(e.before), after: scaled(e.after), field: scaled(e.field) }));
  if (keys.length === 0) return { keys: 0, verdict: verdict(false), small: { verdict: verdict(false) } };

  const main = new Viewer(TRIP, NEED);
  const first = new Viewer(TRIP, NEED, FIRST);
  const others = TRIPS.flatMap((trip) => NEEDS.map((need) => new Viewer(trip, need)))
    .filter((v) => v.trip !== TRIP || v.need !== NEED);
  const viewers = [main, first, ...others];
  const small = { shows: [], showsTrimmed: [], every: [], everyTrimmed: [] };
  let changedPixels = 0;
  let coveredPixels = 0;
  let next = 0;

  // The margin left of the text, on the caret's line.
  const backgroundOf = (field, [, y, h]) => {
    const i = (Math.floor(y + h / 2) * picture.width + Math.floor(field[0]) - 3) * 4;
    return [picture.data[i], picture.data[i + 1], picture.data[i + 2]];
  };
  const caretAt = ([x, y, h]) => {
    const px = Math.floor(x + (meta.caretWidth * s) / 2);
    const i = (Math.floor(y + h / 2) * picture.width + px) * 4;
    const [r, g, b] = meta.caret;
    return Math.abs(picture.data[i] - b) <= 40 && Math.abs(picture.data[i + 1] - g) <= 40
      && Math.abs(picture.data[i + 2] - r) <= 40;
  };
  // Ink from just right of the caret to the end of the field.
  const restOfLine = (background, [x, y, h], field) => {
    const left = Math.ceil(x + meta.caretWidth * s) + 1;
    return inkOf(picture, background, left, Math.floor(y), Math.max(1, Math.floor(field[0] + field[2]) - left), Math.round(h));
  };
  // Whether there is text, by each set of rules.
  const hasText = (cell) => new Map([NOW, FIRST].map((rules) => [rules, !isBlank(cell, rules)]));

  while (next < scene.frames.length && scene.frames[next].t < keys[0].t) picture.apply(scene.frames[next++]);
  const { before, field } = keys[0];
  const start = { after: before, textAfter: hasText(restOfLine(backgroundOf(field, before), before, field)) };

  keys.forEach((key, k) => {
    const background = backgroundOf(key.field, key.before);
    const restBefore = restOfLine(background, key.before, key.field);
    for (const viewer of viewers) viewer.press(k, keys, start);

    const until = keys[k + 1]?.t ?? key.t + TAIL;
    const stays = Math.hypot(key.after[0] - key.before[0], key.after[1] - key.before[1]) < 0.5;
    let seen = null;
    for (; next < scene.frames.length && scene.frames[next].t < until; next++) {
      const frame = scene.frames[next];
      const areas = disjoint(frame.dirty, scene.width, scene.height);
      const change = changes(picture, frame, areas);
      if (change.all === 0) continue;
      changedPixels += change.all;
      coveredPixels += change.covered;
      const bytes = packed(picture, areas);
      const trimmed = packed(picture, change.trimmed);
      small.every.push(bytes);
      small.everyTrimmed.push(trimmed);
      if (seen === null && (stays || caretAt(key.after))) {
        seen = frame.t;
        small.shows.push(bytes);
        small.showsTrimmed.push(trimmed);
      }
    }
    key.usable = seen !== null || stays;
    key.seen = seen ?? key.t + NO_CHANGE;
    key.textAfter = hasText(restOfLine(background, key.after, key.field));

    const advance = key.after[0] - key.before[0];
    // One character: the caret moved right, by no more than the line is high.
    const one = Math.abs(key.after[1] - key.before[1]) < 0.5 && advance > 0.5 && advance <= key.before[2];
    if (key.usable && !NOT_DRAWN.has(key.key) && one) key.glyph = cut(picture, background, key.before, advance);

    // Most viewers draw the same character at the same place.
    const looks = [];
    const lookOf = ({ glyph, x, y }, rules) => {
      let found = looks.find((l) => l.rules === rules && l.glyph === glyph && l.x === x && l.y === y);
      if (!found) looks.push(found = { rules, glyph, x, y, ...compare(picture, background, glyph, x, y, rules) });
      return found;
    };
    const restAlike = (rules) => {
      if (isBlank(restBefore, rules)) return true;
      const after = restOfLine(background, key.after, key.field);
      const w = Math.min(after.w, restBefore.w);
      const shift = key.after[0] - key.before[0]
        - (Math.ceil(key.after[0] + meta.caretWidth * s) - Math.ceil(key.before[0] + meta.caretWidth * s));
      const crop = (cell) => {                            // without the ink of the lines above and below
        const h = cell.h - 2 * rules.rim;
        const ink = new Float32Array(w * h);
        for (let y = 0; y < h; y++) for (let x = 0; x < w; x++) ink[y * w + x] = cell.ink[(y + rules.rim) * cell.w + x];
        return { ink, w, h };
      };
      return alike(moved(crop(restBefore), shift, 0), crop(after).ink) >= ALIKE;
    };
    const rests = new Map();
    const restMoved = (rules) => {
      if (!rests.has(rules)) rests.set(rules, restAlike(rules));
      return rests.get(rules);
    };
    for (const viewer of viewers) {
      viewer.judge(k, key, (guess) => {
        const caret = Math.abs(guess.x + guess.glyph.advance - key.after[0]) <= CARET_OFF
          && Math.abs(guess.y - key.after[1]) <= CARET_OFF;
        const look = lookOf(guess, viewer.rules);
        if (caret && !isBlank(guess.glyph, viewer.rules)) viewer.scores.push(look.alike);
        if (!caret || look.alike < ALIKE || !restMoved(viewer.rules)) return 'wrong';
        return look.colour > COLOUR_OFF ? 'colour' : 'right';
      });
    }
  });

  const usable = keys.filter((k) => k.usable).length;
  const known = scene.complete && keys.length >= KEYS && usable >= USABLE * keys.length;
  const row = (v) => ({
    trip: v.trip, need: v.need, hit: v.count.right / usable, wrong: v.count.wrong / usable, colour: v.count.colour / usable,
    hidden: v.count.hidden / usable, notDrawn: v.why, wrongKeys: v.wrongKeys,
  });
  const judged = (v) => {
    const r = row(v);
    return {
      ...r, alike: { n: v.scores.length, p5: percentile(v.scores, 0.05), min: percentile(v.scores, 0) },
      verdict: verdict(known, r.hit >= HIT && r.wrong <= WRONG),
    };
  };
  const share = (list) => (list.length ? list.filter((b) => b <= SMALL).length / list.length : null);
  const covered = changedPixels ? coveredPixels / changedPixels : null;
  const summary = (list) => ({ n: list.length, share: share(list), p50: percentile(list, 0.5), p95: percentile(list, 0.95) });
  const smallKnown = scene.complete && keys.length >= KEYS && small.shows.length >= 0.9 * KEYS && covered >= COVERED;
  return {
    keys: keys.length, usable, ...judged(main), first: judged(first), others: others.map(row),
    small: {
      covered, perKey: summary(small.shows), perKeyTrimmed: summary(small.showsTrimmed),
      every: summary(small.every), everyTrimmed: summary(small.everyTrimmed),
      verdict: verdict(smallKnown, share(small.shows) >= SMALL_SHARE && share(small.every) >= SMALL_SHARE),
      verdictTrimmed: verdict(smallKnown, share(small.showsTrimmed) >= SMALL_SHARE && share(small.everyTrimmed) >= SMALL_SHARE),
    },
  };
}

