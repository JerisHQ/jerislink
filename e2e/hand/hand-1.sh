/bin/bash <<'E'
J=org.example.launchd-probe; F="$HOME/Library/LaunchAgents/$J.plist"
launchctl bootout "gui/$(id -u)/$J" 2>/dev/null; rm -f "$F"; sleep 5
if launchctl print "gui/$(id -u)/$J" 2>&1 | grep -q 'Could not find service' && [ ! -e "$F" ] && ! pgrep -f "$HOME/lab/probe/(jl-bac[k]|probe[.]sh [a-z])" > /dev/null
then echo '1 OK  probe.sh '; else echo '1  STOP'; fi
E
