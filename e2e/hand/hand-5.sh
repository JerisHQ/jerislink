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
b=$(ifconfig | awk '$1 == "inet" && split($2, o, ".") == 4 && o[1] == 100 && o[2] >= 64 && o[2] <= 127 {print $2}'); case $b in *[!0-9.]*) b=;; esac
l=$(lsof -nP -iTCP:38400 -sTCP:LISTEN -Fpn 2>/dev/null); [ -n "$c" ] && [ "$(printf '%s\n' "$l" | sed -n 's/^p//p' | sort -u)" = "$c" ] || no ' 38400  control'
[ -z "$b" ] || printf '%s\n' "$l" | grep -qxF "n$b:38400" || no ' tailnet  '
[ "$(shasum -a 256 "$S" | cut -c1-64)" = $OLD_SETTINGS ] || no ''
[ -n "$ok" ] || { echo '5  STOP'; exit; }
echo "298b339  STOP${b:+}"
for f in current kept; do [ ! -e "$D/$f" ] || mv "$D/$f" "$D/$f.by-hand"; done; rm -f "$D/in" "$D/back" "$D/next" "$D/timer" "$D/ask" "$D/taken"
for f in current kept in back next timer ask taken; do [ ! -e "$D/$f" ] || no "$D/$f "; done
o=$(launchctl print "$G/$J" 2>&1); pgrep -f "$D/(jl-bac[k]|probe[.]sh [a-z])" > /dev/null; p=$?
case "$p,$o" in 1,*'Could not find service'*) [ ! -e "$HOME/Library/LaunchAgents/$J.plist" ];; *) false;; esac || no ' probe.sh '
if [ -z "$ok" ]; then echo '5  STOP'
elif [ -z "$b" ]; then echo '5  NOTE  tailnet  STOP'
else echo '5 OK '; fi
E
