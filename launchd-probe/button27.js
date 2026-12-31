// Temporary: macOS's own "Stop Sharing" button on macOS 27, found by its place.
//   osascript -l JavaScript stop-sharing-button.js allow | shown | press | press-next | close
'use strict';
function run(argv) {
  ObjC.import('Foundation'); ObjC.import('CoreGraphics');
  const app = Application.currentApplication(); app.includeStandardAdditions = true;
  const events = Application('System Events'), now = () => ($.NSDate.date.timeIntervalSince1970 * 1000).toFixed(1);
  const get = f => { try { return f(); } catch (e) { return undefined; } };
  const say = s => app.doShellScript(`cat >> "$SHOTS/what.txt" <<'END'\n${s}\nEND`);
  const names = () => events.processes().map(p => get(() => p.name())).filter(Boolean);
  const inside = name => [].concat(...(get(() => events.processes.byName(name).windows()) || []).map(w => [w].concat(get(() => w.entireContents()) || [])));
  const press = e => { e.actions.byName('AXPress').perform(); };
  const click = (x, y) => { for (const t of [$.kCGEventMouseMoved, $.kCGEventLeftMouseDown, $.kCGEventLeftMouseUp]) { $.CGEventPost($.kCGHIDEventTap, $.CGEventCreateMouseEvent(null, t, { x, y }, 0)); delay(0.1); } };
  const line = e => ['role', 'subrole', 'title', 'name', 'description', 'value', 'position', 'size'].map(k => { const v = get(() => e[k]()); return v === undefined || v === null || v === '' ? '' : `${k}=${JSON.stringify(v)}`; }).filter(Boolean).join(' ') + ` id=${get(() => e.attributes.byName('AXIdentifier').value()) || ''}`;
  const all = () => { const l = []; for (const n of names()) for (const e of inside(n)) { const p = get(() => e.position()), s = get(() => e.size()); if (p && s && p[0] > 450 && p[1] < 500) l.push({ n, e, p, s }); } return l; };
  if (argv[0] === 'allow') {
    const yes = inside('UserNotificationCenter').find(e => get(() => e.role()) === 'AXButton' && get(() => e.title()) === 'Allow');
    if (yes) { press(yes); delay(1); }
    return yes ? 'allowed' : 'not asked';
  }
  if (argv[0] === 'shown') return 'yes';
  if (argv[0] === 'close') { click(300, 300); delay(1); return 'closed'; }
  if (argv[0] === 'press') {
    for (const n of names()) for (const [i, b] of (get(() => events.processes.byName(n).menuBars()) || []).entries()) for (const m of get(() => b.menuBarItems()) || []) { const p = get(() => m.position()); if (p && p[0] > 600) say(`menu bar: ${n} ${i} ${line(m)}`); }
    click(770, 15); delay(2);
  }
  app.doShellScript(`screencapture -x "$SHOTS/open-${argv[0]}-$(date +%H%M%S).png"`);
  let l = all(); say(`== ${argv[0]}: ${l.length} things\n` + l.map(({ n, e }) => `${n}: ${line(e)}`).join('\n'));
  if (argv[0] === 'press-next') {
    if (!l.length) { click(770, 15); delay(2); l = all(); }
    const next = l.find(({ e }) => /chevron|forward|next/i.test(line(e)) && get(() => e.role()) === 'AXButton');
    if (!next) return 'there is no other stream';
    press(next.e); delay(1.5); app.doShellScript(`screencapture -x "$SHOTS/open-next-$(date +%H%M%S).png"`); l = all(); say('== after next\n' + l.map(({ n, e }) => `${n}: ${line(e)}`).join('\n'));
  }
  const stop = l.find(({ e, s }) => get(() => e.role()) === 'AXButton' && (/stop/i.test(line(e)) || s[0] > 200));
  if (!stop) return 'no button';
  say(`pressing: ${line(stop.e)}`);
  const before = now(); press(stop.e);
  return `pressed ${before} ${now()}`;
}
