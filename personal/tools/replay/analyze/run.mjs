// Analyzes one recording: node run.mjs <recording folder> [--json]
// Prints numbers only; no picture leaves the folder.
import { pathToFileURL } from 'node:url';
import { UNKNOWN, FAIL, PASS, RecordingError, area, closeScene, disjoint, openScene, percentile, readMeta } from './recording.mjs';
import { analyzeDrag, analyzeFilter } from './drag.mjs';
import { analyzeTyping } from './typing.mjs';

const TYPING = ['typing-english', 'typing-code', 'typing-terminal'];

const worst = (list) => {
  if (list.includes(FAIL)) return FAIL;
  return list.length > 0 && list.every((v) => v === PASS) ? PASS : UNKNOWN;
};

function changedShare(scene) {
  const whole = scene.width * scene.height;
  // The first frame is the whole picture and says nothing about the change.
  const shares = scene.frames.slice(1).map((f) => area(disjoint(f.dirty, scene.width, scene.height)) / whole);
  return { frames: scene.frames.length, p50: percentile(shares, 0.5), p95: percentile(shares, 0.95) };
}

function analyzeScroll(scene) {
  const moves = scene.events.filter((e) => e.e === 'scroll');
  const offsets = [];
  let i = -1;
  for (const frame of scene.frames) {
    while (i + 1 < moves.length && moves[i + 1].t <= frame.t) i++;
    if (i >= 0) offsets.push(moves[i].y);
  }
  const view = moves[0]?.view ?? 0;
  const kept = [];
  for (let k = 1; k < offsets.length; k++) {
    if (offsets[k] !== offsets[k - 1]) kept.push(1 - Math.min(1, Math.abs(offsets[k] - offsets[k - 1]) / view));
  }
  return { moves: kept.length, onScreen: { p50: percentile(kept, 0.5), p5: percentile(kept, 0.05) } };
}

const NOW = 'by the rules as they are now';
const FIRST = 'by the rules as first written';

const number = (v, digits = 1) => (v === null || v === undefined || Number.isNaN(v) ? '-' : v.toFixed(digits));
const percent = (v) => (v === null || v === undefined || Number.isNaN(v) ? '-' : `${(v * 100).toFixed(1)} %`);

