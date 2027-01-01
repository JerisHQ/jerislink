/bin/bash <<'E'
A=$HOME/Applications/JerisLink.app; H="$A/Contents/MacOS/JerisLinkHost"; G="gui/$(id -u)/org.jeris.jerislink.agent"
[ -s $HOME/lab/by-hand.txt ] || { echo '3  STOP'; exit; }
none() { pgrep -f "$1" > /dev/null; [ $? = 1 ]; }
left() {
  r=; for s in video control input-helper; do
    case $s in input-helper) p='JerisLinkInputHelpe[r]';; *) p="JerisLinkHos[t] --service $s";; esac
    case "$(launchctl print "$G.$s" 2>&1)" in *'Could not find service'*) none "$p" || r="$r $s";; *) r="$r $s";; esac; done; [ -n "$r" ]; }
[ ! -x "$H" ] || "$H" --unregister < /dev/null; sleep 15
if left; then for s in video control input-helper; do launchctl bootout "$G.$s" 2>/dev/null; done; sleep 10; fi
if left; then echo "3  STOP${r} 4  1  3   "
elif [ -e "$A" ] && ! mv "$A" "$HOME/lab/by-hand-$(date +%Y%m%d-%H%M%S).app"; then echo '3  STOP'
else echo '3 OK '; fi
E
