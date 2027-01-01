/bin/bash <<'E'
J=org.example.launchd-probe; F="$HOME/Library/LaunchAgents/$J.plist"
launchctl bootout "gui/$(id -u)/$J" 2>/dev/null; rm -f "$F"; sleep 5
o=$(launchctl print "gui/$(id -u)/$J" 2>&1); pgrep -f "$HOME/lab/probe/(jl-bac[k]|probe[.]sh [a-z])" > /dev/null; p=$?
case "$p,$o" in 1,*'Could not find service'*) [ ! -e "$F" ];; *) false;; esac &&
echo '1 OK  probe.sh ' || echo '1  STOP'
E
