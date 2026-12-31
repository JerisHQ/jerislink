// For CI: captureAutoRecovery with the real host services and the real
// ScreenCaptureKit. A small viewer connects to the control and the video
// service on this machine and gets a picture; then this script ends macOS's
// capture daemon (replayd), which ScreenCaptureKit reports as a stopped stream.
//
//   node capture-recovery-ci.js <JerisLinkHost> [<store-receiver>]
//
// store-receiver (store-receiver-ci.cpp) then gets the packets too.
// It ends replayd for the whole user session, so it runs only where CI=true.
// stop-sharing-ci.js uses its viewer as well.
'use strict';
const { spawn, spawnSync } = require('child_process');
const dgram = require('dgram');
const fs = require('fs');
const net = require('net');
const os = require('os');
const path = require('path');

const [host, receiver] = process.argv.slice(2);
if (process.env.CI !== 'true' || !host) {
  console.error('only for CI: node capture-recovery-ci.js <JerisLinkHost> [<store-receiver>]');
  process.exit(2);
}
const lo = '127.0.0.1', ports = { control: 38400, mouse: 38412, video: 38402, sound: 38146 };
const sleep = ms => new Promise(r => setTimeout(r, ms));
let failures = 0;
const check = (ok, name) => { console.log(`${ok ? 'PASS' : 'FAIL'} ${name}`); if (!ok) failures++; };

async function until(seconds, holds) {
  for (const end = Date.now() + seconds * 1000; Date.now() < end; await sleep(50)) {
    const got = await holds();
    if (got) return got;
  }
  return false;
}

const u16 = v => [v >> 8 & 255, v & 255];
const control = (type, payload) => Buffer.from([0x4d, 0x52, 0x43, 0x31, 1, type, ...u16(payload.length), ...payload]);
let sequence = 0;
function mouseMessage(type, payload) {
  const b = Buffer.from([0x4d, 0x52, 0x4d, 0x31, 1, type, 0, 0, 0, 0, ...payload]);
  b.writeUInt32BE(++sequence, 6);
  return b;
}
const ping = () => mouseMessage(0x43, [0, 0, 0, 0, 0, 0, 0, 0]);
const askForSound = () => mouseMessage(0x45, [3, ...u16(ports.sound)]);  // on, as Opus
// All of frame `id` once more.
const nack = id => mouseMessage(0x41, [...u16(Math.floor(id / 2 ** 48)), ...u16(Math.floor(id / 2 ** 32)), ...u16(id >>> 16), ...u16(id), 1, 0, 0, 0xff, 0xff]);
const connect = port => new Promise(resolve => {
  const s = net.connect(port, lo);
  s.once('connect', () => { s.on('error', () => {}); resolve(s); });
  s.once('error', () => resolve(null));
});

