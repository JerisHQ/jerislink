# TEMPORARY: the steps, sourced by probe.sh. Each line says what was expected and what came.
bad=0; asked() { ask $1; r=$?; exec 8>&-; }      # in the real script whoever asks is a process of its own
yes() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; bad=$((bad+1)); fi; }
runs() { grep -c . "$D/ticks" 2>/dev/null || echo 0; }
show() { launchctl print "$G/$JOB" 2>&1 | grep -E 'state =|runs =|last exit code|run interval|minimum runtime|exit timeout|Could not|program =' | tr -d '\t' | paste -sd';' -; }
sw_vers | paste -sd' ' -; echo "bash $BASH_VERSION, $(id -un), $(launchctl managername)"; csrutil status
mkdir -p "$D" "$HOME/Library/LaunchAgents"; rm -f "$D"/ticks "$D"/steps "$D"/backs
echo '== the small program'; starter -; echo "starter exit $?"; "$D/jl-back"; echo "by hand: exit $?"; rm -f "$D/ticks" "$D/beat"; ls -l "$D"
yes 'launchd does not know the label: 1' 'job; [ $? = 1 ]'; launchctl print "$G/$JOB"; echo "exit $?"
yes 'off before anything' off
echo '== on'; s=$SECONDS; on 2; r=$?; echo "on: exit $r WHY=$WHY after $((SECONDS-s)) s, runs $(runs)"; yes 'on works' '[ $r = 0 ]'; show; yes 'launchd knows it: 0' job; yes 'not off' '! off'
plutil -lint "$PL"; ls -l "$PL"; echo "bootstrap once more: $(launchctl bootstrap "$G" "$PL" 2>&1) exit $?"
echo '== a request, done by the job'; s=$SECONDS; asked rehearse; echo "ask: exit $r after $((SECONDS-s)) s"; cat "$OUT"; yes 'the job did it' '[ $r = 0 ] && grep -q jl-back "$OUT"'
echo '== kicked while it runs'; echo "rehearse x" > "$D/none"; launchctl kickstart "$G/$JOB"; echo "kickstart: exit $?"; launchctl kickstart "$G/$JOB"; echo "again at once: exit $?"
echo '== nobody touches it: launchd wakes it, and it ends itself when the 2 minutes are over'; : > "$D/drill"; count 2; n=$(runs); s=$SECONDS; date '+%T'; within 240 off; r=$?; echo "gone after $((SECONDS-s)) s, $(($(runs)-n)) runs"; tail -n 6 "$D/ticks"; yes 'it ended itself' '[ $r = 0 ]'; yes 'at least two runs by launchd' '[ $(($(runs)-n)) -ge 2 ]'; show; ls "$HOME/Library/LaunchAgents"; cat "$D/drilled"; ps -axo pid,command | grep -E "probe" | grep -v grep
echo '== on again right after, then whoever asked is killed'; s=$SECONDS; on 10; r=$?; echo "on: exit $r $WHY after $((SECONDS-s)) s"; yes 'on right after it was gone' '[ $r = 0 ]'
(ask install) & a=$!; within 60 test -e "$D/current"; sleep 2; kill -9 $a; wait $a 2>/dev/null; echo "asker killed at: $(tail -n 1 "$D/steps")"; within 30 test -e "$D/in"; yes 'the job went on to the end' '[ "$(tail -n 1 "$D/steps")" = "step 8" ]'; within 20 said "$(sed -n 's/ .*//p' "$D/answer")"; echo "answer: $(cat "$D/answer")"; yes 'not off, the way back is on' 'watched'
echo '== a command that hangs keeps the lock, also after the job has ended'; : > "$D/hang"; asked restore; echo "ask: exit $r"; cat "$OUT"; show; sleep 1; yes 'the lock is taken' '! (free)'; ps -axo pid,ppid,pgid,command | grep '[s]leep 40'
n=$(cat "$D/next"); echo "next: $n"; yes 'noted for later' '[ -n "$n" ]'; within 60 eval '(free)'; yes 'free when it is done' '(free)'; within 150 off; yes 'then the job finished by itself and left' off; cat "$D/backs"
echo '== a command that only looks does not take the lock with it'; free; look 2 /bin/sleep 20; echo "look: exit $?"; p=$(pgrep -f '[s]leep 20'); lsof -p "$p" 2>/dev/null | grep -c probe/lock; yes 'the lock is not open in it' '[ -n "$p" ] && ! lsof -p "$p" 2>/dev/null | grep -q probe/lock'; exec 9>&-; yes 'and the lock is free' '(free)'
echo '== taken away from outside'; on 10; yes 'on' '[ $? = 0 ]'; s=$SECONDS; stand_down; r=$?; echo "stand_down: exit $r after $((SECONDS-s)) s"; yes 'nothing is left' '[ $r = 0 ] && off'; stand_down; yes 'once more: still fine' '[ $? = 0 ]'
echo '== a request that is cleared away together with the job'; on 10; (free; exec /bin/sleep 60) & h=$!; sleep 1; (ask restore; echo $? > "$D/asked") & a=$!; within 10 test -e "$D/ask"; s=$SECONDS; stand_down; wait $a; echo "ask: exit $(cat "$D/asked") after $((SECONDS-s)) s"; yes 'whoever asked hears of it soon' '[ "$(cat "$D/asked")" = 125 ] && [ $((SECONDS-s)) -lt 30 ]'; kill $h; rm -f "$D/current" "$D/in"
echo '== a file in LaunchAgents without a job, as after a login'; on 10; launchctl bootout "$G/$JOB"; echo "bootout: exit $?"; sleep 2; n=$(runs); launchctl bootstrap "$G" "$PL"; echo "bootstrap: exit $?"; within 20 eval '[ "$(runs)" -gt '$n' ]'; yes 'it runs at load' '[ "$(runs)" -gt $n ]'; stand_down
echo '== replacing an app from the job is not tried here: this machine is not like the real one'; echo "$bad failed"; [ $bad = 0 ]
