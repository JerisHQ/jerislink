# TEMPORARY: the whole script with the two real versions, the real services and the real launchd. usage: bash e2e.sh <old JerisLink.app> <new JerisLink.app> <commit of the new one> <script>
bad=0; old=$1; new=$2; c=$3; J=$HOME/lab; D=$J/pr131; A=$HOME/Applications/JerisLink.app; X='Contents/Library/Helpers/JerisLink Service.app/Contents/MacOS/JerisLinkHost'; S="$HOME/Library/Application Support/JerisLink/video-settings.plist"; JOB=org.jeris.jerislink.pr131-back
yes() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; bad=$((bad+1)); fi; }
h() { shasum -a 256 "$1" | cut -c1-64; }
whole() { (cd "${1%/*}" && find "${1##*/}" -type f | LC_ALL=C sort | while IFS= read -r f; do shasum -a 256 "$f" || exit 1; done | shasum -a 256 | cut -c1-64); }
exe() { lsof -a -p "$1" -d txt -Fn 2>/dev/null | sed -n 's/^n//p' | head -n 1; }
pid() { launchctl print "gui/$(id -u)/org.jeris.jerislink.agent.$1" 2>/dev/null | sed -n 's/^[[:space:]]pid = //p' | head -1; }
is() { [ "$(whole "$A")" = "$1" ] && [ "$(h "$(exe "$(pid video)")")" = "$2" ] && [ "$(h "$(exe "$(pid control)")")" = "$2" ] && [ "$(exe "$(pid input-helper)")" = "$A/Contents/Helpers/JerisLink Input Helper.app/Contents/MacOS/JerisLinkInputHelper" ]; }
gone() { ! launchctl print "gui/$(id -u)/$JOB" > /dev/null 2>&1 && [ ! -e "$HOME/Library/LaunchAgents/$JOB.plist" ] && ! pgrep -f 'pr131/(jl-bac[k]|pr131[.]sh tic[k])' > /dev/null; }
run() { echo "\$ $*"; s=$SECONDS; bash "$D/pr131.sh" "$@" 2>&1 | sed 's/^/    /'; r=${PIPESTATUS[0]}; echo "    exit $r after $((SECONDS-s)) s"; }
sw_vers | paste -sd' ' -; csrutil status; mkdir -p "$D" "$J/trial" "$J/builds/298b339-main" "$J/builds/new" "$J/backup" "$HOME/Applications" "${S%/*}" "$HOME/Library/LaunchAgents"
cp -R "$old" "$J/builds/298b339-main/"; cp -R "$new" "$J/builds/new/"; rm -rf "$A"; cp -R "$old" "$A"; rm -f "$S"; /usr/libexec/PlistBuddy -c 'Add :bitrateMbps integer 18' -c 'Add :codec string hevc' -c 'Add :fps integer 60' "$S" > /dev/null
cat > "$D/netstat.sh" <<'END'
o=$(netstat -anp tcp 2>/dev/null) && printf '%s\n' "$o" | grep '^tcp' && exit
lsof -nP -iTCP 2>/dev/null | awk 'NR > 1 {split($9, a, "->"); l = a[1]; sub(/:[^:]*$/, ".", l); p = a[1]; sub(/.*:/, "", p); s = $10; gsub(/[()]/, "", s); print "tcp4 0 0 " l p " " (a[2] ? a[2] : "*.*") " " s}'
END
echo "netstat here: $(netstat -anp tcp 2>&1 | grep -c '^tcp') lines, exit $?; netstat -an: $(netstat -an 2>&1 | wc -l | tr -d ' ') lines; in its place:"; bash "$D/netstat.sh" | grep -E '38400|LISTEN' | head -3
NM=$(whole "$old") O2=$(h "$old/$X") N2=$(h "$new/$X") NW=$(whole "$new"); sed "s/@NM@/$NM/; s/@O2@/$O2/; s/@SET@/$(h "$S")/" "$4" > "$D/pr131.sh"; bash -n "$D/pr131.sh" || exit 1
echo "old ${NM:0:12} service ${O2:0:12}; new ${NW:0:12} service ${N2:0:12}"; [ "$O2" != "$N2" ] || exit 1
launchctl setenv JERISLINK_BIND_IP 127.0.0.1; launchctl setenv JERISLINK_CLIENT_IP 127.0.0.1; rm -f /tmp/jerislink-*; "$A/Contents/MacOS/JerisLinkHost" --register; sleep 15; yes 'the old version runs' 'is $NM $O2'; sed 's/^/    log: /' /tmp/jerislink-host.log | cut -c1-240 | head -8
( D=$D JOB=$JOB; look() { shift; "$@"; }; eval "$(awk '/^starter\(\) \{/ {p = 1} p {print} p && /^}$/ && ++n == 2 {exit}' "$D/pr131.sh")"; starter - ); echo "small program: exit $?"
printf '%s\n' "commit=$c" "tree=1dcb3c87a355ddda6624268dd511aeec240e923b" "app=$J/builds/new/JerisLink.app" "service=$N2" "whole=$NW" "starter=$(h "$D/jl-back")" > "$D/build.txt"
run status; run drill; yes 'the drill works' '[ $r = 0 ] && gone && is $NM $O2'
run install 10; yes 'the job has put the new version in, and it runs' '[ $r = 0 ] && is $NW $N2'; run status; yes 'the timer job is on' '! gone && [ -e "$D/current" ]'
taken() { perl -MFcntl=:flock -e 'open(my $f, ">>", shift) or exit 1; flock($f, LOCK_EX) or exit 1; $| = 1; print "taken\n"; sleep 400' "$1" & t=$!; sleep 1; }      # somebody has this lock
echo "somebody has the lock for three minutes: $(date +%T)"; taken "$J/trial/lock"; sleep 175; run status; yes 'status says that the way back does not work' '[ $r = 1 ]'; cat "$D/beat"; date +%s; run guard 10; yes 'guard refuses' '[ $r = 1 ]'; kill $t; wait $t 2>/dev/null; sleep 65; run status; yes 'a minute after it is on again' '[ $r = 0 ]'
echo 'somebody asks to go back and has to wait for his turn; before it comes, his process stands still'; v1=$(cat "$D/current"); taken "$D/asking"; set -m; bash "$D/pr131.sh" restore > "$J/waits.txt" 2>&1 < /dev/null & w=$!; set +m; sleep 3; kill -STOP -- -$w; kill $t; wait $t 2>/dev/null; ps -o pid=,stat=,command= -p $w
if [ -e "$D/current" ]; then
  n=$(date +%s); sed -i '' "s/^until=.*/until=$((n+100))/" "$D/timer"; echo "nobody says anything any more; the time is over in 100 s: $(date +%T)"; for i in $(seq 60); do sleep 5; [ -e "$D/current" ] || break; done; date +%T; sleep 20
  yes 'the job has taken the new version away and put the old one back, by itself' 'is $NM $O2 && [ ! -e "$D/current" ] && ls "$D"/done-* > /dev/null'; yes 'the settings are those of before' '[ "$(h "$S")" = "$(h "$J"/backup/pr131-*-state/video-settings.plist)" ]'; yes 'nothing is left of the timer job' gone; run status
