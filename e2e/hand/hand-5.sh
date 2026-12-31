/bin/bash <<'E'
A=$HOME/Applications/JerisLink.app; H="$A/Contents/MacOS/JerisLinkHost"; S="$HOME/Library/Application Support/JerisLink/video-settings.plist"; D=$HOME/lab/probe; ok=1
"$H" --unregister < /dev/null; sleep 3; "$H" --register < /dev/null; sleep 20
for s in video control input-helper; do launchctl print "gui/$(id -u)/org.jeris.jerislink.agent.$s" 2>/dev/null | grep -q 'state = running' || { ok=; echo " STOP$s"; }; done
lsof -nP -iTCP:38400 -sTCP:LISTEN 2>/dev/null | grep -q LISTEN || { ok=; echo ''; }
[ "$(shasum -a 256 "$S" | cut -c1-64)" = $OLD_SETTINGS ] || { ok=; echo ''; }
if [ -n "$ok" ]; then for f in current kept; do [ ! -e "$D/$f" ] || mv "$D/$f" "$D/$f.by-hand"; done; rm -f "$D/in" "$D/back" "$D/next" "$D/timer" "$D/ask"
  echo '5 OK 298b339  STOP'; else echo '5  STOP'; fi
E
