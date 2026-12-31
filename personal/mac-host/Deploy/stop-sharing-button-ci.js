// Temporary: macOS's own "Stop Sharing" button against the real host.
// launchd runs the video service, as on a real Mac. The same checks for any version of the host.
//   node stop-sharing-button-ci.js <JerisLinkHost of the service's app>
'use strict';
const { spawnSync } = require('child_process');
const path = require('path');
const { check, sleep, until, session, failed } = require('./capture-recovery-ci.js');

const run = (command, ...args) => { const r = spawnSync(command, args, { encoding: 'utf8', timeout: 60000 }); return ((r.stdout || '').trim() || (r.stderr || '').trim()).slice(0, 300); };
const button = what => run('osascript', '-l', 'JavaScript', path.join(__dirname, 'stop-sharing-button.js'), what);
let shot = 0;
const look = name => run('screencapture', '-x', `${process.env.SHOTS}/${String(++shot).padStart(2, '0')}-${name}.png`);

async function stops(name, v) {
  v.viewer.wantsSound = true;
  const got = () => ({ picture: v.frames.length, sound: v.viewer.sound });
  const since = was => `picture +${v.frames.length - was.picture}, sound +${v.viewer.sound - was.sound}`;
  for (const [n, how] of ['press', 'press-next'].entries()) {
    const what = `${name}, ${how}`;
    let was = got();
    check(await until(25, () => v.frames.length > was.picture + 5 && v.viewer.sound > was.sound + 50), `${what}: the viewer gets picture and sound (${since(was)})`);
    console.log(`  the question of macOS: ${button('allow')}`);
    console.log(`  the menu bar shows it: ${await until(10, () => button('shown') === 'yes')}`);
    const lines = v.log().split('\n').length;
    if (n === 0) { run('osascript', '-e', 'delay 1'); }
    const answer = button(how);
    look(`${name}-${how}`);
    check(answer === 'pressed', `${what}: "Stop Sharing" is pressed (${answer})`);
    if (answer !== 'pressed') return;
    await sleep(2500);
    was = got();
    await sleep(5000);
    console.log(`  in the 5 s that begin about 4 s after it: ${since(was)}`);
    const news = () => v.log().split('\n').slice(lines - 1).filter(l => /ScreenCaptureKit|sharing\.|capture\.|audio: capture|^Capture session/.test(l)).map(l => '  | ' + l.slice(0, 240)).join('\n');
    console.log(news());
    check(v.frames.length === was.picture, `${what}: no picture any more`);
    check(v.viewer.sound === was.sound, `${what}: no sound any more, though the viewer asks every second`);
    look(`${name}-${how}-after`);
    console.log(`  ${button('close')}; the menu bar still shows it: ${button('shown')}`);
    was = got();
    v.newMouse();
    await sleep(3000);
    check(v.frames.length === was.picture && v.viewer.sound === was.sound, `${what}: nothing for another viewer that connects too soon (${since(was)})`);
    v.viewer.there = false;
    await sleep(19000);
    was = got();
    v.viewer.there = true;
    v.newMouse();
    check(await until(25, () => v.frames.length > was.picture && v.viewer.sound > was.sound + 50), `${what}: the viewer that comes after 15 s without one gets picture and sound (${since(was)})`);
  }
  check(v.videoRuns() && !v.log().includes('Fatal'), `${name}: the video service did not end`);
}

(async () => {
  for (const on of [false, true]) await session(on, v => stops(on ? 'on' : 'off', v), { launchd: true });
  console.log(`the button: ${failed()} failed`);
  process.exit(failed() ? 1 : 0);
})();
