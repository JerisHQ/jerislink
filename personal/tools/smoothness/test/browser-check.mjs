// node test/browser-check.mjs <chrome-or-edge-executable>
// Opens jlsmooth-page.html?selftest=1 in a real headless browser (served
// from 127.0.0.1) and checks the frame hashes it draws against golden.json.
import { createServer } from 'node:http';
import { readFileSync, mkdtempSync, rmSync } from 'node:fs';
import { spawn } from 'node:child_process';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const exe = process.argv[2];
if (!exe) { console.error('usage: node browser-check.mjs <browser-executable>'); process.exit(2); }
const page = readFileSync(new URL('../jlsmooth-page.html', import.meta.url));
const golden = JSON.parse(readFileSync(new URL('../golden.json', import.meta.url), 'utf8'));

const server = createServer((req, res) => {
  if (req.url.split('?')[0] === '/jlsmooth-page.html') { res.writeHead(200, { 'content-type': 'text/html' }); res.end(page); }
  else { res.writeHead(404); res.end(); }
});
await new Promise((r) => server.listen(0, '127.0.0.1', r));
const url = 'http://127.0.0.1:' + server.address().port + '/jlsmooth-page.html?selftest=1';
const profile = mkdtempSync(join(tmpdir(), 'jlsmooth-browser-'));
const args = ['--headless=new', '--disable-gpu', '--no-first-run', '--no-default-browser-check',
  '--user-data-dir=' + profile, '--virtual-time-budget=10000', '--dump-dom', url];
if (process.platform === 'linux') args.unshift('--no-sandbox');

const out = await new Promise((resolve, reject) => {
  const p = spawn(exe, args, { stdio: ['ignore', 'pipe', 'pipe'] });
  let so = '', se = '';
  const timer = setTimeout(() => { p.kill(); reject(new Error('browser timed out\n' + se)); }, 120000);
  p.stdout.on('data', (d) => { so += d; });
  p.stderr.on('data', (d) => { se += d; });
  p.on('error', reject);
  p.on('close', (code) => { clearTimeout(timer); code === 0 ? resolve(so) : reject(new Error('browser exit ' + code + '\n' + se)); });
});
server.close();
try { rmSync(profile, { recursive: true, force: true }); } catch { /* the browser may still hold a file */ }

const m = /<pre id="selftest">([^<]*)<\/pre>/.exec(out);
if (!m || !m[1]) { console.error('no selftest output in the page DOM:\n' + out.slice(0, 2000)); process.exit(1); }
const got = JSON.parse(m[1].replace(/&quot;/g, '"').replace(/&amp;/g, '&'));
if (got.error) { console.error('page selftest error: ' + got.error); process.exit(1); }
let bad = 0;
for (const c of golden.cases) {
  const g = (got.cases || []).find((x) => x.name === c.name);
  const ok = g && g.sha256 === c.sha256;
  if (!ok) bad++;
  console.log((ok ? 'ok   ' : 'FAIL ') + c.name + ' ' + (g ? g.sha256 : '(missing)'));
}
if (got.version !== golden.version) { console.log('FAIL version ' + got.version); bad++; }
console.log(bad ? bad + ' mismatches' : 'browser frames match golden.json');
process.exit(bad ? 1 : 0);
