#!/bin/bash
# Temporary: an app captures the screen and the sound; what does the menu bar offer, and what does macOS report when it is pressed?
limit() { perl -e 'alarm shift; exec @ARGV' "$@"; }
js() { limit 80 osascript -l JavaScript - "$@" 2>&1; }
LIB='const se = Application("System Events"); const get = f => { try { const v = f(); return v === null || v === undefined ? "" : String(v) } catch (e) { return "-" } };
const words = e => [get(() => e.role()), get(() => e.title()), get(() => e.description()), get(() => e.value()), get(() => e.attributes.byName("AXIdentifier").value()), get(() => e.help())];
const all = () => { const r = []; for (const n of ["ControlCenter", "SystemUIServer", "UserNotificationCenter", "universalAccessAuthWarn", "SharingProbe"]) { let ws = []; try { ws = se.processes.byName(n).windows() } catch (e) {} for (const w of ws) { let es = []; try { es = w.entireContents() } catch (e) {} r.push([n, w]); for (const e of es) r.push([n, e]) } } return r };'
dump() { echo "== $1"; screencapture -x "$1.png"; { echo "$LIB"; echo 'all().map(([n, e]) => n + " | " + words(e).join(" | ") + " | " + get(() => e.position()) + " | " + get(() => e.size()) + " | " + get(() => e.actions.name())).join("\n")'; } | js | cut -c1-260 | head -90; }
bar() { { echo "$LIB"; echo 'const o = []; for (const p of se.processes()) { const n = get(() => p.name()); let bars = []; try { bars = p.menuBars() } catch (e) {} bars.forEach((b, i) => { if (i === 0 && !["ControlCenter", "SystemUIServer"].includes(n)) return; try { for (const m of b.menuBarItems()) o.push("bar | " + n + " | " + get(() => m.title()) + " | " + get(() => m.description()) + " | " + get(() => m.position())) } catch (e) {} }) } o.join("\n")'; } | js; }
press() { { echo "$LIB"; echo "const want = $1; let r = 'nothing like ' + want;"; cat <<'JS'
for (const [n, e] of all()) { const t = words(e).join(" "); if (want.test(t)) { const a = get(() => e.actions.name()); if (a.includes("AXPress")) { e.actions.byName("AXPress").perform(); r = "pressed " + t; break } } } r
JS
} | js | cut -c1-200; }
center() { limit 30 osascript -e 'tell application "System Events" to tell process "ControlCenter" to click (first menu bar item of menu bar 1 whose description starts with "Control Center")' 2>&1; sleep 2; }
said() { grep -E 'REPORT|rror' app.txt; tail -1 app.txt; }
A="$PWD/SharingProbe.app"; mkdir -p "$A/Contents/MacOS"; cp SharingProbe "$A/Contents/MacOS/"
printf '<?xml version="1.0" encoding="UTF-8"?>\n<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>org.jeris.sharingprobe</string><key>CFBundleName</key><string>SharingProbe</string><key>CFBundleExecutable</key><string>SharingProbe</string><key>CFBundlePackageType</key><string>APPL</string><key>CFBundleShortVersionString</key><string>1.0</string></dict></plist>\n' > "$A/Contents/Info.plist"
codesign --force --sign - "$A"
for db in "/Library/Application Support/com.apple.TCC/TCC.db" "$HOME/Library/Application Support/com.apple.TCC/TCC.db"; do
  sudo sqlite3 "$db" "create temp table t as select * from access where service='kTCCServiceScreenCapture' and client='/bin/bash'; update t set client='org.jeris.sharingprobe', client_type=0, csreq=null; insert or replace into access select * from t; select service, client, auth_value from access where client like 'org.jeris%';"
done
sudo killall tccd 2> /dev/null; ls -la "$HOME/Library/Group Containers/group.com.apple.replayd/" 2>&1 | head; plutil -p "$HOME/Library/Group Containers/group.com.apple.replayd/ScreenCaptureApprovals.plist" 2>&1 | head -20
open -n --stdout "$PWD/app.txt" --stderr "$PWD/app.txt" "$A"; sleep 7; cat app.txt; dump app-0; bar
press '/^AXButton Allow/' ; sleep 3; tail -1 app.txt
controls() { limit 30 osascript -e 'tell application "System Events" to tell process "ControlCenter" to click (first menu bar item of menu bar 1 whose description starts with "Audio and Video")' 2>&1; sleep 2; }
# "Stop Sharing" has no words for a script: it is the one wide button.
stop() { { echo "$LIB"; cat <<'JS'
let r = 'no wide button'; for (const [n, e] of all()) { if (n === 'ControlCenter' && get(() => e.role()) === 'AXButton' && Number(get(() => e.size()).split(',')[0]) > 200) { e.actions.byName('AXPress').perform(); r = 'pressed the wide button at ' + get(() => e.position()) } } r
JS
} | js; }
controls; dump app-1; echo "t0 $(tail -1 app.txt)"; stop; sleep 1; said; sleep 3; dump app-2; said; bar
controls; dump app-3; stop; sleep 4; dump app-4; said; bar
sleep 2; echo "== all of it"; cat app.txt
