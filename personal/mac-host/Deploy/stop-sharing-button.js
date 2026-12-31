// Temporary: macOS's own "Stop Sharing" button, as somebody at the Mac would press it.
//   osascript -l JavaScript stop-sharing-button.js allow | shown | press | press-next | close
'use strict';
function run(argv) {
  const events = Application('System Events');
  const get = f => { try { return f(); } catch (e) { return undefined; } };
  const inside = name => [].concat(...(get(() => events.processes.byName(name).windows()) || []).map(w => get(() => w.entireContents()) || []));
  const press = e => { e.actions.byName('AXPress').perform(); delay(1); };
  const item = () => events.processes.byName('ControlCenter').menuBars[0].menuBarItems()
    .find(m => String(get(() => m.description())).startsWith('Audio and Video'));
  const button = holds => inside('ControlCenter').find(e => get(() => e.role()) === 'AXButton' && holds(e));

  if (argv[0] === 'allow') {
    const yes = inside('UserNotificationCenter').find(e => get(() => e.role()) === 'AXButton' && get(() => e.title()) === 'Allow');
    if (yes) press(yes);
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
  }
  const stop = button(e => (get(() => e.size()) || [0])[0] > 200);  // it has no words for a script
  if (!stop) return 'no button';
  press(stop);
  return 'pressed';
}