function describe(result) {
  const { scenes, verdicts } = result;
  const out = [];
  const say = (s = '') => out.push(s);
  say(`recording: ${result.kind}, ${result.stream.join('x')}, macOS ${result.macos ?? '-'}${result.complete ? '' : ', NOT COMPLETE'}`);
  say();
  for (const [name, v] of Object.entries(verdicts)) say(`${name.padEnd(26)} ${v}`);
  for (const [name, why] of Object.entries(result.problems)) say(`NOT READ ${name}: ${why}`);
  const { drag, filter, scroll } = scenes;
  if (drag) {
    say();
    say(`window drag: ${drag.drags} drags; left out: ${drag.withoutRest} without a rest after them, ${drag.withoutPlace} from or to a place that no picture shows`);
    for (const [rules, d, slack] of [[NOW, drag, ', +-4 ms'], [FIRST, drag.first, '']]) {
      say(`  ${rules}: ${d.verdict}`);
      if (!d.error) continue;
      const line = (what, p) => say(`    ${what.padEnd(34)} p50 ${number(p.p50, 2)}  p95 ${number(p.p95, 2)}  max ${number(p.max, 2)} px`);
      line(`error (host ${d.delayMs} ms late${slack})`, d.error);
      line('error without the delay', d.errorWithoutDelay);
      line('error without the menu-bar rule', d.errorWithoutMenuBarRule);
      line('off at rest after the release', d.atRest);
      say(`    bounces ${d.bounces} of ${d.drags}; no picture of ${percent(d.unseen)} of the way; ${d.frames} frames, ${d.framesWithoutMark} pictures without the mark`);
    }
    if (drag.repainted) {
      say(`  window's own pixels changed by moving: title bar p50 ${percent(drag.repainted.title.p50)} p95 ${percent(drag.repainted.title.p95)}, content p50 ${percent(drag.repainted.content.p50)} p95 ${percent(drag.repainted.content.p95)} (${drag.repainted.frames} frames)`);
    }
  }
  if (filter) {
    say();
    const line = (what, p) => say(`    ${what.padEnd(14)} n ${p.n}  p50 ${number(p.p50)}  p95 ${number(p.p95)}  max ${number(p.max)} ms`);
    say(`filter switch: ${filter.wrong} pictures without the patches, ${filter.unclear} that show neither the whole mark nor the plain backdrop`);
    for (const [rules, f] of [[NOW, filter], [FIRST, filter.first]]) {
      say(`  ${rules}: ${f.verdict}; ${f.missed} switches without a picture of them`);
      line('window out', f.out);
      line('window back', f.back);
    }
  }
  for (const name of TYPING) {
    const t = scenes[name];
    if (!t?.keys) continue;
    say();
    say(`${name}: ${t.keys} keys, ${t.usable} usable`);
    for (const [rules, r] of [[NOW, t], [FIRST, t.first]]) {
      say(`  ${rules}: ${r.verdict}`);
      say(`    hit ${percent(r.hit)}  wrong ${percent(r.wrong)}  other colour ${percent(r.colour)}  hidden ${percent(r.hidden)}  (${r.trip} ms, shown after ${r.need} right)`);
      say(`    not drawn: ${Object.entries(r.notDrawn).map(([why, n]) => `${why} ${n}`).join(', ') || 'none'}`);
      say(`    likeness of drawn characters: p5 ${number(r.alike.p5, 3)}, lowest ${number(r.alike.min, 3)} (${r.alike.n})`);
    }
    say(`  ${NOW}, other round trips and numbers of right guesses`);
    for (const o of t.others) say(`    ${String(o.trip).padStart(3)} ms, after ${o.need}: hit ${percent(o.hit)}  wrong ${percent(o.wrong)}`);
    const s = t.small;
    say(`  small updates: ${s.verdict} (trimmed: ${s.verdictTrimmed}); reported areas cover ${percent(s.covered)} of the change`);
    const line = (what, p) => say(`    ${what.padEnd(24)} n ${p.n}  up to 8 KB ${percent(p.share)}  p50 ${p.p50 ?? '-'}  p95 ${p.p95 ?? '-'} bytes`);
    line('frame showing a key', s.perKey);
    line('  trimmed', s.perKeyTrimmed);
    line('every changed frame', s.every);
    line('  trimmed', s.everyTrimmed);
  }
  if (scroll) {
    say();
    say(`scrolling: ${scroll.moves} moves; already on the screen p50 ${percent(scroll.onScreen.p50)}, p5 ${percent(scroll.onScreen.p5)} of the view`);
  }
  say();
  say('share of the picture reported as changed');
  for (const [name, a] of Object.entries(result.changed)) say(`  ${name.padEnd(16)} ${String(a.frames).padStart(5)} frames  p50 ${percent(a.p50)}  p95 ${percent(a.p95)}`);
  return out.join('\n') + '\n';
}

export function analyze(dir) {
  const meta = readMeta(dir);
  const scenes = {};
  const changed = {};
  const problems = {};
  for (const { name } of meta.scenes) {
    let scene;
    try {
      scene = openScene(dir, meta, name);
      changed[name] = changedShare(scene);
      if (name === 'drag') scenes.drag = analyzeDrag(scene, meta);
      else if (name === 'filter') scenes.filter = analyzeFilter(scene, meta);
      else if (name === 'scroll') scenes.scroll = analyzeScroll(scene);
      else if (TYPING.includes(name)) scenes[name] = analyzeTyping(scene, meta);
    } catch (error) {
      if (!(error instanceof RecordingError)) throw error;
      problems[name] = error.message;
    } finally {
      if (scene) closeScene(scene);
    }
  }
  const typing = (of) => worst(TYPING.map((name) => (scenes[name]?.keys ? of(scenes[name]) : UNKNOWN)));
  const result = {
    kind: meta.kind, macos: meta.macos, stream: meta.stream, complete: meta.complete, scenes, changed, problems,
    verdicts: {
      'window drag': scenes.drag?.verdict ?? UNKNOWN,
      'window drag, first rules': scenes.drag?.first.verdict ?? UNKNOWN,
      'filter switch': scenes.filter?.verdict ?? UNKNOWN,
      'filter switch, first rules': scenes.filter?.first.verdict ?? UNKNOWN,
      typing: typing((t) => t.verdict),
      'typing, first rules': typing((t) => t.first.verdict),
      'small updates': typing((t) => t.small.verdict),
      'small updates, trimmed': typing((t) => t.small.verdictTrimmed),
    },
  };
  return { ...result, text: describe(result) };
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const dir = process.argv[2];
  if (!dir) {
    console.error('usage: node run.mjs <recording folder> [--json]');
    process.exit(2);
  }
  const { text, ...result } = analyze(dir);
  process.stdout.write(process.argv.includes('--json') ? `${JSON.stringify(result, null, 1)}\n` : text);
}
