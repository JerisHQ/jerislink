// Reads what capture-cost printed and holds it against the lines in README.md.
//
//   node judge.mjs <output.jsonl>      prints Markdown; exits 1 when the run does not count
//
// On a real Mac, by the rules for it:
//   node judge.mjs --counts <output.jsonl>      only whether the file is a complete run, no numbers; exits 1 when not
//   node judge.mjs --real <record.jsonl>      checks the record of all starts, then prints the numbers and what the
//                                             first three that count decide; no numbers when the record is not in order

import { createHash } from 'node:crypto';
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

export const LINES = {
  timeMs: 50, dropPercent: 5, aloneFps: 54, updateMs: 5,
  requests: 100, rounds: 12, updates: 400, reportedPixels: 260_000,
  hz: 60, madeUp: 500, realRuns: 3, realStarts: 5,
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
    // How many pictures macOS delivers is not fixed. The capture counts them by
    // itself and says so after its end, so one that is missing at the end is seen.
    const ended = own('ended');
    if (ended.length !== 1) return `the end of the capture is there ${ended.length} times, not once`;
    const { pictures } = ended[0];
    if (!Number.isInteger(pictures) || pictures < 1) return 'the end of the capture does not say how many pictures there were';
    if (lines.findLastIndex((l) => l.source === 'captured') > lines.indexOf(ended[0])) return 'a picture came after the end of the capture';
    // The first one is only compared with.
    checks.push(['captured picture', updates('captured').map((l) => l.i), upTo(pictures - 1)]);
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

/// Why the output of a run on a real Mac is not one that can count, or null.
/// Who was connected, which build it was and whether somebody stopped it are
/// not in the output: that is what the record of the starts is for.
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

const filled = (o, ...keys) => o && keys.every((key) => typeof o[key] === 'string' && o[key].trim() !== '');
const isHash = (x) => /^[0-9a-f]{64}$/.test(x);

/// Why a start does not count, by the record and by its output, or null.
function notCounting(start, lines) {
  if (start.stopped) return `stopped by ${start.stopped.who}, ${start.stopped.when}: ${start.stopped.why}`;
  if (start.connected === 'yes') return 'somebody was connected';
  if (start.connected !== 'no') return 'nobody knows whether somebody was connected';
  return notReal(lines);
}

/// The record of the starts on a real Mac, checked before any number is shown:
/// `why` tells what is not in order, or null. `outputOf(start)` is the text of
/// its output, or null. README.md says what a record holds.
export function checkRecord(record, outputOf) {
  const closed = record.find((l) => 'closed' in l)?.closed ?? null;
  const entries = record.filter((l) => !('closed' in l));
  const starts = [];
  const wrong = (why) => ({ why, closed, starts });
  if (record.length - entries.length > 1 || (closed && !('closed' in record.at(-1)))) return wrong('something is written after the record was closed');
  if (record.length > entries.length && !filled(closed, 'who', 'when', 'why')) return wrong('closed without who, when and why');
  if (entries.length > LINES.realStarts) return wrong(`${entries.length} starts, at most ${LINES.realStarts} are allowed`);
  for (const [i, start] of entries.entries()) {
    const at = `start ${i + 1}: `;
    if (start.run !== i + 1) return wrong(`${at}the record says number ${start.run}`);
    if (!isHash(start.app)) return wrong(`${at}it does not say which build it was`);
    if (start.app !== entries[0].app) return wrong(`${at}not the same build as start 1`);
    if (!['no', 'yes', 'unknown'].includes(start.connected)) return wrong(`${at}it does not say whether somebody was connected`);
    if (start.stopped && !filled(start.stopped, 'who', 'when', 'why')) return wrong(`${at}stopped without who, when and why`);
    const text = outputOf(start);
    if (text === null) return wrong(`${at}its output is not there`);
    if (createHash('sha256').update(text).digest('hex') !== start.sha256) return wrong(`${at}its output is not the one that was written down`);
    const lines = read(text), found = notCounting(start, lines);
    if (start.why === null && found) return wrong(`${at}written down as counting, but: ${found}`);
    if (start.why !== null && !found) return wrong(`${at}written down as not counting (${start.why}), but nothing is wrong with it`);
    starts.push({ run: start.run, why: found, lines });
  }
  const counting = starts.filter((s) => s.why === null).length;
  if (counting < LINES.realRuns && !closed && entries.length < LINES.realStarts) {
    return wrong(`${counting} of ${LINES.realRuns} runs count, and the record is not closed`);
  }
  const three = starts.filter((s) => s.why === null).slice(0, LINES.realRuns);
  const why = three.length === LINES.realRuns ? notTogether(three.map((s) => s.lines)) : null;
  return { why, closed, starts, three: three.map((s) => s.run) };
}

/// Why three runs that count cannot be put next to each other, or null.
function notTogether(runs) {
  const machines = runs.map((lines) => JSON.stringify(lines.find((l) => l.kind === 'machine')));
  if (new Set(machines).size > 1) return 'the runs are not from the same Mac, system and display';
  return new Set(runs.map((lines) => JSON.stringify(lines))).size < runs.length ? 'one run is there twice' : null;
}

/// Three runs on a real Mac: a verdict is what all three say, else "cannot tell".
export function judgeReal(runs) {
  const reasons = runs.map(notReal);
  let why = null;
  if (runs.length !== LINES.realRuns) why = `${runs.length} runs, not ${LINES.realRuns}`;
  else if (reasons.some((r) => r)) why = reasons.map((r, i) => r && `run ${i + 1}: ${r}`).filter(Boolean).join('; ');
  else why = notTogether(runs);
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
    // Which run decides is written down in README.md, not found out here.
    eligible: why === null && !machine.small && isVirtual(machine) && otherDisplay(machine) === null,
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
  if (m?.small) out.push('B types into the small window.', '');
  out.push(r.broken ? `Does not count: ${r.broken}` : r.eligible ? 'Eligible: Apple silicon, 3840x2160 HiDPI at 60 Hz. README.md names the runs that decide.'
    : m && !isVirtual(m) && otherDisplay(m) === null ? 'A real Mac: README.md says which three starts are judged together.' : 'Only reported.', '');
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

/// What a start that does not count had measured until its end: numbers, no verdict.
function soFar(lines) {
  const out = [row('until its end', 'n', 'p50', 'p95', 'max'), row('---', '--:', '--:', '--:', '--:')];
  const times = (name, values, digits) => {
    const s = spread(values.filter(isTime));
    out.push(row(name, s.n, ...(s.n ? [s.p50, s.p95, s.max].map((x) => f(x, digits)) : ['–', '–', '–'])));
  };
  for (const way of ['cold', 'prepared']) {
    times(`A, ${way}: both layers, ms`, lines.filter((l) => l.kind === 'layers' && l.way === way).map((l) => Math.max(l.desktop, l.window)), 1);
  }
  for (const [state, fps] of [['one', (l) => l.picture], ['prepared', (l) => l.picture], ['two', (l) => Math.min(l.picture, l.window)]]) {
    times(`A, ${state}: pictures a second`, lines.filter((l) => l.kind === 'rate' && l.state === state).map(fps), 1);
  }
  for (const source of ['captured', 'made up']) {
    const own = lines.filter((l) => l.kind === 'update' && l.source === source && (l.changed > 0 || l.missed > 0));
    times(`B, ${source}: all four steps, ms`, own.map((l) => l.total), 3);
  }
  return out.join('\n');
}

export function markdownRecord(r) {
  if (r.why) return `The record is not in order, so no numbers: ${r.why}`;
  const out = [row('start', 'counts'), row('---', '---')];
  for (const s of r.starts) out.push(row(s.run, s.why ? `no: ${s.why}` : r.three.includes(s.run) ? 'yes' : 'not used: three counted before it'));
  out.push('');
  if (r.closed) out.push(`Closed by ${r.closed.who}, ${r.closed.when}: ${r.closed.why}`, '');
  if (r.three.length === LINES.realRuns) out.push(markdownReal(judgeReal(r.starts.filter((s) => r.three.includes(s.run)).map((s) => s.lines)), r.three), '');
  else out.push(`Only ${r.three.length} of ${LINES.realRuns} runs count: A: **${UNKNOWN}**. B: **${UNKNOWN}**.`, '');
  for (const s of r.starts) {
    if (r.three.length === LINES.realRuns && r.three.includes(s.run)) continue;
    out.push(`### Start ${s.run}, ${s.why ? 'does not count' : 'not used'}`, '', soFar(s.lines), '');
  }
  return out.join('\n');
}

export function markdownReal(r, numbers = r.results.map((_, i) => i + 1)) {
  const out = r.results.flatMap((run, i) => [`### Start ${numbers[i]}`, '', markdown(run), '']);
  out.push('### The three together', '');
  if (r.why) return [...out, `No verdict: ${r.why}`].join('\n');
  const line = (name, own, together) => row(name, ...own, `**${together}**`);
  out.push(row('', ...numbers.map((n) => `start ${n}`), 'together'), row('---', ...r.results.map(() => '---'), '---'));
  for (const way of ['cold', 'prepared']) out.push(line(`A ${way}`, r.results.map((run) => run.ways[way]), r.ways[way]));
  out.push(row('A', ...r.results.map(() => ''), `**${r.A}**`), line('B', r.results.map((run) => run.B), r.B));
  return out.join('\n');
}

/// What a file holds. A last line that broke off with the program is left out:
/// without the line "done" the run does not count anyway.
export function read(text) {
  const lines = String(text).split('\n').filter((l) => l.startsWith('{'));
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
  if (way === '--counts' && args.length === 1) {
    const why = notReal(read(fs.readFileSync(args[0], 'utf8')));
    console.log(why ? `does not count: ${why}` : 'the file is a complete run; who was connected and which build it was is not in it');
    if (why) process.exitCode = 1;
  } else if (way === '--real' && args.length === 1) {
    const record = fs.readFileSync(args[0], 'utf8').split('\n').filter((l) => l.trim()).map((l) => JSON.parse(l));
    const result = checkRecord(record, (start) => {
      const file = typeof start.output === 'string' ? path.resolve(path.dirname(args[0]), start.output) : null;
      return file && fs.existsSync(file) ? fs.readFileSync(file) : null;
    });
    console.log(markdownRecord(result));
    if (result.why) process.exitCode = 1;
  } else if (way === '' && args.length === 1) {
    const result = judge(read(fs.readFileSync(args[0], 'utf8')));
    console.log(markdown(result));
    if (result.broken && !result.machine?.quick) process.exitCode = 1;
  } else {
    console.error('usage: judge.mjs <output.jsonl> | --counts <output.jsonl> | --real <record.jsonl>');
    process.exitCode = 2;
  }
}
