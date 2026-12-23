// Checks that the analysis finds what the recorder's own self-test planted:
//   node selftest-check.mjs <self-test folder>
// The typing hit rates here come from the real text views but from made-up
// timing, so their bounds are wide; they are not a result.
import { analyze } from '../analyze/run.mjs';

const { text, scenes, ...result } = analyze(process.argv[2]);
process.stdout.write(`${text}\n`);

const { drag, filter } = scenes;
const typing = ['typing-english', 'typing-code', 'typing-terminal'];
const within = (value, low, high) => value >= low && value <= high;
const checks = {
  'a complete self-test recording': result.kind === 'selftest' && result.complete,
  '20 drags, none left out, the mark in every frame': drag.drags === 20 && drag.withoutRest === 0 && drag.withoutPlace === 0
    && [drag, drag.first].every((d) => d.framesWithoutMark === 0),
  'the window follows 33 ms late': within(drag.delayMs, 32, 34),
  'the one window that moved by itself': drag.bounces === 1,
  // Not 0: the first steps of a drag are too small to make a new picture.
  'the whole way of the windows is seen': drag.unseen < 0.001,
  'window drag passes': drag.verdict === 'pass',
  'and by the rules as first written, with the same delay and the same bounce': drag.first.verdict === 'pass'
    && within(drag.first.delayMs, 32, 34) && drag.first.bounces === 1 && drag.first.drags === 20,
  '20 switches out in 20 ms, 20 back in 35 ms, by both sets of rules': [filter, filter.first].every((f) => f.verdict === 'pass'
    && [[f.out, 20], [f.back, 35]].every(([p, ms]) => p.n === 20 && within(p.p50, ms - 1, ms + 1) && within(p.p95, ms - 1, ms + 1))),
  'every picture of the switches shows the whole window or the backdrop in its place': filter.wrong === 0 && filter.unclear === 0,
};
for (const name of typing) {
  const t = scenes[name];
  checks[`${name}: every key on the screen`] = t.keys === 500 && t.usable === 500;
  checks[`${name}: most guesses right, few wrong`] = t.hit >= 0.4 && t.wrong <= 0.02;
  checks[`${name}: the whole view is reported, the change is small`] = t.small.covered === 1
    && t.small.verdict === 'fail' && t.small.verdictTrimmed === 'pass';
}
for (const [what, ok] of Object.entries(checks)) console.log(`${ok ? 'ok  ' : 'FAIL'} ${what}`);
process.exitCode = Object.values(checks).every(Boolean) ? 0 : 1;
