// Temporary, for this branch's CI only, removed before review.
//
// A viewer for a host on this machine. It points at places in the picture it
// receives, as the real viewer does (positions over the whole picture, the
// border included), and looks where the picture then shows the pointer.
//
//   node viewer.js
//     --host <JerisLinkHost> --helper <JerisLinkInputHelper>
//     --stage <stage> --decode <decode>
//     --size main | <w>x<h> | <w>x<h>@2x    the display to point at, in pixels
//     --mode services | one                 two services, or capture and control in one process
//     --expect fixed | old                  old: only report, but a border must show the error
//     --out <folder>                        logs, the stream and result.json
'use strict';
const { spawn, spawnSync } = require('child_process');
const dgram = require('dgram');
const fs = require('fs');
const net = require('net');
const os = require('os');
const path = require('path');

const opt = {};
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
setTimeout(() => fail('not finished in 110 s'), 110000).unref();
const began = Date.now();

function start(name, file, args, env = {}, stdio) {
  const log = fs.openSync(path.join(opt.out, `${name}.log`), 'w');
  const child = spawn(file, args, { env: { ...process.env, ...env }, stdio: stdio || ['ignore', log, log] });
  child.on('exit', (code, signal) => { if (running) fail(`${name} ended: ${code ?? signal}`); });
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
    await sleep(50);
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

const frames = [];  // complete, in order, from a keyframe on
const parts = new Map();
let lastID = 0, needKey = true, lost = 0, newestAt = 0;
function videoPacket(b, askKeyframe) {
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
  newestAt = Date.now();
  frames.push({ point: 0, data: Buffer.concat(f.data) });
}
function writeStream(file, list) {
  fs.writeFileSync(file, Buffer.concat(list.flatMap(f => {
    const head = Buffer.alloc(8);
    head.writeUInt32BE(f.point, 0);
    head.writeUInt32BE(f.data.length, 4);
    return [head, f.data];
  })));
}
function decode(file) {
  const r = spawnSync(opt.decode, [file], { encoding: 'utf8', maxBuffer: 1 << 26 });
  const seen = new Map();
  for (const m of r.stdout.matchAll(/^point=(\d+) frame=(\d+)x(\d+) x=([-\d.]+),([-\d.]+) y=([-\d.]+),([-\d.]+)$/gm)) {
    const [point, w, h, left, right, top, bottom] = m.slice(1).map(Number);
    seen.set(point, { w, h, left, right, top, bottom });
  }
  return { seen, text: r.stdout + r.stderr, status: r.status };
}

// MARK: one run

async function main() {
  // The display and the window to point at.
  const size = /^(\d+)x(\d+)(@2x)?$/.exec(opt.size);
  const stage = start('stage', opt.stage, size ? [size[1], size[2], size[3] ? '1' : '0'] : ['main'], {}, ['pipe', 'pipe', 'inherit']);
  let stageText = '';
  stage.stdout.on('data', d => { stageText += d; fs.appendFileSync(path.join(opt.out, 'stage.log'), d); });
  const ready = await until('display', 30, () => /^ready points=(\d+)x(\d+) pixels=(\d+)x(\d+)$/m.exec(stageText));
  const [pointsW, pointsH, displayW, displayH] = ready.slice(1).map(Number);
  const scale = displayW / pointsW;
  const where = async () => {
    const from = stageText.length;
    stage.stdin.write('where\n');
    const m = await until('pointer', 5, () => /^where ([-\d.]+) ([-\d.]+)$/m.exec(stageText.slice(from)));
    return { x: Number(m[1]), y: Number(m[2]) };
  };

  // The programs, as launchd runs them (or JerisLink Support, in one process).
  const folder = fs.mkdtempSync(path.join(fs.realpathSync(os.tmpdir()), 'probe-'));
  start('helper', opt.helper, []);
  await until('input helper', 15, async () => { const s = await connect(38410); if (s) s.destroy(); return s; });
  await sleep(300);
  if (services) {
    const env = {
      JERISLINK_VIDEO_SETTINGS: path.join(folder, 'video-settings.plist'),
      JERISLINK_LISTEN_PLIST: path.join(folder, 'listen.plist'),
      JERISLINK_NETWORK_CONF: path.join(folder, 'network.conf'),
      JERISLINK_AUTH_PENDING: path.join(folder, 'pending'),
      JERISLINK_SESSION_SOCKET: path.join(folder, 's'),
      JERISLINK_BIND_IP: lo, JERISLINK_CLIENT_IP: lo, XPC_SERVICE_NAME: '0',
    };
    start('control', opt.host, ['--service', 'control', '--control-inject'], env);
    start('video', opt.host, ['--service', 'video'], env);
  } else {
    start('host', opt.host, ['--duration', '86400', '--fps', '60', '--bitrate-mbps', '25', '--codec', 'h264', '--range', 'full',
      '--keyframe-interval', '600', '--capture-queue-depth', '2', '--capture-handoff', 'queue',
      '--bind-ip', lo, '--client-ip', lo, '--client-port', String(ports.video), '--packet-bytes', '1200',
      '--control-port', String(ports.control), '--relay-port', String(ports.relay), '--mouse-udp-port', String(ports.mouse),
      '--control-client-ip', lo, '--control-inject', '--hide-cursor', '--output', '/dev/null'],
      { JERISLINK_VIDEO_SETTINGS: path.join(folder, 'video-settings.plist') });
  }

  // The viewer: the control connection, then the video.
  const line = await until('control connection', 20, () => connect(ports.control));
  line.on('data', () => {});
  line.on('close', () => { if (running) fail('control connection closed'); });
  const mouse = dgram.createSocket('udp4'), video = dgram.createSocket({ type: 'udp4', recvBufferSize: 4 << 20 });
  const askKeyframe = () => mouse.send(datagram(0x40), ports.mouse, lo);
  video.on('message', b => videoPacket(b, askKeyframe));
  await new Promise(r => video.bind(ports.video, lo, r));
  const ping = () => {
    mouse.send(datagram(0x43, [0, 0, 0, 0, 0, 0, 0, 0]), ports.mouse, lo);
    line.write(control(0x01, [1, 2, 3, 4]));
  };
  ping();
  const pinging = setInterval(ping, 1000);
  await until('video frame', 30, () => frames.length > 0);
  await sleep(1500);

  // The size of the picture, from the picture.
  const first = path.join(opt.out, 'first.bin');
  writeStream(first, frames.map((f, i) => ({ ...f, point: i + 1 })));
  const opened = decode(first);
  const newest = opened.seen.get(frames.length);
  if (!newest) throw new Error(`first frames not decoded:\n${opened.text}`);
  const { w: W, h: H } = newest;

  // Where the display's picture is in it: whole, in its shape, in the middle.
  const fit = Math.min(W / displayW, H / displayH);
  const cw = displayW * fit, ch = displayH * fit, bx = (W - cw) / 2, by = (H - ch) / 2;
  const border = bx > 0.5 || by > 0.5;
  const L = Math.ceil(bx), R = Math.floor(bx + cw) - 1, T = Math.ceil(by), B = Math.floor(by + ch) - 1;
  const mx = Math.round(W / 2), my = Math.round(H / 2);
  console.log(`display ${displayW}x${displayH} (${pointsW}x${pointsH} points), picture ${W}x${H}, ` +
    `the display in it ${cw.toFixed(1)}x${ch.toFixed(1)} at ${bx.toFixed(1)},${by.toFixed(1)}`);

  const places = [
    ['top left corner', L, T], ['top right corner', R, T], ['bottom left corner', L, B], ['bottom right corner', R, B],
    ['top edge', mx, T], ['bottom edge', mx, B], ['left edge', L, my], ['right edge', R, my],
    ['centre', mx, my], ['a quarter in', Math.round(W / 4), Math.round(H / 4)],
    ['three quarters', Math.round(W * 3 / 4), Math.round(H * 3 / 4)], ['off centre', Math.round(W * 0.9), Math.round(H * 0.6)],
    ['frame corner 1', 0, 0], ['frame corner 2', W - 1, 0], ['frame corner 3', 0, H - 1], ['frame corner 4', W - 1, H - 1],
  ].map(([name, x, y]) => ({ name, x, y, nx: Math.round(x / (W - 1) * 65535), ny: Math.round(y / (H - 1) * 65535) }));
  const move = p => control(0x24, [...u16(p.nx), ...u16(p.ny)]);
  // The picture of a pointer at rest: a new frame, and then none for a while.
  const settle = async (p, send) => {
    const before = frames.length;
    const quiet = () => frames.length > before && !needKey && Date.now() - newestAt > 250;
    send();
    for (let end = Date.now() + 1500; !quiet() && Date.now() < end;) await sleep(20);
    if (!quiet()) askKeyframe();  // nothing changed on the display, or a frame got lost
    for (let end = Date.now() + 1500; !quiet() && Date.now() < end;) await sleep(20);
    p.pointer = await where();
    p.frame = frames.length;
    frames[p.frame - 1].point = p.frame;
  };
  const middle = () => settle({}, () => line.write(move(places[8])));
  await middle();
  for (const p of places) await settle(p, () => line.write(move(p)));

  // The same place by UDP, through the video process and the relay.
  const byUDP = { ...places[3], name: 'bottom right by UDP' };
  await middle();
  await settle(byUDP, () => mouse.send(datagram(0x24, [...u16(byUDP.nx), ...u16(byUDP.ny)]), ports.mouse, lo));
  places.push(byUDP);

  // Clicks and scrolls land where the viewer pointed: position and press in
  // one write, as the real viewer sends them.
  const events = [];
  for (const p of [places[0], places[3], places[11]]) {
    await middle();
    const from = stageText.length;
    line.write(Buffer.concat([move(p), control(0x25, [0, 1, 1])]));
    await sleep(60);
    line.write(Buffer.concat([move(p), control(0x25, [0, 0, 1])]));
    await sleep(60);
    line.write(Buffer.concat([move(p), control(0x22, [...u16(0), ...u16(-30 & 0xffff)])]));
    await sleep(500);
    for (const m of stageText.slice(from).matchAll(/^event (\S+) ([-\d.]+) ([-\d.]+)/gm)) {
      events.push({ place: p.name, name: m[1], at: { x: Number(m[2]), y: Number(m[3]) }, pointer: p.pointer });
    }
  }

  running = false;
  clearInterval(pinging);
  for (const c of children) c.kill('SIGTERM');
  const stream = path.join(opt.out, 'stream.bin');
  writeStream(stream, frames);
  const got = decode(stream);

  let worst = 0, missing = 0;
  console.log(`${'place'.padEnd(20)} ${'pointed at'.padStart(13)} ${'shown at'.padStart(19)} ${'off by'.padStart(15)}   pointer on the display`);
  for (const p of places) {
    const s = got.seen.get(p.frame);
    if (!s) { missing++; console.log(`${p.name.padEnd(20)} no decoded frame`); continue; }
    p.shown = { x: p.pointer.x < pointsW / 2 ? s.left : s.right, y: p.pointer.y < pointsH / 2 ? s.top : s.bottom };
    // Pointed into the border: the nearest place on the display.
    p.off = { x: p.shown.x - Math.min(Math.max(p.x, L), R), y: p.shown.y - Math.min(Math.max(p.y, T), B) };
    worst = Math.max(worst, Math.abs(p.off.x), Math.abs(p.off.y));
    console.log(`${p.name.padEnd(20)} ${`${p.x},${p.y}`.padStart(13)} ${`${p.shown.x.toFixed(2)},${p.shown.y.toFixed(2)}`.padStart(19)} ` +
      `${`${p.off.x.toFixed(2)},${p.off.y.toFixed(2)}`.padStart(15)}   ${p.pointer.x},${p.pointer.y}`);
  }
  let eventsOff = 0;
  for (const e of events) {
    const d = Math.max(Math.abs(e.at.x - e.pointer.x), Math.abs(e.at.y - e.pointer.y));
    eventsOff = Math.max(eventsOff, d);
    console.log(`${e.name.padEnd(6)} at ${e.place}: window got it at ${e.at.x},${e.at.y}, ${d.toFixed(3)} points from the pointer above`);
  }
  // A pointer on the last point is one pixel short of the last pixel at 2x.
  const limit = scale > 1 ? 1.3 : 0.6;
  const hostLog = ['video', 'host'].map(n => path.join(opt.out, `${n}.log`)).filter(f => fs.existsSync(f)).map(f => fs.readFileSync(f, 'utf8')).join('');
  for (const l of hostLog.split('\n').filter(l => /^Picture area:|Capture session \d+:|capture\.buffer /.test(l)).slice(0, 6)) console.log(`host: ${l.slice(0, 260)}`);
  fs.writeFileSync(path.join(opt.out, 'result.json'), JSON.stringify({ display: [displayW, displayH], picture: [W, H], worst, places, events }, null, 1));
  const kinds = new Set(events.map(e => `${e.place} ${e.name}`));
  let ok = missing === 0;
  if (opt.expect === 'old' && border) ok = ok && worst > 2.5;
  else ok = ok && worst <= limit && kinds.size === 9 && eventsOff < 0.01;
  console.log(`${ok ? 'ok' : 'NOT OK'}: ${opt.expect} build, ${opt.mode}, ${opt.size}: at most ${worst.toFixed(2)} picture pixels off ` +
    `(limit ${opt.expect === 'old' && border ? 'none, more than 2.5 expected' : limit}), ${kinds.size} kinds of clicks and scrolls, ${frames.length} frames, ${lost} lost, ${((Date.now() - began) / 1000).toFixed(0)} s, ${got.text.trim().split('\n').pop()}`);
  if (!ok) return fail('see above');
  finish(0);
}
main();
