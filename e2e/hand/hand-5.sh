/bin/bash <<'E'
A=$HOME/Applications/JerisLink.app; S="$HOME/Library/Application Support/JerisLink/video-settings.plist"; D=$HOME/lab/probe; J=org.example.launchd-probe; G="gui/$(id -u)"; ok=1
no() { ok=; echo " STOP$1"; }
whole() { (cd "${1%/*}" && find "${1##*/}" -type f | LC_ALL=C sort | while IFS= read -r f; do shasum -a 256 "$f" || exit 1; done | shasum -a 256 | cut -c1-64); }
[ "$(whole "$A")" = $OLD_APP ] || { echo '5  STOP'; exit; }
H="$A/Contents/MacOS/JerisLinkHost"; "$H" --unregister < /dev/null; sleep 3; "$H" --register < /dev/null; sleep 20
for s in video control input-helper; do
  case $s in input-helper) x='Helpers/JerisLink Input Helper.app/Contents/MacOS/JerisLinkInputHelper';; *) x='Library/Helpers/JerisLink Service.app/Contents/MacOS/JerisLinkHost';; esac
  p=$(launchctl print "$G/org.jeris.jerislink.agent.$s" 2>/dev/null | sed -n 's/^[[:space:]]pid = \([0-9][0-9]*\)$/\1/p' | head -n 1)
  [ -n "$p" ] && [ "$(lsof -a -p "$p" -d txt -Fn 2>/dev/null | sed -n 's/^n//p' | head -n 1)" = "$A/Contents/$x" ] || no "$s "; [ $s != control ] || c=$p
done
l=$(lsof -nP -iTCP:38400 -sTCP:LISTEN -Fp 2>/dev/null | sed -n 's/^p//p' | sort -u); [ -n "$l" ] && [ "$l" = "$c" ] || no ' 38400  control'
[ "$(shasum -a 256 "$S" | cut -c1-64)" = $OLD_SETTINGS ] || no ''
[ -n "$ok" ] || { echo '5  STOP'; exit; }
echo '298b339  STOP'
for f in current kept; do [ ! -e "$D/$f" ] || mv "$D/$f" "$D/$f.by-hand"; done; rm -f "$D/in" "$D/back" "$D/next" "$D/timer" "$D/ask" "$D/taken"
for f in current kept in back next timer ask taken; do [ ! -e "$D/$f" ] || no "$D/$f "; done
o=$(launchctl print "$G/$J" 2>&1); pgrep -f "$D/(jl-bac[k]|probe[.]sh [a-z])" > /dev/null; p=$?
case "$p,$o" in 1,*'Could not find service'*) [ ! -e "$HOME/Library/LaunchAgents/$J.plist" ];; *) false;; esac || no ' probe.sh '
[ -n "$ok" ] && echo '5 OK ' || echo '5  STOP'
E
