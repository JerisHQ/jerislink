// Temporary, for this branch's CI only, never merged.
//
// A viewer for a host on this machine. It points at places in the picture it
// receives, as the real viewer does (positions over the whole picture, the
// border included), and looks where the picture then shows the pointer.
//
//   node viewer.js
//     --host <JerisLinkHost> --helper <JerisLinkInputHelper>
//     --stage <stage> --decode <decode>
//     --size main | <w>x<h> | <w>x<h>@2x    the display to point at, in pixels
//     [--then <w>x<h>]                      and its resolution later in the session
//     --mode services | one                 two services, or capture and control in one process
//     [--encode <w>x<h>]                    a fixed picture size (only --mode one)
//     [--codec h264 | hevc]
//     [--flip <w>x<h>]                      (only with --encode) ten changes of the resolution, to this one
//                                           and back, before --then
//     [--beside <w>x<h>]                    (only --mode services) after a round, a host in one process on
//                                           the same address and other ports, encoding at this size; then
//                                           a round again, and one more when that host was killed
//     [--kill video]                        (only --mode services) after a round, the video service is
//                                           killed, then started again
//     [--kill capture]                      (only --mode services) after a round, the system's own capture
//                                           process is killed: ScreenCaptureKit ends the capture
//     --expect fixed | before | old         old: a border must show the error; before: only reported
//     --out <folder>                        logs and result.json
'use strict';
const { spawn, spawnSync } = require('child_process');
const dgram = require('dgram');
const fs = require('fs');
const net = require('net');
const os = require('os');
const path = require('path');

const opt = { codec: 'h264' };
for (let i = 2; i < process.argv.length; i += 2) opt[process.argv[i].replace(/^--/, '')] = process.argv[i + 1];
const services = opt.mode !== 'one';
const ports = services
  ? { control: 38400, mouse: 38412, video: 38402, relay: 38411 }
  : { control: 48400, mouse: 48412, video: 48402, relay: 48411 };
const lo = '127.0.0.1';
fs.mkdirSync(opt.out, { recursive: true });

const sleep = ms => new Promise(r => setTimeout(r, ms));
const children = [];
let stopping = false, running = true;  // running: nothing may end by itself

function finish(code) {
  if (stopping) return;
  stopping = true;
  running = false;
  for (const c of children) c.kill('SIGTERM');
  setTimeout(() => { for (const c of children) c.kill('SIGKILL'); process.exit(code); }, 1500);
}
function fail(why) {
  if (stopping) return;
  console.log(`FAILED ${why}`);
  for (const name of fs.readdirSync(opt.out).filter(n => n.endsWith('.log'))) {
    const text = fs.readFileSync(path.join(opt.out, name), 'utf8').trimEnd().split('\n').slice(-40).join('\n');
    console.log(`--- ${name}\n${text}`);
  }
  finish(1);
}
process.on('unhandledRejection', e => fail(e.stack || String(e)));
process.on('uncaughtException', e => fail(e.stack || String(e)));
setTimeout(() => fail('not finished in 300 s'), 300000).unref();
const began = Date.now();

function start(name, file, args, env = {}, stdio) {
  const log = fs.openSync(path.join(opt.out, `${name}.log`), 'w');
  const child = spawn(file, args, { env: { ...process.env, ...env }, stdio: stdio || ['ignore', log, log] });
  child.on('exit', (code, signal) => { if (running && !child.meant) fail(`${name} ended: ${code ?? signal}`); });
  child.on('error', e => fail(`${name}: ${e.message}`));
  children.push(child);
  return child;
}

async function until(what, seconds, check) {
  const end = Date.now() + seconds * 1000;
  for (;;) {
    const got = await check();
    if (got) return got;
    if (Date.now() > end) throw new Error(`no ${what} in ${seconds} s`);
    await sleep(20);
  }
}

function connect(port) {
  return new Promise(resolve => {
    const s = net.connect(port, lo);
    s.once('connect', () => { s.setNoDelay(true); s.removeAllListeners('error'); s.on('error', () => {}); resolve(s); });
    s.once('error', () => { s.destroy(); resolve(null); });
  });
}

// MARK: messages

const u16 = v => [v >> 8 & 255, v & 255];
const control = (type, payload) => Buffer.from([0x4d, 0x52, 0x43, 0x31, 1, type, ...u16(payload.length), ...payload]);
let sequence = 0;
function datagram(type, payload = []) {
  const b = Buffer.from([0x4d, 0x52, 0x4d, 0x31, 1, type, 0, 0, 0, 0, ...payload]);
  b.writeUInt32BE(++sequence, 6);
  return b;
}