async function session(on, script, videoEnv = {}) {
  const folder = fs.mkdtempSync(path.join(fs.realpathSync(os.tmpdir()), 'jl-recovery-'));
  const file = name => path.join(folder, name);
  fs.writeFileSync(file('video-settings.plist'), '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>' +
    `<key>codec</key><string>h264</string>${on ? '<key>captureAutoRecovery</key><true/>' : ''}</dict></plist>\n`);
  const env = {
    ...process.env, XPC_SERVICE_NAME: '0', JERISLINK_BIND_IP: lo, JERISLINK_CLIENT_IP: lo,
    JERISLINK_VIDEO_SETTINGS: file('video-settings.plist'), JERISLINK_LISTEN_PLIST: file('listen.plist'),
    JERISLINK_NETWORK_CONF: file('network.conf'), JERISLINK_AUTH_PENDING: file('pending'), JERISLINK_SESSION_SOCKET: file('s'),
  };
  const start = (service, more) => {
    const log = fs.openSync(file(`${service}.log`), 'a');
    return spawn(host, ['--service', service], { env: { ...env, ...more }, stdio: ['ignore', log, log] });
  };
  const agent = (label => ({
    begin() {
      const words = o => Object.entries(o).filter(([k]) => k.startsWith('JERISLINK_')).map(([k, v]) => `<key>${k}</key><string>${v}</string>`).join('');
      fs.writeFileSync(file('agent.plist'), '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict>' +
        `<key>Label</key><string>${label}</string><key>ProgramArguments</key><array><string>${host}</string><string>--service</string><string>video</string></array>` +
        `<key>EnvironmentVariables</key><dict>${words(env)}</dict><key>StandardOutPath</key><string>${file('video.log')}</string><key>StandardErrorPath</key><string>${file('video.log')}</string><key>RunAtLoad</key><true/></dict></plist>\n`);
      fs.writeFileSync(file('video.log'), '');
      const r = spawnSync('launchctl', ['bootstrap', `gui/${process.getuid()}`, file('agent.plist')], { encoding: 'utf8' });
      console.log(`launchd runs the video service: ${r.status} ${r.stderr.trim()}`);
      return this;
    },
    kill() { if (this.gone) return; this.gone = true; spawnSync('launchctl', ['bootout', `gui/${process.getuid()}/${label}`]); },
    get exitCode() { return /\bpid = \d+/.test(spawnSync('launchctl', ['print', `gui/${process.getuid()}/${label}`], { encoding: 'utf8' }).stdout) ? null : 1; },
    signalCode: null,
  }))('org.jeris.jerislink.ci.video');
  const services = [start('control'), videoEnv.launchd ? agent.begin() : start('video', videoEnv)];
  const log = () => fs.readFileSync(file('video.log'), 'utf8');
  const packets = [], frames = [];  // frames: the first packet of each: { id, key }
  // sound: how many packets of it. marks: how many there were of each when stop-sharing-ci.m said that the stop had been reported.
  const viewer = { there: true, wantsSound: false, sound: 0, marks: {}, times: { picture: [], sound: [] } };
  const video = dgram.createSocket('udp4');
  video.on('message', b => {
    if (b.toString('latin1') === 'STOP') { viewer.marks.picture = packets.length; return; }
    packets.push(b);
    viewer.times.picture.push(performance.timeOrigin + performance.now());
    if (b.toString('latin1', 0, 4) === 'MR02' && b.readUInt16BE(14) === 0 && (b[5] & 4) === 0) frames.push({ id: Number(b.readBigUInt64BE(6)), key: (b[5] & 1) !== 0 });
  });
  await new Promise(r => video.bind(ports.video, lo, r));
  const ear = dgram.createSocket('udp4');
  ear.on('message', b => { if (b.toString('latin1') === 'STOP') viewer.marks.sound = viewer.sound; else { viewer.sound++; viewer.times.sound.push(performance.timeOrigin + performance.now()); } });
  await new Promise(r => ear.bind(ports.sound, lo, r));
  let line, mouse, timer;
  // Another source port is another viewer session for the host.
  const newMouse = () => { if (mouse) mouse.close(); mouse = dgram.createSocket('udp4'); mouse.send(ping(), ports.mouse, lo); };
  try {
    line = await until(20, () => connect(ports.control));
    if (!line) throw new Error('no control connection');
    line.on('data', () => {});
    newMouse();
    timer = setInterval(() => {
      line.write(control(0x01, [1, 2, 3, 4]));
      if (viewer.there) mouse.send(ping(), ports.mouse, lo);
      if (viewer.there && viewer.wantsSound) mouse.send(askForSound(), ports.mouse, lo);
    }, 1000);
    if (!await until(30, () => frames.length > 0)) throw new Error('no first picture');
    await sleep(1500);
    await script({
      log, file, packets, frames, viewer, newMouse,
      videoRuns: () => services[1].exitCode === null && services[1].signalCode === null,
      // As after a loss: its last frames once more.
      asksAgain: () => { for (const f of frames.slice(-8)) mouse.send(nack(f.id), ports.mouse, lo); },
      restartVideo: async () => {
        services[1].kill('SIGKILL');
        await sleep(300);
        services[1] = start('video', videoEnv);
      },
    });
  } catch (e) {
    check(false, `${on ? 'on' : 'off'}: ${e.message}`);
  }
  clearInterval(timer);
  if (line) line.destroy();
  if (mouse) mouse.close();
  video.close();
  ear.close();
  for (const s of services) s.kill('SIGTERM');
  await sleep(1000);
  for (const s of services) s.kill('SIGKILL');
  console.log(`--- the video service's log, setting ${on ? 'on' : 'off'}\n` + log().split('\n')
    .filter(l => /audio: capture|audio: session|starting video|capture\.|sharing\.|^Capture session|viewer_|new session|Picture area|ScreenCaptureKit|Fatal/.test(l)).map(l => l.slice(0, 260)).join('\n'));
}

