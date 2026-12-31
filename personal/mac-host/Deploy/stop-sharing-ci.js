// For CI: "Stop Sharing" ends the picture and the sound, with captureAutoRecovery
// and without it. The host services, their ScreenCaptureKit streams, the network
// and the viewer are real. Only the button is not pressed: stop-sharing-ci.m ends
// one of the streams and reports it in macOS's words, so that every order can be
// tried. It also sends the viewer three marks: SOON right before it tells the
// host, SHUT when the host has closed its way out, DONE when the host has taken
// the report. All of it comes from one process over loopback and arrives in order.
//
// What comes between SOON and SHUT left before the host had closed anything. That
// is right, and how much it is depends on the machine: it is printed, not judged.
// Between SHUT and DONE only a packet can come that was past the sender's last
// question: one of the picture and one of the sound, as each is sent by one thread
// (the service paces). After DONE nothing may come.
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
  const kinds = ['picture', 'sound'], words = ['SOON', 'SHUT', 'DONE'], mark = (word, kind) => viewer.marks.find(m => m.word === word && m.kind === kind);
  const between = (from, to) => kinds.map(k => mark(to, k).before - mark(from, k).before);
  // Every datagram, of the picture and of the sound.
  const late = () => [v.packets.length - mark('DONE', 'picture').before, viewer.sound - mark('DONE', 'sound').before], quiet = () => late().every(n => n === 0);
  viewer.wantsSound = true;
  // In the last one the picture's stream does not end when the host ends it.
  for (const [n, says] of [['picture'], ['sound'], ['sound', 'picture'], ['stays', 'sound']].entries()) {
    const stays = says[0] === 'stays', order = says.slice(stays ? 1 : 0), other = order[0] === 'picture' ? 'sound' : 'picture';
    const what = `${name}, ${order.join(' then ')}${stays ? ', and the picture does not end' : ''}`;
    const said = s => count(`sharing.stopped_at_the_mac stream=${s}`), ended = () => count(`sharing.${stays ? 'stop_failed' : 'ended'} stream=${other}`), over = () => count('sharing.allowed_again');
    const was = { frames: v.frames.length, sound: viewer.sound, again: again(), said: order.map(said), ended: ended(), over: over() };
    check(await until(20, () => v.frames.length > was.frames + 5 && viewer.sound > was.sound + 50), `${what}: the viewer gets picture and sound`);
    v.asksAgain();
    check(await until(2, () => again() > was.again), `${what}: and once more the frames that it asks for again`);
    viewer.marks = [];
    fs.writeFileSync(`${file}.new`, says.join(' '));
    fs.renameSync(`${file}.new`, file);
    const told = await until(8, () => viewer.marks.length === 6);
    v.asksAgain();
    check(told && kinds.every(k => viewer.marks.filter(m => m.kind === k).map(m => m.word).join() === words.join()), `${what}: the host takes the report, and closes its way out before it returns`);
    if (!told) break;
    check(between('SHUT', 'DONE').every(n => n <= 1), `${what}: at most one packet of each was past the last question (${between('SHUT', 'DONE')}; ${between('SOON', 'SHUT')} before that, in ${mark('SHUT', 'sound').ms} ms; it returned after ${mark('DONE', 'sound').ms} ms)`);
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
