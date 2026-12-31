// Temporary: macOS's own "Stop Sharing" button against the real host, which launchd runs as on a real Mac.
// Every packet's arrival is written down from before the press on.
//   node stop-sharing-button-ci.js <JerisLinkHost of the service's app>
'use strict';
const { spawn } = require('child_process');
const dgram = require('dgram');
const fs = require('fs');
const path = require('path');
const { check, sleep, until, session, failed } = require('./capture-recovery-ci.js');

// Not spawnSync: the packets that arrive meanwhile have to be taken in.
const run = (command, ...args) => new Promise(done => {
  let out = '';
  const p = spawn(command, args, { stdio: ['ignore', 'pipe', 'pipe'] });
  p.stdout.on('data', d => { out += d; }); p.stderr.on('data', d => { out += d; });
  p.on('close', () => done(out.trim().slice(0, 300)));
});
const button = what => run('osascript', '-l', 'JavaScript', path.join(__dirname, 'stop-sharing-button.js'), what);
const clock = () => performance.timeOrigin + performance.now();
// To the viewer's own two ports: what had arrived there before comes out before it.
const marker = dgram.createSocket('udp4');
const mark = () => { marker.send('STOP', 38402, '127.0.0.1'); marker.send('STOP', 38146, '127.0.0.1'); };
let shot = 0;
const look = name => run('screencapture', '-x', `${process.env.SHOTS}/${String(++shot).padStart(2, '0')}-${name}.png`);

async function stops(name, v) {
  const { times } = v.viewer, kinds = ['picture', 'sound'];
  const between = (kind, from, to) => times[kind].filter(t => t >= from && t < to).length;
  v.viewer.wantsSound = true;
  for (const [n, how] of ['press', 'press-next'].entries()) {
    const what = `${name}, ${how}`, since = clock();
    check(await until(25, () => kinds.every(k => between(k, since, Infinity) > 50)), `${what}: the viewer gets picture and sound`);
    console.log(`  the question of macOS: ${await button('allow')}`);
    let shown = 'no';
    for (let i = 0; i < 10 && shown !== 'yes'; i++) shown = await button('shown');
    // The host's line, looked for every 2 ms. The viewer asks for its last frames again at once.
    let size = fs.statSync(v.file('video.log')).size, told;
    v.viewer.marks = {};
    const began = size, watching = setInterval(() => {
      const now = fs.statSync(v.file('video.log')).size;
      if (told || now === size) return;
      size = now;
      mark();  // the last one is right after the line
      const m = fs.readFileSync(v.file('video.log')).subarray(began).toString().match(/sharing\.stopped_at_the_mac stream=(\w+)/);
      if (m) { told = { at: clock(), stream: m[1] }; v.asksAgain(); }
    }, 2);
    await look(`${name}-${how}-before`);
    const answer = await button(how), pressed = answer.match(/^pressed ([\d.]+) ([\d.]+)$/);
    check(pressed, `${what}: "Stop Sharing" is pressed (${answer})`);
    if (!pressed) { clearInterval(watching); return; }
    const press = Number(pressed[1]);
    check(await until(8, () => told), `${what}: macOS reports it`);
    clearInterval(watching);
    if (!told) return;
    await sleep(6000);
    const ms = t => (t - press).toFixed(1);
    console.log(`  macOS ended the ${told.stream}; the host's line was there ${ms(told.at)} ms after the press began`);
    for (const k of kinds) {
      const last = times[k][times[k].length - 1];
      console.log(`  ${k}: ${between(k, press - 1000, press)} packets in the second before the press, ${between(k, press, told.at)} from the press to the line, `
        + `${between(k, told.at, Infinity)} after it; the last one ${ms(last)} ms after the press began, ${(last - told.at).toFixed(1)} ms after the line`);
    }
    // After the mark, so without the time that node took to read what had arrived before.
    const late = () => [v.packets.length - v.viewer.marks.picture, v.viewer.sound - v.viewer.marks.sound], quiet = () => late().every(n => n === 0);
    console.log(`  after the mark that was sent when the line was seen: picture ${late()[0]}, sound ${late()[1]}`);
    check(quiet(), `${what}: nothing after the line, for 6 s, though the viewer asks for sound every second and for its last frames again`);
    await look(`${name}-${how}-after`);
    console.log(`  ${await button('close')}; the menu bar still shows it: ${await button('shown')}`);
    if (n === 1) {
      // As the control service restarts it for another codec or bitrate.
      console.log(`  ${await run('launchctl', 'kickstart', '-k', `gui/${process.getuid()}/org.jeris.jerislink.ci.video`) || 'launchd restarts the video service'}`);
      check(await until(20, () => v.log().includes('sharing.still_stopped')), `${what}: it starts again and knows that it is stopped`);
      await sleep(5000);
      check(quiet(), `${what}: nothing after the restart either`);
    }
    v.newMouse();
    await sleep(3000);
    check(quiet(), `${what}: nothing for another viewer that connects too soon`);
    v.viewer.there = false;
    await sleep(19000);
    check(quiet(), `${what}: nothing until the next viewer comes`);
    v.viewer.there = true;
    v.newMouse();
  }
  const since = clock();
  check(await until(25, () => kinds.every(k => between(k, since, Infinity) > 50)), `${name}: the viewer that comes after 15 s without one gets picture and sound`);
  check(v.videoRuns() && !v.log().includes('Fatal'), `${name}: the video service did not end`);
}

(async () => {
  for (const on of [false, true]) await session(on, v => stops(on ? 'on' : 'off', v), { launchd: true });
  console.log(`the button: ${failed()} failed`);
  process.exit(failed() ? 1 : 0);
})();
