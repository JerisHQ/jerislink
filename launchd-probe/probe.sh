#!/bin/bash
# TEMPORARY: does launchd do what a timer job of ours expects? Nothing of JerisLink is in it.
D=$HOME/probe; L=$D/lock; JOB=org.example.launchd-probe; PL="$HOME/Library/LaunchAgents/$JOB.plist"; G=gui/$(id -u); N=
say() { echo "$*"; echo "$(date '+%F %T') $*" >> "$D/test.log"; }
stop() { say "STOP $*"; exit 1; }
halt() { say "HALT $1"; exit 3; }
take() { sum "$D/jl-back"; }
rehearse() { echo "context: $(launchctl managername) uid=$(id -u) pid=$$ parents: $(p=$$; while [ "$p" -gt 1 ]; do ps -o comm= -p $p | tr '\n' ' '; p=$(ps -o ppid= -p $p | tr -d ' '); done)"; echo "HOME=$HOME PATH=$PATH bash=$BASH_VERSION"; exit 0; }
put() { : > "$D/current"; for i in 1 2 3 4 5 6 7 8; do echo "step $i" >> "$D/steps"; sleep 1; done; secs > "$D/in"; count "$(tv for)"; echo done; exit 0; }
back() { echo "back" >> "$D/backs"; : > "$D/back"; [ ! -e "$D/hang" ] || { rm "$D/hang"; change 3 /bin/sleep 40; }; rm -f "$D/current" "$D/in" "$D/back"; echo 'gone back'; exit 0; }
HOLD() { free; touch "$D/held"; exec /bin/sleep "$1"; }
sum() { local o; o=$(shasum -a 256 "$1" 2>/dev/null) && [ -n "$o" ] && echo "${o%% *}"; }
is() { [ -n "$1" ] && [ "$1" = "$2" ]; }
limit() {
  perl -MPOSIX=:sys_wait_h -e 'my $c = eval { require Time::HiRes; my $i = Time::HiRes::CLOCK_MONOTONIC(); Time::HiRes::clock_gettime($i) > 0 or die; sub { Time::HiRes::clock_gettime($i) } } || sub { time };
    my ($o, $r); open($o, "+>", undef) && open($r, "+>", undef) or exit 126; my $e = $c->() + shift; $SIG{CHLD} = sub {}; my $p = fork; defined $p or exit 126;
    if (!$p) { setpgrp(0, 0); open(STDIN, "<", "/dev/null"); -f STDOUT or open(STDOUT, ">&", $o); -f STDERR or open(STDERR, ">&", $r); if ($ENV{LOOK}) { POSIX::close($_) for 3 .. 63 } exec { $ARGV[0] } @ARGV; exit 127 }
    my $x = 125; while (1) { if (waitpid($p, WNOHANG) == $p) { $x = $? & 127 ? 128 + ($? & 127) : $? >> 8; last } last if $c->() > $e; select(undef, undef, undef, 0.05) }
    for my $w ([$o, \*STDOUT], [$r, \*STDERR]) { my ($f, $t) = @$w; seek($f, 0, 0); while (my $l = <$f>) { print $t $l } } exit $x' "$@"
  local x=$?; [ $x != 125 ] || echo "$(date '+%F %T') ${2##*/} $3 $1 " >> "$D/test.log"; return $x
}
look() { LOOK=1 limit "$@"; }
change() {
  local n=$1 x; shift; echo "$(date '+%F %T') ${1##*/} $2 $3" > "$D/doing"; limit $n "$@"; x=$?; [ $x != 125 ] || halt "${1##*/} ${2##*/}"; rm -f "$D/doing"; return $x
}
within() { local e=$((SECONDS+$1)); shift; while ! "$@"; do [ $SECONDS -lt $e ] || return 1; sleep 1; done; }
free() { [ -d "${L%/*}" ] || mkdir "${L%/*}" 2>/dev/null; exec 9>> "$L" || return 2; perl -MFcntl=:flock -e 'open(my $f, ">&=", 9) or exit 2; exit(flock($f, LOCK_EX | LOCK_NB) ? 0 : 1)'; }
try() { free; FR=$?; [ $FR != 1 ]; }
secs() { local n; n=$(date +%s) && [ -n "$n" ] && echo $((n)); }
tv() { sed -n "s/^$1=\([0-9][0-9]*\)$/\1/p" "$D/timer" 2>/dev/null; }
rem() {
  local n s u; n=$(secs) && s=$(tv set) && u=$(tv until) && [ -n "$s" ] && [ -n "$u" ] && [ $n -ge $((s-5)) ] && [ $n -lt $u ] && [ $((u-n)) -le 3600 ] && echo $((u-n)) || echo 0
}
count() { local n; n=$(secs) && printf '%s\n' "set=$n" "until=$((n+$1*60))" "for=$1" "id=$$$RANDOM$n" > "$D/timer.new" && mv "$D/timer.new" "$D/timer" && [ "$(rem)" -gt 0 ]; }
job() { local o; o=$(look 20 launchctl print "$G/$JOB" 2>&1) && return 0; case $o in *'Could not find service'*) return 1;; esac; return 2; }
off() {
  job; [ $? = 1 ] && [ ! -e "$PL" ] && { pgrep -f -- "$D/(jl-bac[k]|probe\.sh tic[k])" > /dev/null; [ $? = 1 ]; }
}
plist() {
  printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' '<plist version="1.0"><dict>' \
    "<key>Label</key><string>$JOB</string>" "<key>ProgramArguments</key><array><string>$D/jl-back</string></array>" '<key>RunAtLoad</key><true/>' '<key>StartInterval</key><integer>60</integer>' \
    '<key>ThrottleInterval</key><integer>5</integer>' '<key>AbandonProcessGroup</key><true/>' '<key>ProcessType</key><string>Interactive</string>' \
    "<key>StandardOutPath</key><string>$D/tick.log</string>" "<key>StandardErrorPath</key><string>$D/tick.log</string>" '</dict></plist>'
}
right() { [ "$(cat "$PL" 2>/dev/null)" = "$(plist)" ]; }
login() { right || { plist > "$PL.new" && mv "$PL.new" "$PL" && right; } 2>/dev/null; }
mended() { right || { poke; false; }; }
poke() { look 20 launchctl kickstart "$G/$JOB" > /dev/null 2>&1; }
beaten() { set -- "$1" "$2" $(cat "$D/beat" 2>/dev/null); [ $# = 5 ] && [ "$3" = "$1" ] && [ "$5" -gt "$2" ] || { poke; false; }; }
on() {
  WHY=''; count $1 || return 1
  WHY=' jl-back '; is "$(sum "$D/jl-back")" "$(take starter)" || return 1
  WHY=''; login && look 20 plutil -lint "$PL" > /dev/null || return 1
  job; case $? in 1) WHY='launchd '; rm -f "$D/ask"; look 30 launchctl bootstrap "$G" "$PL" > /dev/null 2>&1 || return 1;; 2) WHY='launchd '; return 1;; esac
  WHY='launchd '; within 90 beaten "$(tv id)" "$(tv set)" || return 1; WHY=
}
stand_down() {
  rm -f "$D/timer" "$D/drill" "$D/ask" "$PL"; job; [ $? = 1 ] || look 30 launchctl bootout "$G/$JOB" > /dev/null 2>&1; within 20 off
}
bye() {
  [ ! -e "$D/ask" ] || return 0; rm -f "$D/timer" "$D/drill" "$PL"; look 30 launchctl bootout "$G/$JOB" > /dev/null 2>&1; exit 0
}
watched() { [ -e "$D/current" ] || return 0; WHY=''; [ "$(rem)" -gt 0 ] && going; }
going() {
  WHY=''; within 10 mended || return 1; [ -z "$IN" ] || return 0
  WHY='launchd '; job || return 1
  WHY=''; set -- $(cat "$D/beat" 2>/dev/null); [ $# = 3 ] && [ "$1" = "$(tv id)" ] && [ $(($(secs)-$2)) -le 150 ] || return 1
  WHY=''; [ $(($(secs)-$3)) -le 150 ] || return 1; WHY=
}
turn() { exec 8>> "$D/asking" || return 2; perl -MFcntl=:flock -e 'open(my $f, ">&=", 8) or exit 2; exit(flock($f, LOCK_EX | LOCK_NB) ? 0 : 1)'; }
took() { [ ! -e "$D/ask" ] || { poke; [ ! -e "$D/ask" ]; }; }
said() { [ "$(sed -n 's/ .*//p' "$D/answer" 2>/dev/null)" = "$1" ]; }
ask() {
  local i=$$-$(secs); rm -f "$D"/out.*; OUT=$D/out.$i; echo "$1 $i" > "$D/ask.new" && mv "$D/ask.new" "$D/ask" || return 125
  within 90 took || ! rm "$D/ask" 2>/dev/null || return 125
  within 1500 said "$i" || return 126; set -- $(cat "$D/answer"); return $3
}
due() {
  local n t; if [ -e "$D/ask" ]; then sed 's/ .*//' "$D/ask"; return; fi
  if [ -e "$D/current" ]; then
    t=$(sed -n 's/^[0-9]* \([0-9]*\)$/\1/p' "$D/next" 2>/dev/null); n=$(secs); if [ -n "$t" ] && [ "$n" -lt "$t" ] && [ $((t-n)) -le 960 ]; then echo wait; return; fi
    if [ ! -e "$D/in" ] || [ -e "$D/back" ] || [ "$(rem)" = 0 ]; then echo restore; else echo wait; fi
  elif [ "$(rem)" -gt 0 ]; then echo wait; elif [ -e "$D/drill" ]; then echo drilled; else echo bye; fi
}
later() { local c; c=$(sed 's/ .*//' "$D/next" 2>/dev/null); c=$((${c:-0}+1)); [ $c -le 5 ] || c=5; echo "$c $(($(secs)+(30<<c)))" > "$D/next"; }
beat() { local h; h=$(secs); [ $FR = 0 ] || h=$(sed -n 's/^[0-9]* [0-9]* \([0-9]*\)$/\1/p' "$D/beat" 2>/dev/null); echo "$(tv id) $(secs) ${h:-0}" > "$D/beat.new" && mv "$D/beat.new" "$D/beat"; }
tick() {
  local n v i x w o u; IN=1; trap '' INT TERM; n=$(secs)
  while :; do
    try; beat; [ $FR = 0 ] || exit $((FR-1))
    rm -f "$D/taken"; [ ! -e "$D/current" ] || login
    v=$(due); i=self-$n w= u=1; case $v in wait) exit 0;; drilled) echo "$n" > "$D/drilled"; bye;; bye) bye;; esac
    if [ -e "$D/ask" ]; then mv "$D/ask" "$D/taken" && read -r v i < "$D/taken" || exit 0
    elif [ -e "$D/back" ]; then w=''; elif [ -e "$D/in" ]; then w=''; else w=''; fi
    [ -z "$w" ] || echo "$(date '+%F %T') ${w}" >> "$D/test.log"
    o=$D/out; [ -n "$w" ] || o=$D/out.$i
    (case $v in rehearse) rehearse;; install) put;; restore) back;; *) stop "${v}";; esac) > "$o" 2>&1 < /dev/null; x=$?
    [ -e "$D/current" ] && { [ "$v" = restore ] || [ ! -e "$D/in" ] || [ -e "$D/back" ]; } || u=
    if [ -n "$u" ]; then later; else rm -f "$D/next"; fi
    [ -e "$D/current" ] || [ "$v" = rehearse ] || rm -f "$D/timer"
    beat; rm -f "$D/taken"; echo "$i $v $x" > "$D/answer.new" && mv "$D/answer.new" "$D/answer"
    [ -z "$u" ] || exit 0
  done
}
starter() {
  local o; cat > "$D/jl-back.c" <<'END'
#include <errno.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
int main(void) {
    char *a[] = {"/bin/bash", SCRIPT, "tick", 0};
    pid_t p; int s;
    if (posix_spawn(&p, a[0], 0, 0, a, environ)) return 126;
    while (waitpid(p, &s, 0) < 0) if (errno != EINTR) return 126;
    return WIFEXITED(s) ? WEXITSTATUS(s) : 128 + WTERMSIG(s);
}
END
  look 120 cc -O2 -Wall -Werror "-DSCRIPT=\"$D/probe.sh\"" -o "$D/jl-back" "$D/jl-back.c" && look 120 codesign --force --options runtime --timestamp=none --identifier "$JOB" --sign "$1" "$D/jl-back" 2>/dev/null &&
    look 60 codesign --verify --strict "$D/jl-back" 2>/dev/null && o=$(look 60 codesign -dvv "$D/jl-back" 2>&1) && printf '%s\n' "$o" | grep -q '^Identifier='
}
LK= IN= OUT=
case $1 in tick) echo "tick $(date '+%T')" >> "$D/ticks"; tick;; *) . "$(dirname "$0")/steps.sh";; esac
