// For CI: "Stop Sharing" ends the picture and the sound, with captureAutoRecovery
// and without it. The host services, their ScreenCaptureKit streams, the network
// and the viewer are real. Only the button is not pressed: stop-sharing-ci.m ends
// one of the streams and reports it in macOS's words, so that every order can be
// tried. Once the host has taken the report, it sends the viewer a mark: every
// packet that arrives after the mark has left after the stop.
//
//   node stop-sharing-ci.js <JerisLinkHost> <stop-sharing-ci.dylib>
//
// The host has to be signed without the hardened runtime, or the library is not
// loaded.
'use strict';
const { spawn } = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { check, sleep, until, session, captures, failed } = require('./capture-recovery-ci.js');

const library = process.argv[3];
const file = path.join(fs.mkdtempSync(path.join(os.tmpdir(), 'jl-stop-')), 'stop');

// A window that changes all the time, so that there are frames on their way.
const moving = `
ObjC.import('AppKit');
$.NSApplication.sharedApplication.setActivationPolicy($.NSApplicationActivationPolicyAccessory);
const w = $.NSWindow.alloc.initWithContentRectStyleMaskBackingDefer($.NSMakeRect(40, 120, 200, 120), 0, $.NSBackingStoreBuffered, false);
w.setLevel(3);
w.orderFrontRegardless;
for (let n = 0; ; n++) {
  w.setBackgroundColor($.NSColor.colorWithCalibratedHueSaturationBrightnessAlpha(n % 50 / 50, 1, 1, 1));
  w.display;
  $.NSRunLoop.currentRunLoop.runUntilDate($.NSDate.dateWithTimeIntervalSinceNow(0.03));
}`;

async function stops(name, v) {
  const { viewer } = v, count = text => v.log().split(text).length - 1;
  const again = () => v.packets.filter(p => p[5] & 4).length, runs = () => `${captures(v)} ${count('audio: capture started')}`;
  // Every datagram, of the picture and of the sound. One of each can have been in the system call.
  const late = () => [v.packets.length - viewer.marks.picture, viewer.sound - viewer.marks.sound], quiet = () => late().every(n => n <= 1);
  viewer.wantsSound = true;
  // In the last one the picture's stream does not end when the host ends it.
  for (const [n, words] of [['picture'], ['sound'], ['sound', 'picture'], ['stays', 'sound']].entries()) {
    const stays = words[0] === 'stays', order = words.slice(stays ? 1 : 0), other = order[0] === 'picture' ? 'sound' : 'picture';
    const what = `${name}, ${order.join(' then ')}${stays ? ', and the picture does not end' : ''}`;
    const said = s => count(`sharing.stopped_at_the_mac stream=${s}`), ended = () => count(`sharing.${stays ? 'stop_failed' : 'ended'} stream=${other}`), over = () => count('sharing.allowed_again');
    const was = { frames: v.frames.length, sound: viewer.sound, again: again(), said: order.map(said), ended: ended(), over: over() };
    check(await until(20, () => v.frames.length > was.frames + 5 && viewer.sound > was.sound + 50), `${what}: the viewer gets picture and sound`);
    v.asksAgain();
    check(await until(2, () => again() > was.again), `${what}: and once more the frames that it asks for again`);
    viewer.marks = {};
    fs.writeFileSync(`${file}.new`, words.join(' '));
    fs.renameSync(`${file}.new`, file);
    check(await until(8, () => Object.keys(viewer.marks).length === 2), `${what}: the host takes the report`);
    v.asksAgain();
    check(await until(8, () => order.every((s, i) => said(s) > was.said[i]) && ended() > was.ended), `${what}: the log says so, and that the ${other} ${stays ? 'did not end' : 'ended too'}`);
    const then = runs();
    await sleep(3000);
    check(quiet() && runs() === then, `${what}: not one packet after that, whatever the viewer asks for (${late()})`);
    if (stays) break;
    if (n === 1) {
      await v.restartVideo();
      check(await until(20, () => count('sharing.still_stopped') === 1), `${what}: the video service restarts, as for another codec`);
      await sleep(3000);
      check(quiet() && runs() === then, `${what}: nor after that (${late()})`);
    }
    v.newMouse();
    await sleep(2500);
    check(quiet() && runs() === then, `${what}: nor for another viewer that connects too soon (${late()})`);
    viewer.there = false;
    check(await until(25, () => over() > was.over), `${what}: it is over once nobody has been there for 15 s`);
    await sleep(1000);
    check(quiet() && runs() === then, `${what}: and until the next viewer comes nothing starts (${late()})`);
    viewer.there = true;
    v.newMouse();
  }
  check(v.videoRuns() && !v.log().includes('Fatal'), `${name}: the video service did not end`);
}

(async () => {
  const env = { DYLD_INSERT_LIBRARIES: library, JL_STOP_SHARING: file };
  const window = spawn('osascript', ['-l', 'JavaScript', '-e', moving], { stdio: ['ignore', 'inherit', 'inherit'] });
  for (const on of [true, false]) await session(on, v => stops(on ? 'on' : 'off', v), env);
  window.kill();
  console.log(failed() ? `stop sharing: ${failed()} failed` : 'stop sharing: ok');
  process.exit(failed() ? 1 : 0);
})();