// MARK: the video

const pictures = [];  // what each frame shows, in order, from a keyframe on
const parts = new Map();
let decoder, askKeyframe, lastID = 0, needKey = true, lost = 0, newestAt = 0;

function videoPacket(b) {
  if (b.length < 20 || b.toString('latin1', 0, 4) !== 'MR02') return;
  const id = Number(b.readBigUInt64BE(6)), index = b.readUInt16BE(14), count = b.readUInt16BE(16), length = b.readUInt16BE(18);
  let f = parts.get(id);
  if (!f) parts.set(id, f = { key: (b[5] & 1) !== 0, count, got: 0, data: [] });
  if (f.data[index]) return;
  f.data[index] = Buffer.from(b.subarray(20, 20 + length));
  if (++f.got < f.count) return;
  parts.delete(id);
  if (!f.key && (needKey || id !== lastID + 1)) {
    if (!needKey) lost++;
    needKey = true;
    askKeyframe();
    return;
  }
  needKey = false;
  lastID = id;
  const data = Buffer.concat(f.data), head = Buffer.alloc(4);
  head.writeUInt32BE(data.length);
  decoder.stdin.write(Buffer.concat([head, data]));
}
function startDecoder() {
  decoder = start('decode', opt.decode, [opt.codec], {}, ['pipe', 'pipe', 'inherit']);
  decoder.stdin.on('error', () => {});
  let text = '';
  decoder.stdout.on('data', d => {
    text += d;
    for (let end; (end = text.indexOf('\n')) >= 0; text = text.slice(end + 1)) {
      const line = text.slice(0, end);
      const m = /^shown (\d+)x(\d+) x=([-\d.]+),([-\d.]+) y=([-\d.]+),([-\d.]+)$/.exec(line);
      if (!m) { fs.appendFileSync(path.join(opt.out, 'decode.log'), `${line}\n`); needKey = true; askKeyframe(); continue; }
      const [w, h, left, right, top, bottom] = m.slice(1).map(Number);
      newestAt = Date.now();
      pictures.push({ w, h, left, right, top, bottom, t: newestAt });
    }
  });
}
const same = (a, b) => ['w', 'h', 'left', 'right', 'top', 'bottom'].every(k => Math.abs(a[k] - b[k]) < 3);

// MARK: one run

