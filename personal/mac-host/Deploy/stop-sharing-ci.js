// For CI: "Stop Sharing" ends the picture and the sound, with captureAutoRecovery
// and without it. The host services, their ScreenCaptureKit streams, the network
// and the viewer are real. Only the button is not pressed: stop-sharing-ci.m ends
// one of the streams and reports it in macOS's words, so that every order can be
// tried.
//
//   node stop-sharing-ci.js <JerisLinkHost> <stop-sharing-ci.dylib>
//
// The host has to be signed without the hardened runtime, or the library is not
// loaded.
'use strict';
const fs = require('fs');
const os = require('os');
const path = require('path');
const { check, sleep, until, session, captures, failed } = require('./capture-recovery-ci.js');

const library = process.argv[3];
const file = path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'jl-stop-')), 'stop');

async function stops(name, v) {
  const count = text => v.log().split(text).length - 1;
  v.viewer.wantsSound = true;
  for (const [n, order] of [['picture'], ['sound'], ['sound', 'picture']].entries()) {
    const what = `${name}, ${order.join(' then ')}`, other = order[0] === 'picture' ? 'sound' : 'picture';
    const said = s => count(`sharing.stopped_at_the_mac stream=${s}`), ended = () => count(`sharing.ended stream=${other}`), over = () => count('sharing.allowed_again');
    const was = { frames: v.frames.length, sound: v.viewer.sound, said: order.map(said), ended: ended(), over: over() };
    // `session` has waited for the first picture.
    check(await until(20, () => (n === 0 || v.frames.length > was.frames) && v.viewer.sound > was.sound + 50), `${what}: the viewer gets picture and sound`);
    fs.writeFileSync(`${file}.new`, order.join(' '));
    fs.renameSync(`${file}.new`, file);
    check(await until(8, () => order.every((s, i) => said(s) > was.said[i])), `${what}: the host is told`);
    check(await until(8, () => ended() > was.ended), `${what}: the ${other} ends too`);
    await sleep(300);
    const now = () => [v.frames.length, v.viewer.sound, captures(v), count('audio: capture started')].join(' '), then = now();
    await sleep(4000);
    check(now() === then, `${what}: nothing arrives any more, though the viewer asks for sound every second`);
    v.newMouse();
    await sleep(2500);
    check(now() === then, `${what}: nor for another viewer that connects too soon`);
    v.viewer.there = false;
    check(await until(25, () => over() > was.over), `${what}: it is over once nobody has been there for 15 s`);
    await sleep(1000);
    check(now() === then, `${what}: and until the next viewer comes nothing starts`);
    v.viewer.there = true;
    v.newMouse();
  }
  const frames = v.frames.length, sound = v.viewer.sound;
  check(await until(20, () => v.frames.length > frames && v.viewer.sound > sound + 50), `${name}: the last one gets picture and sound again`);
  check(v.videoRuns() && !v.log().includes('Fatal'), `${name}: the video service did not end`);
}

(async () => {
  const env = { DYLD_INSERT_LIBRARIES: library, JL_STOP_SHARING: file };
  for (const on of [true, false]) await session(on, v => stops(on ? 'on' : 'off', v), env);
  console.log(failed() ? `stop sharing: ${failed()} failed` : 'stop sharing: ok');
  process.exit(failed() ? 1 : 0);
})();
