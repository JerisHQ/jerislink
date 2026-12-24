// Reads what capture-cost printed and holds it against the lines in README.md.
//
//   node judge.mjs <output.jsonl>      prints Markdown; exits 1 when the run does not count

import fs from 'node:fs';
import { pathToFileURL } from 'node:url';

export const LINES = {
  timeMs: 50, dropPercent: 5, aloneFps: 54, updateMs: 5,
  requests: 100, rounds: 12, updates: 400, reportedPixels: 260_000,
};

const PASS = 'pass', FAIL = 'fail', UNKNOWN = 'cannot tell';
const T95 = [NaN, 12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228, 2.201];

/// Nearest rank.
export function percentile(values, p) {
  const sorted = [...values].sort((a, b) => a - b);
  return sorted[Math.max(0, Math.ceil((p / 100) * sorted.length) - 1)];
}

export function interval(values) {
  const n = values.length, mean = values.reduce((a, b) => a + b, 0) / n;
  const sd = Math.sqrt(values.reduce((a, b) => a + (b - mean) ** 2, 0) / (n - 1));
  const half = (T95[n - 1] * sd) / Math.sqrt(n);
  return { mean, low: mean - half, high: mean + half };
}

/// Misses one: fail. Holds all: pass.
const all = (verdicts) => verdicts.includes(FAIL) ? FAIL : verdicts.every((v) => v === PASS) ? PASS : UNKNOWN;
/// One is enough.
const any = (verdicts) => verdicts.includes(PASS) ? PASS : verdicts.every((v) => v === FAIL) ? FAIL : UNKNOWN;

const spread = (values) => ({
  n: values.length, p50: percentile(values, 50), p95: percentile(values, 95), max: Math.max(...values),
});

function time(lines, way) {
  const own = lines.filter((l) => l.kind === 'layers' && l.way === way);
  const both = spread(own.map((l) => Math.max(l.desktop, l.window)));
  return {
    both, list: spread(own.map((l) => l.list)), desktop: spread(own.map((l) => l.desktop)),
    window: spread(own.map((l) => l.window)), late: own.filter((l) => Math.max(l.desktop, l.window) >= 2000).length,
    verdict: both.p95 <= LINES.timeMs ? PASS : FAIL,
  };
}

function rate(lines, state) {
  const rounds = new Map();
  for (const l of lines) {
    if (l.kind === 'rate') rounds.set(l.round, { ...rounds.get(l.round), [l.state]: l });
  }
  const alone = [], own = [], drops = [];
  for (const r of rounds.values()) {
    const fps = state === 'two' ? Math.min(r.two.picture, r.two.window) : r[state].picture;
    alone.push(r.one.picture);
    own.push(fps);
    drops.push(100 * (1 - fps / r.one.picture));
  }
  const drop = interval(drops), aloneFps = interval(alone).mean;
  const unsure = aloneFps < LINES.aloneFps || (drop.low <= LINES.dropPercent && drop.high >= LINES.dropPercent);
  return {
    rounds: drops.length, alone: aloneFps, fps: interval(own).mean, drop,
    verdict: unsure ? UNKNOWN : drop.mean <= LINES.dropPercent ? PASS : FAIL,
  };
}

function updates(lines, source) {
  const own = lines.filter((l) => l.kind === 'update' && l.source === source && l.changed > 0);
  if (own.length === 0) return { total: { n: 0 }, verdict: UNKNOWN };
  const total = spread(own.map((l) => l.grow + l.read + l.trim + l.pack));
  const reported = percentile(own.map((l) => l.reported), 50);
  const unsure = own.length < LINES.updates || reported < LINES.reportedPixels;
  return {
    total, reported,
    steps: Object.fromEntries(['grow', 'read', 'trim', 'pack'].map((s) => [s, spread(own.map((l) => l[s]))])),
    changed: percentile(own.map((l) => l.changed), 50), bytes: spread(own.map((l) => l.bytes)),
    missed: own.reduce((sum, l) => sum + l.missed, 0), missedIn: own.filter((l) => l.missed > 0).length,
    verdict: unsure ? UNKNOWN : total.p95 <= LINES.updateMs ? PASS : FAIL,
  };
}

/// Why the run does not count, or null.
function broken(lines, refused) {
  const failed = lines.find((l) => l.kind === 'failed');
  if (failed) return failed.why;
  const machine = lines.find((l) => l.kind === 'machine');
  if (!machine) return 'it says nothing about the machine';
  if (!lines.some((l) => l.kind === 'done')) return 'it broke off';
  if (machine.quick) return 'quick: too few samples on purpose';
  const count = (test) => lines.filter(test).length;
  if (count((l) => l.source === 'made up') !== 500) return 'made-up pictures are missing';
  if (refused) return null;
  for (const way of ['cold', 'prepared']) {
    if (count((l) => l.kind === 'layers' && l.way === way) !== LINES.requests) return `${way}: requests are missing`;
  }
  if (count((l) => l.kind === 'rate') !== 3 * LINES.rounds) return 'rate samples are missing';
  return null;
}