async function main() {
  // The display and the window to point at.
  const pair = text => /^(\d+)x(\d+)$/.exec(text || '');
  const size = /^(\d+)x(\d+)(@2x)?$/.exec(opt.size), then = pair(opt.then), flip = pair(opt.flip), beside = pair(opt.beside);
  const stage = start('stage', opt.stage, size ? [size[1], size[2], size[3] ? '1' : '0', ...(then ? then.slice(1) : []), ...(flip ? flip.slice(1) : [])] : ['main'],
    {}, ['pipe', 'pipe', 'inherit']);
  let stageText = '', display;
  stage.stdout.on('data', d => { stageText += d; fs.appendFileSync(path.join(opt.out, 'stage.log'), d); });
  const ready = async from => {
    const m = await until('display', 30, () => /^ready points=(\d+)x(\d+) pixels=(\d+)x(\d+)$/m.exec(stageText.slice(from)));
    display = { pointsW: Number(m[1]), pointsH: Number(m[2]), w: Number(m[3]), h: Number(m[4]) };
  };
  const asked = (w, h) => {
    if (display.w !== Number(w) || display.h !== Number(h)) fail(`the display is ${display.w}x${display.h}, not ${w}x${h}`);
  };
  await ready(0);
  if (size) asked(size[1], size[2]);
  const where = async () => {
    const from = stageText.length;
    stage.stdin.write('where\n');
    const m = await until('pointer', 5, () => /^where ([-\d.]+) ([-\d.]+)$/m.exec(stageText.slice(from)));
    return { x: Number(m[1]), y: Number(m[2]) };
  };

  // The programs, as launchd runs them (or JerisLink Support, in one process).
  const folder = fs.mkdtempSync(path.join(fs.realpathSync(os.tmpdir()), 'probe-'));
  const settings = path.join(folder, 'video-settings.plist');
  start('helper', opt.helper, []);
  await until('input helper', 15, async () => { const s = await connect(38410); if (s) s.destroy(); return s; });
  await sleep(300);
  let startVideo;
  const single = (name, at, encode, fps) => start(name, name === 'beside' ? opt.host.replace(/\/Contents\/.*/, '/Contents/MacOS/JerisLinkHost') : opt.host,
    ['--duration', '86400', '--fps', String(fps), '--bitrate-mbps', '25', '--codec', opt.codec, '--range', 'full',
      '--keyframe-interval', '600', '--capture-queue-depth', '2', '--capture-handoff', 'queue',
      '--bind-ip', lo, '--client-ip', lo, '--client-port', String(at.video), '--packet-bytes', '1200',
      '--control-port', String(at.control), '--relay-port', String(at.relay), '--mouse-udp-port', String(at.mouse),
      '--control-client-ip', lo, '--control-inject', '--hide-cursor', '--output', '/dev/null',
      ...(encode ? ['--width', encode[1], '--height', encode[2]] : [])], { JERISLINK_VIDEO_SETTINGS: settings });
  if (services) {
    fs.writeFileSync(settings, '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>' +
      `<key>codec</key><string>${opt.codec}</string></dict></plist>\n`);
    const env = {
      JERISLINK_VIDEO_SETTINGS: settings,
      JERISLINK_LISTEN_PLIST: path.join(folder, 'listen.plist'),
      JERISLINK_NETWORK_CONF: path.join(folder, 'network.conf'),
      JERISLINK_AUTH_PENDING: path.join(folder, 'pending'),
      JERISLINK_SESSION_SOCKET: path.join(folder, 's'),
      JERISLINK_BIND_IP: lo, JERISLINK_CLIENT_IP: lo, XPC_SERVICE_NAME: '0',
    };
    start('control', opt.host, ['--service', 'control', '--control-inject'], env);
    startVideo = name => start(name, opt.host, ['--service', 'video'], env);
    startVideo('video');
  } else {
    single('host', ports, pair(opt.encode), 60);
  }

  // The viewer: the control connection, then the video.
  const line = await until('control connection', 20, () => connect(ports.control));
  line.on('data', () => {});
  line.on('close', () => { if (running) fail('control connection closed'); });
  const mouse = dgram.createSocket('udp4'), video = dgram.createSocket({ type: 'udp4', recvBufferSize: 4 << 20 });
  askKeyframe = () => mouse.send(datagram(0x40), ports.mouse, lo);
  mouse.on('error', () => {});
  startDecoder();
  video.on('message', videoPacket);
  await new Promise(r => video.bind(ports.video, lo, r));
  const ping = () => {
    mouse.send(datagram(0x43, [0, 0, 0, 0, 0, 0, 0, 0]), ports.mouse, lo);
    line.write(control(0x01, [1, 2, 3, 4]));
  };
  ping();
  const pinging = setInterval(ping, 1000);
  await until('picture', 30, () => pictures.length > 0);
  await sleep(1500);

  // The picture of a pointer at rest after `send`: one that shows another
  // place than before, and then no newer one for a while.
  const settle = async send => {
    const was = pictures.at(-1), sent = Date.now();
    const there = () => !same(pictures.at(-1), was) && Date.now() - newestAt > 250;
    send();
    for (let asked = sent; !there() && Date.now() - sent < 10000;) {
      if (Date.now() - asked > 1500) { askKeyframe(); asked = Date.now(); }
      await sleep(10);
    }
    const came = there(), ms = newestAt - sent;
    return { pointer: await where(), shown: pictures.at(-1), came, ms };
  };

  const round = async () => {
    // Where the display's picture is in the one that arrives: whole, in its shape, in the middle.
    const { w: W, h: H } = pictures.at(-1);
    const fit = Math.min(W / display.w, H / display.h);
    const cw = display.w * fit, ch = display.h * fit, bx = (W - cw) / 2, by = (H - ch) / 2;
    const border = bx > 0.5 || by > 0.5;
    const L = Math.ceil(bx), R = Math.floor(bx + cw) - 1, T = Math.ceil(by), B = Math.floor(by + ch) - 1;
    const mx = Math.round(W / 2), my = Math.round(H / 2);
    console.log(`display ${display.w}x${display.h} (${display.pointsW}x${display.pointsH} points), picture ${W}x${H}, ` +
      `the display in it ${cw.toFixed(1)}x${ch.toFixed(1)} at ${bx.toFixed(1)},${by.toFixed(1)}`);

    const places = [
      ['top left corner', L, T], ['top right corner', R, T], ['bottom left corner', L, B], ['bottom right corner', R, B],
      ['top edge', mx, T], ['bottom edge', mx, B], ['left edge', L, my], ['right edge', R, my],
      ['centre', mx, my], ['a quarter in', Math.round(W / 4), Math.round(H / 4)],
      ['three quarters', Math.round(W * 3 / 4), Math.round(H * 3 / 4)], ['off centre', Math.round(W * 0.9), Math.round(H * 0.6)],
      ['frame corner 1', 0, 0], ['frame corner 2', W - 1, 0], ['frame corner 3', 0, H - 1], ['frame corner 4', W - 1, H - 1],
    ].map(([name, x, y]) => ({ name, x, y, nx: Math.round(x / (W - 1) * 65535), ny: Math.round(y / (H - 1) * 65535) }));
    const place = name => places.find(p => p.name === name);
    const move = p => control(0x24, [...u16(p.nx), ...u16(p.ny)]);
    const go = p => settle(() => line.write(move(p)));
    await go(place('off centre'));
    await go(place('centre'));
    for (const p of places) {
      Object.assign(p, await go(p));
      if (p.came) continue;
      // No new picture in 10 s: once more, from the middle, and said so.
      console.log(`no new picture at ${p.name}, once more`);
      await go(place('centre'));
      Object.assign(p, await go(p));
    }

    // The same place by UDP, through the video process and the relay.
    if (services) {
      const p = { ...place('bottom right corner'), name: 'bottom right by UDP' };
      await go(place('centre'));
      Object.assign(p, await settle(() => mouse.send(datagram(0x24, [...u16(p.nx), ...u16(p.ny)]), ports.mouse, lo)));
      places.push(p);
    }

    // Clicks and scrolls land where the viewer pointed: position and press in
    // one write, as the real viewer sends them. The corner is only reported.
    const clicks = [];
    for (const p of [place('a quarter in'), place('bottom right corner'), place('off centre'), place('top left corner')]) {
      await go(place('centre'));
      const from = stageText.length;
      line.write(Buffer.concat([move(p), control(0x25, [0, 1, 1])]));
      await sleep(60);
      line.write(Buffer.concat([move(p), control(0x25, [0, 0, 1])]));
      await sleep(60);
      line.write(Buffer.concat([move(p), control(0x22, [...u16(0), ...u16(-30 & 0xffff)])]));
      const sent = Date.now();
      await sleep(500);
      // Late ones count, and it says how late: a virtual machine stops for a moment now and then.
      const got = () => [...stageText.slice(from).matchAll(/^event (\S+) ([-\d.]+) ([-\d.]+) window=\d waited=(-?\d+)$/gm)];
      while (got().length < 3 && p.name !== 'top left corner' && Date.now() - sent < 5000) await sleep(10);
      if (Date.now() - sent > 600) {
        console.log(`clicks at ${p.name}: ${got().length} of 3 there ${Date.now() - sent} ms after the last was sent, ` +
          `between posting and the window ${got().map(m => m[4]).join(', ')} ms`);
      }
      for (const m of got()) {
        const at = { x: Number(m[2]), y: Number(m[3]) };
        clicks.push({ place: p.name, name: m[1], at, off: Math.max(Math.abs(at.x - p.pointer.x), Math.abs(at.y - p.pointer.y)) });
      }
    }
    const events = clicks.filter(e => e.place !== 'top left corner');

    let worst = 0;
    console.log(`${'place'.padEnd(20)} ${'pointed at'.padStart(13)} ${'shown at'.padStart(19)} ${'off by'.padStart(15)}   pointer on the display`);
    for (const p of places) {
      const s = p.shown;
      p.at = { x: p.pointer.x < display.pointsW / 2 ? s.left : s.right, y: p.pointer.y < display.pointsH / 2 ? s.top : s.bottom };
      // Pointed into the border: the nearest place on the display.
      p.off = { x: p.at.x - Math.min(Math.max(p.x, L), R), y: p.at.y - Math.min(Math.max(p.y, T), B) };
      worst = Math.max(worst, Math.abs(p.off.x), Math.abs(p.off.y));
      console.log(`${p.name.padEnd(20)} ${`${p.x},${p.y}`.padStart(13)} ${`${p.at.x.toFixed(2)},${p.at.y.toFixed(2)}`.padStart(19)} ` +
        `${`${p.off.x.toFixed(2)},${p.off.y.toFixed(2)}`.padStart(15)}   ${p.pointer.x},${p.pointer.y}${p.came ? '' : '   NO NEW PICTURE'}`);
    }
    const byPlace = new Map();
    for (const e of clicks) byPlace.set(e.place, [...(byPlace.get(e.place) || []), `${e.name} ${e.off.toFixed(3)}`]);
    for (const [name, list] of byPlace) console.log(`clicks at ${name}, points from the pointer above: ${list.join(', ')}`);

    // A pointer on the last point is one pixel short of the last pixel at 2x.
    const limit = display.w > display.pointsW ? 1.3 : 0.6, wrong = opt.expect === 'old' && border;
    const kinds = new Set(events.map(e => `${e.place} ${e.name}`)).size, off = Math.max(0, ...clicks.map(e => e.off));
    const right = places.every(p => p.came) && kinds === 9 && off < 0.01 && (wrong ? worst > 2.5 : worst <= limit);
    const ok = right || opt.expect === 'before';
    console.log(`${right ? 'ok' : 'NOT OK'}: ${opt.expect} build, ${opt.mode}, ${opt.codec}, ${display.w}x${display.h} in ${W}x${H}: at most ` +
      `${worst.toFixed(2)} picture pixels off (${wrong ? 'more than 2.5 expected' : `limit ${limit}`}), ${kinds} of 9 clicks and scrolls, ` +
      `slowest picture ${Math.max(...places.map(p => p.ms))} ms`);
    return { ok, display, picture: [W, H], worst, places, events };
  };

  const rounds = [await round()];
  if (beside) {
    // That host captures while it hears a viewer. Its picture is taken and not shown.
    const at = { control: 48400, mouse: 48412, video: 48402, relay: 48411 };
    const sink = dgram.createSocket('udp4');
    await new Promise(r => sink.bind(at.video, lo, r));
    const other = single('beside', at, beside, 30), log = path.join(opt.out, 'beside.log');
    const heard = setInterval(() => mouse.send(datagram(0x43, [0, 0, 0, 0, 0, 0, 0, 0]), at.mouse, lo), 1000);
    await until('capture of the other host', 30, () => /^capture\.buffer /m.test(fs.readFileSync(log, 'utf8')));
    await sleep(2000);
    console.log(`a host in one process on the same address, encoding at ${beside[1]}x${beside[2]}, now captures too`);
    // Its own moves by UDP: through the relay of the two services, which show
    // another picture. Asked while both capture.
    const w = Number(beside[1]), h = Number(beside[2]), fit = Math.min(w / display.w, h / display.h);
    const left = Math.round((w - display.w * fit) / 2), top = Math.round((h - display.h * fit) / 2);
    let worst = 0;
    for (const [name, x, y, atX, atY] of [['first', left, top, 0, 0],
      ['last', w - 1 - left, h - 1 - top, display.pointsW - 1, display.pointsH - 1]]) {
      line.write(control(0x24, [...u16(32768), ...u16(32768)]));
      await sleep(300);
      mouse.send(datagram(0x24, [...u16(Math.round(x / (w - 1) * 65535)), ...u16(Math.round(y / (h - 1) * 65535))]), at.mouse, lo);
      await sleep(500);
      const got = await where(), off = Math.max(Math.abs(got.x - atX), Math.abs(got.y - atY));
      worst = Math.max(worst, off);
      console.log(`that host's ${name} picture pixel ${x},${y} by UDP puts the pointer on ${got.x},${got.y}; the display's is ${atX},${atY}: ${off.toFixed(2)} points off`);
    }
    console.log(`${worst <= 1 ? 'ok' : 'NOT OK'}: ${opt.expect} build, moves by UDP to the host beside go by its own picture`);
    if (worst > 1) rounds.push({ ok: opt.expect === 'before' });
    rounds.push(await round());
    clearInterval(heard);
    sink.close();
    other.meant = true;
    other.kill('SIGKILL');
    await sleep(1000);
    console.log('that host was killed');
    rounds.push(await round());
  }
  if (opt.kill) {
    // The picture's last row, with nobody capturing: the pointer goes where
    // the position is on the whole display, as before pictures had an area.
    const { w: W, h: H } = pictures.at(-1), fit = Math.min(W / display.w, H / display.h);
    const x = Math.round(W / 2), y = Math.floor((H + display.h * fit) / 2) - 1;
    const at = [x / (W - 1) * (display.pointsW - 1), y / (H - 1) * (display.pointsH - 1)];
    const capture = opt.kill === 'capture', log = path.join(opt.out, 'video.log');
    if (capture) {
      const k = spawnSync('killall', ['-9', 'replayd'], { encoding: 'utf8' });
      console.log(`killall replayd: ${k.status} ${(k.stderr || '').trim()}`);
      const said = await until('end of the capture', 20, () => /^ScreenCaptureKit stopped: .*$/m.exec(fs.readFileSync(log, 'utf8')));
      console.log(`host: ${said[0]}`);
    } else {
      const video = children.find(c => c.spawnargs.includes('video') && c.spawnargs.includes('--service'));
      video.meant = true;
      video.kill('SIGKILL');
    }
    await sleep(1500);
    line.write(control(0x24, [...u16(Math.round(W / 4)), ...u16(Math.round(H / 4))]));
    await sleep(300);
    line.write(control(0x24, [...u16(Math.round(x / (W - 1) * 65535)), ...u16(Math.round(y / (H - 1) * 65535))]));
    await sleep(500);
    const got = await where(), off = Math.max(Math.abs(got.x - at[0]), Math.abs(got.y - at[1]));
    console.log(`${capture ? 'the capture was ended by the system' : 'the video service was killed'}: the picture's last row ${y} puts the pointer on ${got.x},${got.y}; as sent it is ` +
      `${at.map(v => v.toFixed(2)).join(',')}: ${off < 0.6 ? 'no area is in use' : `the area of the ${capture ? 'ended capture' : 'dead one'} is STILL IN USE`}`);
    if (off >= 0.6) rounds.push({ ok: opt.expect === 'before' });
    if (!capture) {
      const count = pictures.length;
      needKey = true;
      startVideo('video-again');
      await until('picture of the new video service', 30, () => { askKeyframe(); return pictures.length > count; });
      await sleep(1500);
      console.log('the video service runs again');
      rounds.push(await round());
    }
  }
  if (flip) {
    for (let i = 0; i < 10; i++) {
      const to = i % 2 ? size : flip, from = stageText.length;
      stage.stdin.write(`mode ${to[1]} ${to[2]}\n`);
      await ready(from);
      asked(to[1], to[2]);
      await sleep(1000);
    }
    const lines = fs.readFileSync(path.join(opt.out, 'host.log'), 'utf8').split('\n');
    console.log(`ten changes between ${opt.size} and ${opt.flip}: ${lines.filter(l => l.startsWith('capture.buffer ')).length} capture.buffer lines, ` +
      `${lines.filter(l => l.startsWith('Capture session ') && l.includes('target=')).length} capture session(s)`);
  }
  if (then) {
    const before = pictures.at(-1), from = stageText.length, since = Date.now();
    stage.stdin.write(`mode ${then[1]} ${then[2]}\n`);
    await ready(from);
    asked(then[1], then[2]);
    const other = q => q.w !== before.w || q.h !== before.h, resized = () => other(pictures.at(-1));
    const changed = Date.now();
    if (opt.encode) await sleep(8000);  // the picture keeps its size: time to follow the display
    else if (opt.expect !== 'old') await until('picture of the new size', 30, resized);
    else while (!resized() && Date.now() - changed < 12000) await sleep(20);
    console.log(opt.encode ? 'the display changed, the picture keeps its size'
      : resized() ? `the picture followed the display after ${pictures.find(q => q.t >= since && other(q)).t - since} ms`
        : 'the picture did NOT follow the display in 12 s');
    await sleep(1500);
    rounds.push(await round());
  }

  running = false;
  clearInterval(pinging);
  const hostLog = ['video', 'video-again', 'control', 'host', 'beside'].map(n => path.join(opt.out, `${n}.log`)).filter(f => fs.existsSync(f)).map(f => fs.readFileSync(f, 'utf8')).join('');
  for (const l of hostLog.split('\n').filter(l => /^Picture area:|^Capture session \d+: |^capture\.buffer |^Display changed: |^encoder\.format /.test(l)).slice(0, 24)) {
    console.log(`host: ${l.slice(0, 330)}`);
  }
  fs.writeFileSync(path.join(opt.out, 'result.json'), JSON.stringify(rounds, null, 1));
  console.log(`${pictures.length} pictures, ${lost} frames lost, ${((Date.now() - began) / 1000).toFixed(0)} s`);
  if (!rounds.every(r => r.ok)) return fail('see above');
  finish(0);
}
main();
