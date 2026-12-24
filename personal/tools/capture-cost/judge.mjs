// Reads what capture-cost printed and holds it against the lines in README.md.
//
//   node judge.mjs <output.jsonl>      prints Markdown; exits 1 when the run does not count
//
// On a real Mac, by the rules for it:
//   node judge.mjs --counts <output.jsonl>      only whether the run counts, no numbers; exits 1 when not
//   node judge.mjs --real <1.jsonl> <2.jsonl> <3.jsonl>      the three runs and what they decide together

import fs from 'node:fs';
import { pathToFileURL } from 'node:url';

export const LINES = {
  timeMs: 50, dropPercent: 5, aloneFps: 54, updateMs: 5,
  requests: 100, rounds: 12, updates: 400, reportedPixels: 260_000,
  hz: 60, madeUp: 500, realRuns: 3,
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

/// A picture in which something changed, seen by the program or only by the
/// comparison after it, is a sample. Missed pixels are counted in all pictures.
function updates(lines, source) {
  const pictures = lines.filter((l) => l.kind === 'update' && l.source === source);
  const own = pictures.filter((l) => l.changed > 0 || l.missed > 0);
  const missing = pictures.filter((l) => l.missed > 0), outside = missing.filter((l) => l.changed === 0);
  const sum = (some) => some.reduce((n, l) => n + l.missed, 0);
  const result = {
    pictures: pictures.length, missed: sum(missing), missedIn: missing.length,
    outside: { pictures: outside.map((l) => l.i), missed: sum(outside) },
  };
  if (own.length === 0) return { ...result, total: { n: 0 }, verdict: UNKNOWN };
  const total = spread(own.map((l) => l.total));
  const reported = percentile(own.map((l) => l.reported), 50);
  const unsure = own.length < LINES.updates || reported < LINES.reportedPixels;
  return {
    ...result, total, reported,
    steps: Object.fromEntries(['grow', 'read', 'trim', 'pack'].map((s) => [s, spread(own.map((l) => l[s]))])),
    changed: percentile(own.map((l) => l.changed), 50), bytes: spread(own.map((l) => l.bytes)),
    within: common(own.map((l) => l.within.join(', '))),
    verdict: unsure ? UNKNOWN : total.p95 <= LINES.updateMs ? PASS : FAIL,
  };
}

/// The value seen most often, and how often.
function common(values) {
  const seen = new Map();
  for (const v of values) seen.set(v, (seen.get(v) ?? 0) + 1);
  const [value, n] = [...seen].sort((a, b) => b[1] - a[1])[0];
  return { value, n };
}

/// What is wrong with the numbers of the samples, or null: `wanted` has to be
/// there, each once, and nothing else.
function numbering(found, wanted) {
  const left = new Set(wanted);
  for (const key of found) {
    if (!left.delete(key)) return wanted.includes(key) ? `${key} is there twice` : `${key} does not belong there`;
  }
  return left.size ? `${[...left][0]} is missing` : null;
}
const upTo = (n) => Array.from({ length: n }, (_, i) => i);
const isTime = (x) => Number.isFinite(x) && x >= 0;

/// Why the run does not count, or null.
function broken(lines, refused) {
  const failed = lines.find((l) => l.kind === 'failed');
  if (failed) return failed.why;
  const machine = lines.find((l) => l.kind === 'machine');
  if (!machine) return 'it says nothing about the machine';
  if (!lines.some((l) => l.kind === 'done')) return 'it broke off';
  if (machine.quick) return 'quick: too few samples on purpose';
  const own = (kind, test = () => true) => lines.filter((l) => l.kind === kind && test(l));
  const updates = (source) => own('update', (l) => l.source === source);
  const checks = [['made-up picture', updates('made up').map((l) => l.i), upTo(LINES.madeUp)]];
  if (!refused) {
    for (const way of ['cold', 'prepared']) {
      checks.push([`${way} request`, own('layers', (l) => l.way === way).map((l) => l.i), upTo(LINES.requests)]);
    }
    checks.push(['round', own('rate').map((l) => `${l.round} ${l.state}`),
      upTo(LINES.rounds).flatMap((round) => ['one', 'prepared', 'two'].map((state) => `${round} ${state}`))]);
    // How many pictures macOS delivers is not fixed; none may be missing in between.
    checks.push(['captured picture', updates('captured').map((l) => l.i), upTo(updates('captured').length)]);
  }
  for (const [name, found, wanted] of checks) {
    const wrong = numbering(found, wanted);
    if (wrong) return `${name} ${wrong}`;
  }
  if (own('layers').some((l) => !isTime(l.desktop) || !isTime(l.window))) return 'a request has no time';
  if (own('update').some((l) => !isTime(l.total))) return 'a picture has no time';
  return null;
}

const isVirtual = (machine) => machine.model.startsWith('VirtualMac');

/// What is not as the rules want it on the Mac or its display, or null.
function otherDisplay(machine) {
  if (!machine.cpu.startsWith('Apple')) return `not Apple silicon: ${machine.cpu}`;
  if (machine.hz !== LINES.hz) return `not at ${LINES.hz} Hz: ${machine.hz}`;
  const size = `${machine.pixels.join('x')} pixels, ${machine.points.join('x')} points`;
  return size === '3840x2160 pixels, 1920x1080 points' ? null : `not 3840x2160 HiDPI: ${size}`;
}

/// Why a run does not count as one of the three on a real Mac, or null. That
/// nobody was connected is not in the output and has to be looked up elsewhere.
export function notReal(lines) {
  const refused = lines.find((l) => l.kind === 'refused') ?? null;
  const why = broken(lines, refused);
  if (why) return why;
  if (refused) return `capture refused: ${refused.why}`;
  const machine = lines.find((l) => l.kind === 'machine');
  if (isVirtual(machine)) return `a virtual machine: ${machine.model}`;
  if (!machine.small) return 'not run with "small"';
  return otherDisplay(machine);
}

/// Three runs on a real Mac: a verdict is what all three say, else "cannot tell".
export function judgeReal(runs) {
  const reasons = runs.map(notReal);
  const machines = runs.map((lines) => JSON.stringify(lines.find((l) => l.kind === 'machine')));
  let why = null;
  if (runs.length !== LINES.realRuns) why = `${runs.length} runs, not ${LINES.realRuns}`;
  else if (reasons.some((r) => r)) why = reasons.map((r, i) => r && `run ${i + 1}: ${r}`).filter(Boolean).join('; ');
  else if (new Set(machines).size > 1) why = 'the runs are not from the same Mac, system and display';
  else if (new Set(runs.map((lines) => JSON.stringify(lines))).size < runs.length) why = 'one run is there twice';
  const results = runs.map(judge);
  if (why) return { why, results, A: UNKNOWN, B: UNKNOWN };
  const same = (verdicts) => (new Set(verdicts).size === 1 ? verdicts[0] : UNKNOWN);
  const ways = Object.fromEntries(['cold', 'prepared'].map((way) => [way, same(results.map((r) => r.ways[way]))]));
  return { why, results, ways, A: any(Object.values(ways)), B: same(results.map((r) => r.B)) };
}

export function judge(lines) {
  const machine = lines.find((l) => l.kind === 'machine') ?? null;
  const refused = lines.find((l) => l.kind === 'refused') ?? null;
  const why = broken(lines, refused);
  const result = {
    machine, refused, broken: why,
    decides: why === null && !machine.small && isVirtual(machine) && otherDisplay(machine) === null,
    madeUp: updates(lines, 'made up'),
  };
  // The numbers of a quick run are shown. No other run that does not count has any.
  if (why && !(machine?.quick && lines.some((l) => l.kind === 'done'))) return without(result);
  if (refused) return why ? without(result) : { ...result, A: UNKNOWN, B: result.madeUp.verdict };
  const cold = time(lines, 'cold'), prepared = time(lines, 'prepared');
  const two = rate(lines, 'two'), ready = rate(lines, 'prepared');
  const captured = updates(lines, 'captured');
  const ways = { cold: all([cold.verdict, two.verdict]), prepared: all([prepared.verdict, two.verdict, ready.verdict]) };
  const full = { ...result, cold, prepared, two, ready, captured, ways, A: any(Object.values(ways)), B: captured.verdict };
  return why ? without(full) : full;
}

/// A run that does not count passes and fails nothing.
function without(result) {
  const none = (x) => x && { ...x, verdict: UNKNOWN };
  return {
    ...result, cold: none(result.cold), prepared: none(result.prepared), two: none(result.two), ready: none(result.ready),
    captured: none(result.captured), madeUp: none(result.madeUp), ways: undefined, A: UNKNOWN, B: UNKNOWN,
  };
}

// MARK: Markdown

const f = (x, digits = 1) => (x === undefined || Number.isNaN(x) ? '–' : x.toFixed(digits));
const row = (...cells) => `| ${cells.join(' | ')} |`;

/// Counted in all pictures, also in those without a change inside the areas.
function missed(name, u) {
  const out = [`B, ${name}: ${u.pictures}; something changed in ${u.total.n}. Pixels missed in all ${u.pictures} together: ${u.missed} (in ${u.missedIn} pictures).`];
  const at = u.outside.pictures;
  if (at.length) {
    out.push('', `Changed only outside the reported areas: ${at.length} of them, ${u.outside.missed} pixels missed (number ` +
      `${at.slice(0, 20).join(', ')}${at.length > 20 ? ', …' : ''}).`);
  }
  return [...out, ''];
}

export function markdown(r) {
  const out = [], m = r.machine;
  const verdict = (x) => (r.broken ? '–' : x.verdict);
  if (m) {
    out.push(`**${m.pixels.join('x')} pixels (${m.points.join('x')} points, ${m.hz} Hz)** on ${m.model}, ${m.cpu}, ` +
      `${m.cores} cores, ${f(m.memory / 1024, 0)} GB, macOS ${m.macOS} (${m.build})`, '');
  }
  const alone = m?.small ? `Only reported${isVirtual(m) ? '' : ', unless it is one of the three on a real Mac'}.` : 'Only reported.';
  if (m?.small) out.push('B types into the small window.', '');
  out.push(r.broken ? `Does not count: ${r.broken}` : r.decides ? 'This run is one that decides.' : alone, '');
  if (r.refused) out.push(`Capture refused: ${r.refused.why}. No other way was tried.`, '');
  if (r.cold) {
    out.push(row('A, time from the request, ms', 'n', 'p50', 'p95', 'max', `p95 ≤ ${LINES.timeMs}`), row('---', '--:', '--:', '--:', '--:', '---'));
    for (const [name, t] of [['cold', r.cold], ['prepared', r.prepared]]) {
      out.push(row(`**${name}: both layers**`, t.both.n, f(t.both.p50), `**${f(t.both.p95)}**`, f(t.both.max), verdict(t)));
      if (name === 'cold') out.push(row('of that: the list of windows', t.list.n, f(t.list.p50), f(t.list.p95), f(t.list.max), ''));
      out.push(row(`${name}: desktop without the window`, t.desktop.n, f(t.desktop.p50), f(t.desktop.p95), f(t.desktop.max), ''));
      out.push(row(`${name}: the window alone`, t.window.n, f(t.window.p50), f(t.window.p95), f(t.window.max), ''));
      if (t.late) out.push(row(`${name}: not there after 2 s`, t.late, '', '', '', ''));
    }
    out.push('', row('A, pictures a second', 'rounds', 'one picture', 'this', 'mean drop, %', '95 % interval', `drop ≤ ${LINES.dropPercent} %`), row('---', '--:', '--:', '--:', '--:', '---', '---'));
    for (const [name, s] of [['two layers, the slower one', r.two], ["one picture, the window's capture running", r.ready]]) {
      out.push(row(name, s.rounds, f(s.alone), f(s.fps), `**${f(s.drop.mean, 2)}**`, `${f(s.drop.low, 2)} to ${f(s.drop.high, 2)}`, verdict(s)));
    }
    out.push('');
  }
  for (const [name, u] of [['captured pictures', r.captured], ['made-up pictures', r.madeUp]]) {
    if (!u || u.pictures === 0) continue;
    out.push(...missed(name, u));
    if (u.total.n === 0) continue;
    out.push(row(`B, ${name}, ms`, 'n', 'p50', 'p95', 'max', `p95 ≤ ${LINES.updateMs}`), row('---', '--:', '--:', '--:', '--:', '---'));
    for (const [step, s] of Object.entries(u.steps)) out.push(row(step, s.n, f(s.p50, 3), f(s.p95, 3), f(s.max, 3), ''));
    out.push(row('**all four, by one clock**', u.total.n, f(u.total.p50, 3), `**${f(u.total.p95, 3)}**`, f(u.total.max, 3), verdict(u)), '');
    out.push(`Median: ${u.reported} pixels reported, ${u.changed} in the trimmed box. Bytes: p50 ${u.bytes.p50}, p95 ${u.bytes.p95}. ` +
      `Reported areas within x, y, w, h = ${u.within.value} in ${u.within.n} of ${u.total.n}.`, '');
  }
  if (!r.broken) {
    if (r.ways) out.push(`A cold: **${r.ways.cold}**. A prepared: **${r.ways.prepared}**.`);
    out.push(`A: **${r.A}**. B${r.refused ? ' (made-up pictures)' : ''}: **${r.B}**.`);
  }
  return out.join('\n');
}

export function markdownReal(r) {
  const out = r.results.flatMap((run, i) => [`### Run ${i + 1}`, '', markdown(run), '']);
  out.push('### The three together', '');
  if (r.why) return [...out, `No verdict: ${r.why}`].join('\n');
  const line = (name, own, together) => row(name, ...own, `**${together}**`);
  out.push(row('', ...r.results.map((_, i) => `run ${i + 1}`), 'together'), row('---', ...r.results.map(() => '---'), '---'));
  for (const way of ['cold', 'prepared']) out.push(line(`A ${way}`, r.results.map((run) => run.ways[way]), r.ways[way]));
  out.push(row('A', ...r.results.map(() => ''), `**${r.A}**`), line('B', r.results.map((run) => run.B), r.B));
  return out.join('\n');
}

/// What a file holds. A last line that broke off with the program is left out:
/// without the line "done" the run does not count anyway.
export function read(text) {
  const lines = text.split('\n').filter((l) => l.startsWith('{'));
  return lines.flatMap((l, i) => {
    try {
      return [JSON.parse(l)];
    } catch (error) {
      if (i === lines.length - 1) return [];
      throw error;
    }
  });
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const args = process.argv.slice(2), way = args[0]?.startsWith('--') ? args.shift() : '';
  const runs = args.map((file) => read(fs.readFileSync(file, 'utf8')));
  if (way === '--counts' && runs.length === 1) {
    const why = notReal(runs[0]);
    console.log(why ? `does not count: ${why}` : 'counts, if nobody was connected');
    if (why) process.exitCode = 1;
  } else if (way === '--real' && runs.length > 0) {
    const result = judgeReal(runs);
    console.log(markdownReal(result));
    if (result.why) process.exitCode = 1;
  } else if (way === '' && runs.length === 1) {
    const result = judge(runs[0]);
    console.log(markdown(result));
    if (result.broken && !result.machine?.quick) process.exitCode = 1;
  } else {
    console.error('usage: judge.mjs <output.jsonl> | --counts <output.jsonl> | --real <1.jsonl> <2.jsonl> <3.jsonl>');
    process.exitCode = 2;
  }
}