const captures = v => (v.log().match(/^Capture session \d+: /gm) || []).length;
const daemon = () => spawnSync('pgrep', ['-x', 'replayd'], { encoding: 'utf8' }).stdout.trim().split(/\s+/).join(' ');
// SIGKILL: after a SIGTERM the stream just goes on.
async function endCaptureDaemon() {
  const before = daemon().split(' ').filter(Boolean);
  if (!before.length) throw new Error('no replayd to end');
  spawnSync('pkill', ['-KILL', '-x', 'replayd']);
  const gone = await until(5, () => !daemon().split(' ').some(pid => before.includes(pid)));
  check(gone, `replayd ${before.join(' ')} has ended, now ${daemon() || 'none'}`);
}

module.exports = { check, sleep, until, session, captures, failed: () => failures };
if (require.main === module) (async () => {
  await session(true, async v => {
    const sessions = () => v.log().split('MouseMove UDP new session').length - 1;
    const first = sessions();
    v.newMouse();
    check(await until(5, () => sessions() > first), 'on: a second viewer session is noticed');
    await sleep(2000);
    check(captures(v) === 1, 'on: it does not restart the capture that runs');

    await endCaptureDaemon();
    check(await until(15, () => v.log().includes('capture.stopped capture=1')), 'on: ScreenCaptureKit reports that the stream stopped');
    check(await until(30, () => v.log().includes('capture.new_frame_sent capture=2')), 'on: a new capture runs, and its first frame went out');
    // The id of the first capture's last frame. Some of its frames can have been on their way when it was ended.
    const last = Number((v.log().match(/^Capture session 1 complete: .* wire=(\d+)/m) || [])[1]);
    const next = await until(5, () => v.frames.find(f => f.id > last));
    check(next && next.key && next.id === last + 1 && v.frames.every((f, i) => i === 0 || f.id > v.frames[i - 1].id),
      `on: the viewer gets it, a keyframe, and the ids go on: frame ${last}, then ${next && next.id}`);
    if (receiver && next) {
      const kept = v.file(`live-on-old${v.frames.indexOf(next)}-new${next.id}.mr02`);
      fs.writeFileSync(kept, Buffer.concat(v.packets.flatMap(p => [Buffer.from([p.length >> 8, p.length & 255]), p])));
      const r = spawnSync(receiver, [kept], { encoding: 'utf8' });
      console.log(r.stdout.trimEnd());
      check(r.status === 0, 'on: the Store viewer would show it');
    }
    check(v.videoRuns() && !v.log().includes('Fatal'), 'on: the video service did not end');
  });
  await session(false, async v => {
    await endCaptureDaemon();
    check(await until(15, () => v.log().includes('ScreenCaptureKit stopped:')), 'off: ScreenCaptureKit reports that the stream stopped');
    await sleep(8000);
    check(captures(v) === 1 && !v.log().includes('capture.stopped') && !v.log().includes('captureAutoRecovery'),
      'off: no other capture, and nothing new in the log');
  });
  console.log(failures === 0 ? 'capture recovery: ok' : `capture recovery: ${failures} failed`);
  process.exit(failures === 0 ? 0 : 1);
})();
