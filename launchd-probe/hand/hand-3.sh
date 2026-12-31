/bin/bash <<'E'
A=$HOME/Applications/JerisLink.app; H="$A/Contents/MacOS/JerisLinkHost"
[ -s $HOME/lab/by-hand.txt ] || { echo '3  STOP'; exit; }
[ ! -x "$H" ] || "$H" --unregister < /dev/null; sleep 15
if pgrep -f 'JerisLinkHos[t] --service' > /dev/null; then for s in video control input-helper; do launchctl bootout "gui/$(id -u)/org.jeris.jerislink.agent.$s" 2>/dev/null; done; sleep 10; fi
if pgrep -f 'JerisLinkHos[t] --service' > /dev/null; then echo '3  STOP'
elif [ -e "$A" ] && ! mv "$A" "$HOME/lab/by-hand-$(date +%Y%m%d-%H%M%S).app"; then echo '3  STOP'
else echo '3 OK '; fi
E