export function judge(lines) {
  const machine = lines.find((l) => l.kind === 'machine') ?? null;
  const refused = lines.find((l) => l.kind === 'refused') ?? null;
  const why = broken(lines, refused);
  const result = {
    machine, refused, broken: why,
    decides: machine !== null && machine.cpu.startsWith('Apple') && String(machine.pixels) === '3840,2160' && String(machine.points) === '1920,1080',
    madeUp: updates(lines, 'made up'),
  };
  if (refused) return { ...result, A: UNKNOWN, B: result.madeUp.verdict };
  if (why && !machine?.quick) return { ...result, A: UNKNOWN, B: UNKNOWN };
  if (why && !lines.some((l) => l.kind === 'done')) return { ...result, A: UNKNOWN, B: UNKNOWN };
  const cold = time(lines, 'cold'), prepared = time(lines, 'prepared');
  const two = rate(lines, 'two'), ready = rate(lines, 'prepared');
  const captured = updates(lines, 'captured');
  const ways = { cold: all([cold.verdict, two.verdict]), prepared: all([prepared.verdict, two.verdict, ready.verdict]) };
  return { ...result, cold, prepared, two, ready, captured, ways, A: any(Object.values(ways)), B: captured.verdict };
}

// MARK: Markdown

const f = (x, digits = 1) => (x === undefined || Number.isNaN(x) ? '–' : x.toFixed(digits));
const row = (...cells) => `| ${cells.join(' | ')} |`;

export function markdown(r) {
  const out = [], m = r.machine;
  if (m) {
    out.push(`**${m.pixels.join('x')} pixels (${m.points.join('x')} points, ${m.hz} Hz)** on ${m.model}, ${m.cpu}, ` +
      `${m.cores} cores, ${f(m.memory / 1024, 0)} GB, macOS ${m.macOS} (${m.build})`, '');
  }
  out.push(r.broken ? `Does not count: ${r.broken}` : r.decides ? 'This run is one that decides.' : 'Only reported.', '');
  if (r.refused) out.push(`Capture refused: ${r.refused.why}. No other way was tried.`, '');
  if (r.cold) {
    out.push(row('A, time from the request, ms', 'n', 'p50', 'p95', 'max', `p95 ≤ ${LINES.timeMs}`), row('---', '--:', '--:', '--:', '--:', '---'));
    for (const [name, t] of [['cold', r.cold], ['prepared', r.prepared]]) {
      out.push(row(`**${name}: both layers**`, t.both.n, f(t.both.p50), `**${f(t.both.p95)}**`, f(t.both.max), t.verdict));
      if (name === 'cold') out.push(row('of that: the list of windows', t.list.n, f(t.list.p50), f(t.list.p95), f(t.list.max), ''));
      out.push(row(`${name}: desktop without the window`, t.desktop.n, f(t.desktop.p50), f(t.desktop.p95), f(t.desktop.max), ''));
      out.push(row(`${name}: the window alone`, t.window.n, f(t.window.p50), f(t.window.p95), f(t.window.max), ''));
      if (t.late) out.push(row(`${name}: not there after 2 s`, t.late, '', '', '', ''));
    }
    out.push('', row('A, pictures a second', 'rounds', 'one picture', 'this', 'mean drop, %', '95 % interval', `drop ≤ ${LINES.dropPercent} %`), row('---', '--:', '--:', '--:', '--:', '---', '---'));
    for (const [name, s] of [['two layers, the slower one', r.two], ["one picture, the window's capture running", r.ready]]) {
      out.push(row(name, s.rounds, f(s.alone), f(s.fps), `**${f(s.drop.mean, 2)}**`, `${f(s.drop.low, 2)} to ${f(s.drop.high, 2)}`, s.verdict));
    }
    out.push('');
  }
  for (const [name, u] of [['captured pictures', r.captured], ['made-up pictures', r.madeUp]]) {
    if (!u || u.total.n === 0) continue;
    out.push(row(`B, ${name}, ms`, 'n', 'p50', 'p95', 'max', `p95 ≤ ${LINES.updateMs}`), row('---', '--:', '--:', '--:', '--:', '---'));
    for (const [step, s] of Object.entries(u.steps)) out.push(row(step, s.n, f(s.p50, 3), f(s.p95, 3), f(s.max, 3), ''));
    out.push(row('**all four**', u.total.n, f(u.total.p50, 3), `**${f(u.total.p95, 3)}**`, f(u.total.max, 3), u.verdict), '');
    out.push(`Median: ${u.reported} pixels reported, ${u.changed} in the trimmed box. Bytes: p50 ${u.bytes.p50}, p95 ${u.bytes.p95}. ` +
      `Pixels missed: ${u.missed}, in ${u.missedIn} pictures.`, '');
  }
  if (!r.broken) {
    if (r.ways) out.push(`A cold: **${r.ways.cold}**. A prepared: **${r.ways.prepared}**.`);
    out.push(`A: **${r.A}**. B${r.refused ? ' (made-up pictures)' : ''}: **${r.B}**.`);
  }
  return out.join('\n');
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const lines = fs.readFileSync(process.argv[2], 'utf8').split('\n').filter((l) => l.startsWith('{')).map((l) => JSON.parse(l));
  const result = judge(lines);
  console.log(markdown(result));
  if (result.broken && !result.machine?.quick) process.exitCode = 1;
}
