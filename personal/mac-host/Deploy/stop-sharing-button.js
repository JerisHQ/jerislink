// Temporary: macOS's own "Stop Sharing" button, as somebody at the Mac would press it.
//   osascript -l JavaScript stop-sharing-button.js allow | shown | press | press-next | close
// press answers "pressed <ms> <ms>": the time right before and right after it.
'use strict';
function run(argv) {
  ObjC.import('Foundation');
  const events = Application('System Events'), now = () => ($.NSDate.date.timeIntervalSince1970 * 1000).toFixed(1);
  const get = f => { try { return f(); } catch (e) { return undefined; } };
  const inside = name => [].concat(...(get(() => events.processes.byName(name).windows()) || []).map(w => get(() => w.entireContents()) || []));
  const press = e => { e.actions.byName('AXPress').perform(); };
  const item = () => events.processes.byName('ControlCenter').menuBars[0].menuBarItems()
    .find(m => String(get(() => m.description())).startsWith('Audio and Video'));
  const button = holds => inside('ControlCenter').find(e => get(() => e.role()) === 'AXButton' && holds(e));

  if (argv[0] === 'allow') {
    const yes = inside('UserNotificationCenter').find(e => get(() => e.role()) === 'AXButton' && get(() => e.title()) === 'Allow');
    if (yes) { press(yes); delay(1); }
    return yes ? 'allowed' : 'not asked';
  }
  if (argv[0] === 'shown') return item() ? 'yes' : 'no';
  if (argv[0] === 'close') { if (inside('ControlCenter').length && item()) { item().click(); delay(1); } return 'closed'; }
  if (!item()) return 'the menu bar shows no sharing';
  if (!inside('ControlCenter').length) { item().click(); delay(1.5); }
  if (argv[0] === 'press-next') {
    const next = button(e => get(() => e.attributes.byName('AXIdentifier').value()) === 'chevron.forward');
    if (!next) return 'there is no other stream';
    press(next);
    delay(1);
  }
  const stop = button(e => (get(() => e.size()) || [0])[0] > 200);  // it has no words for a script
  if (!stop) return 'no button';
  const before = now();
  press(stop);
  return `pressed ${before} ${now()}`;
}