fi
echo 'one more install has to wait for its turn, and stands still too'; taken "$D/asking"; set -m; bash "$D/pr131.sh" install 60 > "$J/waits2.txt" 2>&1 < /dev/null & w2=$!; set +m; for i in $(seq 100); do lsof -t -- "$D/asking" 2>/dev/null | grep -qx $w2 && break; sleep 0.2; done; kill -STOP -- -$w2; kill $t; wait $t 2>/dev/null; ps -o pid=,stat=,command= -p $w2
run install 10; yes 'the new version once more' '[ $r = 0 ] && is $NW $N2'; cp "$D/timer" "$J/timer1"; kill -CONT -- -$w2; wait $w2; x=$?; sed 's/^/    /' "$J/waits2.txt"; echo "    exit $x"; yes 'the install that waited is refused and touches nothing' '[ $x = 1 ] && cmp "$D/timer" "$J/timer1" && [ -e "$D/in" ] && is $NW $N2'; v2=$(cat "$D/current"); echo "$v1 then $v2"; kill -CONT -- -$w; wait $w; x=$?; sed 's/^/    /' "$J/waits.txt"; echo "    exit $x"; yes 'the request made for the first install is void: the second one stays' '[ $x = 1 ] && [ "$v1" != "$v2" ] && [ "$(cat "$D/current")" = "$v2" ] && is $NW $N2'; run restore; yes 'taken back because somebody asked for it' 'is $NM $O2 && gone && [ ! -e "$D/current" ]'
echo '--- test.log'; cut -c1-260 "$D/test.log"; echo '--- tick.log'; tail -5 "$D/tick.log"; echo '--- out'; cat "$D/out" 2>/dev/null | cut -c1-240; "$A/Contents/MacOS/JerisLinkHost" --unregister > /dev/null; echo "the whole script: $bad failed"; [ $bad = 0 ]
