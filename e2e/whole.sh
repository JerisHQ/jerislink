#!/bin/bash
D=/Users/runner/lab/pr131; P=/Users/runner/Applications/JerisLink.app; OLDB=/Users/runner/lab/builds/298b339-main/JerisLink.app
L=/Users/runner/lab/trial/lock
S="${HOME:-/Users/runner}/Library/Application Support/JerisLink/video-settings.plist"; HL=/tmp/jerislink-host.log; HE=/tmp/jerislink-host.err; CL=/tmp/jerislink-control-service.log
JOB=org.jeris.jerislink.pr131-back; PL="${HOME:-/Users/runner}/Library/LaunchAgents/$JOB.plist"; G=gui/$(id -u)
HUB=https://github.com/JerisHQ/jerislink; M=Contents/MacOS/JerisLinkHost; X='Contents/Library/Helpers/JerisLink Service.app/Contents/MacOS/JerisLinkHost'
TREE=1dcb3c87a355ddda6624268dd511aeec240e923b
O2=@O2@; NM=@NM@
V040=none; SET=@SET@
NL='
'
trap '' HUP PIPE
say() { echo "$*"; [ ! -d "$D" ] || echo "$(date '+%F %T') $*" >> "$D/test.log"; }
stop() { say "STOP $*"; exit 1; }
sum() { local o; o=$(shasum -a 256 "$1" 2>/dev/null) && [ -n "$o" ] && echo "${o%% *}"; }
good() { is "$(sum "$1/$X")" "$2" && look 60 codesign --verify --strict --deep "$1" 2>/dev/null; }
whole() {
  local o; [ -d "$1" ] && o=$(set -o pipefail; cd "${1%/*}" && find "${1##*/}" -type f | LC_ALL=C sort | while IFS= read -r f; do shasum -a 256 "$f" || exit 1; done | shasum -a 256) && echo "${o%% *}"
}
is() { [ -n "$1" ] && [ "$1" = "$2" ]; }
isold() { [ "$(whole "$1")" = $NM ] && good "$1" $O2; }
pids() { pgrep -f -- "JerisLinkHos[t] --service $1"; }
exe() { local o; o=$(look 20 lsof -a -p "$1" -d txt -Fn 2>/dev/null) && printf '%s\n' "$o" | sed -n 's/^n//p' | head -n 1; }
runs() {
  local s; for s in video control; do set -- "$1" $(pids $s); [ $# = 2 ] && is "$(sum "$(exe "$2")")" "$1" || return 1; done
}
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
halt() {
  say "NOTE $1 $(now)$(retry)10   "; exit 3
}
host() { change 60 "$P/$M" "$1"; }
within() { local e=$((SECONDS+$1)); shift; while ! "$@"; do [ $SECONDS -lt $e ] || return 1; sleep 1; done; }
quiet() { pids '' > /dev/null; [ $? = 1 ]; }
three() {
  look 60 "$P/$M" --status > "$D/status.txt" && [ "$(grep -cE '^org\.jeris\.jerislink\.agent\.(video|control|input-helper): (enabled|notRegistered|requiresApproval|notFound)$' "$D/status.txt")" = 3 ] || return 2
  [ "$(grep -c ': enabled$' "$D/status.txt")" = 3 ]
}
began() { local o; o=$(grep "$1" "$2" 2>/dev/null) && printf '%s\n' "$o" | tail -n 1; }
hears() {
  local c l b o; c=$(pids control) || return 1; l=$(began 'control-service: starting control ' "$CL") || l=$(began 'video-service: starting video ' "$HL") || return 1
  b=$(printf '%s\n' "$l" | sed -n 's/.* bind=\([0-9][0-9.]*\) .*/\1/p') || return 1; case $b in ''|127.*|0.*) return 1;; esac
  o=$(look 20 lsof -nP -a -p "$c" -iTCP:38400 -sTCP:LISTEN -Fn 2>/dev/null) && printf '%s\n' "$o" | grep -qxF "n$b:38400"
}
up() { runs "$1" && hears; }
top() { printf '%s\n' "$1" | sed -n "s/^[[:space:]]$2 = //p" | head -n 1; }
jobs() {
  local s o c a b x=; for s in video control input-helper; do
    [ -n "$x" ] || { o=$(look 20 launchctl print "gui/$(id -u)/org.jeris.jerislink.agent.$s" 2>&1); c=$?; [ $c != 125 ] || x=1; }
    a='?' b=; if [ -z "$x" ] && [ $c = 0 ]; then a=$(top "$o" state | tr ' ' -) b=$(top "$o" pid); case $a,$b in ,*|running,) a='?';; esac; elif [ -z "$x" ]; then case $o in *'Could not find service'*) a=missing;; esac; fi
    printf '%s:%s:%s ' $s "$a" "$b"
  done
}
stopped() { local w; for w in $JOBS; do case $w in *:running:[0-9]*) ;; *) echo "${w%%:*}";; esac; done; }
lack() { case $JOBS in *'?'*) echo 'launchd  service ';; *) echo "service $(stopped | paste -sd' ' -)";; esac; }
alive() { JOBS=$(jobs); case $JOBS in ''|*'?'*) return 2;; esac; [ -z "$(stopped)" ]; }
there() { local r; three; r=$?; [ $r != 2 ] || return 2; alive; case $? in 0) return $r;; 1) return 1;; esac; return 2; }
viewers() {
  local o; o=$(look 20 /bin/bash "$D/netstat.sh") || { echo '?'; return; }
  printf '%s\n' "$o" | awk '$1 ~ /^tcp/ {t++} $6 == "ESTABLISHED" && $4 ~ /[.]38400$/ {e++} END {print (t > 0) ? e + 0 : "?"}'
}
alone() { [ "$(viewers)" = 0 ] && sleep 1 && [ "$(viewers)" = 0 ]; }
window() {
  local o; o=$(ps -axww -o command=) || return 0
  [ "$(printf '%s\n' "$o" | awk '/JerisLinkHost( |$)/ {if (/ --service /) s++; else w++} END {print (w || !s) ? "yes" : "none"}')" != none ]
}
closed() { ! window || stop "  JerisLink  host"; }
awake() { nohup /usr/bin/caffeinate -u -d -t 300 > /dev/null 2>&1 < /dev/null 8>&- 9>&- & }
free() { [ -d "${L%/*}" ] || mkdir "${L%/*}" 2>/dev/null; exec 9>> "$L" || return 2; perl -MFcntl=:flock -e 'open(my $f, ">&=", 9) or exit 2; exit(flock($f, LOCK_EX | LOCK_NB) ? 0 : 1)'; }
try() { free; FR=$?; [ $FR != 1 ]; }
lock() {
  within 5 try
  case $FR in 0) ;; 1) stop " trial  1 10   $([ ! -e "$D/current" ] || timer)";; *) stop "WAY_BACK_BROKEN  ";; esac
}
movable() { local d=${1%/*}; [ ! -e "$d/try.app" ] && mv "$1" "$d/try.app" 2>/dev/null || return 1; within 5 mv "$d/try.app" "$1" || return 2; }
heal() { [ -e "$1/JerisLink.app" ] || ! good "$1/try.app" "$2" || mv "$1/try.app" "$1/JerisLink.app"; }
HELP='   0  '; REOPEN='   JerisLink '

take() { local v; v=$(sed -n "s/^$1=//p" "$D/build.txt" 2>/dev/null) && [ -n "$v" ] && echo "$v"; }
N=$(take app) || N=none; N2=$(take service) || N2=none; NC=$(take commit) || NC=none
now() {
  local v; if runs $N2; then v=" #131${NC:0:7}"; elif runs $O2; then v=' 298b339 '; else echo "JerisLink ${HELP}"; return; fi
  if hears && alive; then echo "${v}JerisLink "; elif hears; then echo "${v}$(lack)"; else echo "${v}${HELP}"; fi
}

val() { printf '%s\n' "$1" | sed -n 's/^ *"'"$2"'" => "\{0,1\}\([^"]*\)"\{0,1\}$/\1/p'; }
rest() { local r; r=$(plutil -p "$S") && [ -n "$r" ] && printf '%s\n' "$r" | grep -v '"captureAutoRecovery"'; }
want() {
  local r; r=$(plutil -p "$S") && [ -n "$r" ] || { echo '?'; return; }
  case $r in *'"captureAutoRecovery"'*) case $(val "$r" captureAutoRecovery) in true|1) echo on;; false|0) echo off;; *) echo '?';; esac;; *) echo off;; esac
}
using() {
  local l; l=$(began ' video-service: starting video ' "$HL") || { echo '?'; return; }
  case $l in *' captureAutoRecovery=on') echo on;; *captureAutoRecovery*) echo '?';; *) echo off;; esac
}
word() { case $1 in on) echo ;; off) echo ;; *) echo ;; esac; }
serves() {
  local r l; r=$(rest) && l=$(began ' video-service: starting video ' "$HL") && case $l in *maxEncodePixels*) false;; *" codec=$(val "$r" codec) bitrate=$(val "$r" bitrateMbps) Mbps fps=$(val "$r" fps) "*) ;; *) false;; esac
}
adopted() {
  local f p r l; r=$(rest) && p=$(pids video) || return 1
  l=$(val "$r" maxEncodePixels); l="^v1 8294400 ${l:--} $(val "$r" codec) $(val "$r" bitrateMbps) [0-9]+ launchd\$"
  for f in "$S".adopted-*; do [ -f "$f" ] && [ "$f" -nt "$S" ] && [ "$(look 20 lsof -t -- "$f" 2>/dev/null)" = "$p" ] && [[ "$(cat "$f")" =~ $l ]] && return 0; done; return 1
}

sect() { LC_ALL=C awk '/ video-service: starting video / {n = 0; on = 1} on {a[++n] = $0} END {if (!on) exit 1; for (i = 1; i <= n; i++) print a[i]}' "$HL" 2>/dev/null; }
mark() { sleep 1; T0=$(date -u +%Y-%m-%dT%H:%M:%SZ) && [ -n "$T0" ]; }
ready() {
  local s; t=$(sect) || return 1; s=${t%% *}; [[ ! $s < $T0 ]] || return 1; case $t in *session.link_client=connected*) case $t in *video.viewer_wait*) serves; return;; esac;; esac; return 1
}
clean() { local e; e=$(printf '%s\n' "$t" | grep -vE '^(\[frame |audio: )') || return 1; printf '%s\n' "$e" | grep -qE 'could not announce|not used for|error|denied|refused'; [ $? = 1 ]; }
kick() { change 60 launchctl kickstart -k "gui/$(id -u)/org.jeris.jerislink.agent.video"; }
lines() { local n; n=$(wc -l < "$1") && [ -n "$n" ] && echo $((n)); }
print() {
  local i h; i=$(ls -i "$1" 2>/dev/null) && set -- "$1" "$2" $3 $i && [ -n "$4" ] || return 1; [ $3 != 0 ] || { echo "$4:none"; return; }
  h=$(set -o pipefail; head -n $3 "$2" 2>/dev/null | shasum -a 256) && [ "${h%% *}" != e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 ] && echo "$4:${h%% *}"
}
copy() {
  [ -n "$LK" ] || { LK=$(mktemp -d "$D/look.XXXXXX") && trap 'rm -rf "$LK"' EXIT; } || return 1
  cp "$HL" "$LK/log" && cp "$HE" "$LK/err" && LL=$(lines "$LK/log") && [ $LL -gt 0 ] && EL=$(lines "$LK/err") && LP=$(print "$HL" "$LK/log" $LL) && EP=$(print "$HE" "$LK/err" $EL)
}
exp() { local v; v=$(sed -n "s/^$1=//p" "$D/expect" 2>/dev/null) && [ -n "$v" ] && printf '%s\n' "$v"; }
note() {
  local n; n=$(printf '%s\n' "service=$1" "switch=$2" "set=$3" "h0=$H0" "e0=$E0" "last=$LAST" "anew=$ANEW" "ll=$LL" "lp=$LP" "el=$EL" "ep=$EP" "starts=$ST" "joins=$J" "leaves=$LV" "jobs=$JOBS") &&
    printf '%s\n' "$n" > "$D/expect.new" && mv "$D/expect.new" "$D/expect" && [ "$(cat "$D/expect")" = "$n" ] &&
    echo "$(date '+%F %T') service ${JOBS} ${3:0:8}host log ${LL} host.err ${EL}  ${ST}  ${J} ${LV}" >> "$D/test.log"
}
zero() { H0=$LL E0=$EL ST=0 J=0 LV=0 PI=0 JOBS=- LAST= ANEW=; }
aside() { [ ! -e "$D/faults" ] || mv "$D/faults" "$D/faults-$RUN-$$"; }
scan() {
  local e x
  e=$(printf '%s\n' "$HN" | LC_ALL=C awk '(/ video-service: capture\./ && !/ video-service: capture\.new_frame_(captured|sent) /) || / video-service: sharing\./ || /^Fatal|encode_errors=[1-9]|^log emptied at/') &&
    x=$(printf '%s\n' "$ER" | LC_ALL=C awk '/Fatal|^Error: |encode failed|ScreenCaptureKit stopped|config\.refused|^log emptied at/') || return 1
  x=$x${e:+${x:+$NL}$e}
  x=$({ printf '%s\n' "$FA"; printf '\001\n'; printf '%s\n' "$x"; } | LC_ALL=C awk '$0 == "\001" {b = 1; next} $0 == "" {next} !b {n[$0]++; next} n[$0] > 0 {n[$0]--; next} {print}') || return 1
  [ -n "$x" ] || return 0; FA=$FA${FA:+$NL}$x; WHY=''; printf '%s\n' "$x" >> "$D/faults"
}
facts() {
  local a b c d x y; FA= GONE=; WHY=''; [ ! -e "$D/faults" ] || { FA=$(cat "$D/faults") && [ -n "$FA" ]; } || return 1
  WHY=''; H0=$(exp h0) && E0=$(exp e0) && a=$(exp ll) && b=$(exp lp) && c=$(exp el) && d=$(exp ep) && NJ=$(exp joins) && NLV=$(exp leaves) || return 1; LAST=$(exp last) ANEW=$(exp anew)
  WHY='host log  host.err  '
  copy && x=$(print "$HL" "$LK/log" $a) && y=$(print "$HE" "$LK/err" $c) && [ "$y" = "$d" ] || return 1
  if [ "$x" != "$b" ]; then
    set -- $(ls -i "$HL" 2>/dev/null); [ "$1" != "${b%%:*}" ] || case $(head -n 1 "$LK/log") in 'log emptied at '[0-9]*' bytes (cap 10485760)') GONE=1; WHY='host log  guard <>';; esac; return 1
  fi
  HN=$(tail -n +$((H0+1)) "$LK/log") && ER=$(tail -n +$((E0+1)) "$LK/err") || return 1
  a=$(printf '%s\n' "$HN" | LC_ALL=C awk '/^video\.viewer_active / {j++; w = 1} /^video\.viewer_idle / {if (l < j) l++; w = 0} /^Picture area: 3840x2160 at 0,0 in 3840x2160$/ && w {p++; w = 0} / video-service: starting video / {s++} END {print j + 0, l + 0, p + 0, s + 0}') &&
    set -- $a && [ $# = 4 ] || return 1; J=$1 LV=$2 PI=$3 ST=$4
  WHY='log '; scan || return 1; WHY=
}
sound() {
  WHY=''; SW=$(exp switch) && SV=$(exp service) && SH=$(exp set) || return 1
  WHY=''; up "$SV" || return 1; alive || { WHY=$(lack); return 1; }
  WHY=''; [ "$(want)" = "$SW" ] && is "$(sum "$S")" "$SH" || return 1
  looked
}
looked() {
  facts || { [ -z "$FA" ] || WHY="${WHY}$(printf '%s\n' "$FA" | head -n 1)"; return 1; }
  [ -z "$FA" ] || { WHY="$([ "$SV" = $O2 ] && echo  || echo ) $(printf '%s\n' "$FA" | grep -c .) $(printf '%s\n' "$FA" | head -n 1)"; return 3; }
  [ "$JOBS" = "$(exp jobs)" ] && [ "$ST" = "$(exp starts)" ] || { WHY="service  $(exp jobs) ${JOBS} ${ST}  $(exp starts) "; return 1; }
  WHY=''; [ -n "$ANEW" ] || { [ "$(using)" = "$SW" ] && serves; } || return 1; WHY=
}
more() { facts && [ $J != "$NJ" ]; }
final() {
  local r v; sound; r=$?; [ $r = 0 ] || return $r
  v=$(viewers); looked || return $?
  [ $J = "$NJ" ] && [ $LV = "$NLV" ] && [ $LV = $J ] && [ "$v" = 0 ] && return 0
  [ $J != "$NJ" ] || { within 30 more; looked || return $?; }; note "$SV" "$SW" "$SH" || rm -f "$D/expect"; return 2
}
EARLY='   JerisLink  bot  idle  OK'
events() { printf '%s\n' "$HN" | LC_ALL=C grep -E '^video\.viewer_(idle|wait|active) | video-service: starting video ' | tail -n 2; }
empty() { [ "$(viewers)" = 0 ] && facts && E=$(events) && [ $J = $LV ] && [ "$(printf '%s\n' "$E" | tail -n 1)" = 'video.viewer_wait capture=off' ]; }
left() { empty && case $E in 'video.viewer_idle '*'capture=stopped'*) ;; *) false;; esac; }
counts() { echo "service  ${ST}  ${J}  ${PI}  ${LV} host.err  $(printf '%s\n' "$ER" | grep -c .) "; }
idle() {
  local x; fresh || stop "$WB"; sound || stop "${WHY}"
  [ $J = "$NJ" ] || stop " ${J} ${NJ} joined$(counts)"
  case $(events) in *' video-service: starting video '*|'') [ $J != $LV ] || stop 'service  video.viewer_idle';; esac
  within 40 left; x=$?; sound || stop "${WHY}"
  if [ $x != 0 ]; then
    case $(viewers) in 0) stop " host $(events | tail -n 1) 20 ";; '?') stop '';; *) stop '   JerisLink  20 ';; esac
  fi
  x=$(viewers); looked || stop "${WHY}"
  [ $J = "$NJ" ] && [ $LV = $J ] && [ $PI = $J ] || stop "$(counts) ${NJ} "
  [ "$x" = 0 ] || stop ""
  note "$SV" "$SW" "$SH" || stop ""
  printf '%s\n' "$E"; say "OK host $(counts) $((J+1)) ${LV}$WB"; exit 0
}
came() { facts && [ $J = $((NJ+1)) ] && [ $PI = $J ]; }
joined() {
  fresh || stop "$WB"; sound || stop "${WHY}"; within 30 came
  case $(viewers) in 0|'?') stop "$(counts)";; esac
  sound || stop "${WHY}"
  [ $J = $((NJ+1)) ] && [ $PI = $J ] && [ $LV = "$NLV" ] || stop " $((NJ+1)) ${NLV} 3840x2160$(counts)"
  LAST="$J/$LV/$PI"; note "$SV" "$SW" "$SH" || stop ""; say "OK  ${J} host service $(counts)$WB"; exit 0
}

secs() { local n; n=$(date +%s) && [ -n "$n" ] && echo $((n)); }
tv() { sed -n "s/^$1=\([0-9][0-9]*\)$/\1/p" "$D/timer" 2>/dev/null; }
rem() {
  local n s u; n=$(secs) && s=$(tv set) && u=$(tv until) && [ -n "$s" ] && [ -n "$u" ] && [ $n -ge $((s-5)) ] && [ $n -lt $u ] && [ $((u-n)) -le 3600 ] && echo $((u-n)) || echo 0
}
count() { local n; n=$(secs) && printf '%s\n' "set=$n" "until=$((n+$1*60))" "for=$1" "id=$$$RANDOM$n" > "$D/timer.new" && mv "$D/timer.new" "$D/timer" && [ "$(rem)" -gt 0 ]; }
minutes() { case $1 in [1-9][0-9]) [ $1 -le 60 ] && return;; esac; stop " 10  60"; }
job() { local o; o=$(look 20 launchctl print "$G/$JOB" 2>&1) && return 0; case $o in *'Could not find service'*) return 1;; esac; return 2; }
off() {
  job; [ $? = 1 ] && [ ! -e "$PL" ] && { pgrep -f -- "$D/(jl-bac[k]|pr131\.sh tic[k])" > /dev/null; [ $? = 1 ]; }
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
retry() { going && { WHY='launchd '; job; } && echo '9 ' || echo "${WHY} restore9 "; }
NO='launchd '
broken() { echo "WAY_BACK_BROKEN${WHY} restore9  298b339"; }
timer() {
  local n; if [ -e "$D/current" ]; then
    n=$(rem); if [ -e "$D/back" ] && going; then echo ''; elif [ ! -e "$D/back" ] && watched; then echo "WAY_BACK_ON $((n/60))  $((n%60)) "; else broken; fi
  elif off; then echo "$NO"; else echo ''; fi
}
fresh() {
  local r; [ -e "$D/current" ] || { WB=$(timer); return 0; }
  within 90 beaten "$(tv id)" "${1:-$(($(secs)-120))}"; r=$?; WB=$(timer)
  case $r,$WB in 0,WAY_BACK_ON*) return 0;; *,WAY_BACK_ON*) WHY=' 90 '; WB=$(broken);; esac; return 1
}
turn() { exec 8>> "$D/asking" || return 2; perl -MFcntl=:flock -e 'open(my $f, ">&=", 8) or exit 2; exit(flock($f, LOCK_EX | LOCK_NB) ? 0 : 1)'; }
took() { [ ! -e "$D/ask" ] || { poke; [ ! -e "$D/ask" ]; }; }
said() { [ "$(sed -n 's/ .*//p' "$D/answer" 2>/dev/null)" = "$1" ]; }
both() {
  lock; turn && [ ! -e "$D/ask" ] && [ ! -e "$D/taken" ] && { [ ! -e "$D/current" ] || { [ -e "$D/in" ] && [ ! -e "$D/back" ]; }; } || stop "$(timer)"
}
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
able() {
  local r; WHY=''; heal "${N%/*}" $N2; good "$N" $N2 || return 1
  WHY="macOS  app ${N%/*}/try.app "; movable "$N" || return 1
  WHY=' 298b339'; rm -rf "$D/rehearsal"; mkdir "$D/rehearsal" && look 120 ditto "$OLDB" "$D/rehearsal/JerisLink.app" && isold "$D/rehearsal/JerisLink.app"; r=$?; rm -rf "$D/rehearsal"; [ $r = 0 ] || return 1
  WHY=''; [ -f "$S" ] && { : >> "$S"; } 2>/dev/null || return 1
  WHY=' JerisLink '; there; [ $? != 2 ] && [ "$(viewers)" != '?' ] || return 1; WHY=
}
rehearse() { able || stop "${WHY}JerisLink "; say 'OK  build 298b339 serviceJerisLink '; exit 0; }
drill() {
  local x; [ ! -e "$D/current" ] || stop "$(timer)"; within 5 turn || stop "$(timer)"; off || stop "$(timer)"
  rm -f "$D/drilled" "$D/ask"; : > "$D/drill"; on 2 || { x=$WHY; stand_down; stop "${x}$(timer)JerisLink "; }
  ask rehearse; x=$?; case $x in 125|126) stand_down; stop "$(timer)JerisLink ";; esac
  cat "$OUT"; [ $x = 0 ] || { stand_down || timer; exit 1; }
  echo ' launchd  2 '
  within 240 off; [ -s "$D/drilled" ] && off || { stand_down; stop "$(timer)JerisLink "; }
  say 'OK launchd  build 298b339JerisLink  app'; exit 0
}
renew() {
  [ -n "$GONE" ] && [ -z "$FA" ] && [ "$JOBS" = "$(exp jobs)" ] && HN=$(tail -n +2 "$LK/log") && ER=$(tail -n +$((E0+1)) "$LK/err") && scan || return 1
  [ -z "$FA" ] || { WHY="host log $(printf '%s\n' "$FA" | head -n 1)"; return 1; }; set -- "$JOBS"; zero; JOBS=$1 ANEW=1
}
guard() {
  local r=; minutes "$1"; [ -e "$D/current" ] || stop "$(now)"
  login; watched || stop "$(broken)"; sound || { renew && r=1; } || stop "${WHY}$(timer)"
  note "$SV" "$SW" "$SH" || stop "$(timer)"
  WHY=''; count $1 && exec 9>&- && fresh "$(tv set)" || { say "NOTE ${WB:-$(broken)}"; exit 2; }
  say "OK  $1  guard  stay  298b339${r:+host log joined }$WB"; exit 0
}
stay() {
  if [ -e "$D/current" ]; then
    sound || stop "${WHY}$(timer)"
    [ "$J/$LV/$PI" = "$LAST" ] || stop "// $J/$LV/$PI joined${LAST:-}joined $(timer)"
    case $(viewers) in 0|'?') stop "joined $(timer)";; esac
    mv "$D/current" "$D/kept" || stop " ${D}/kept$(timer)"
    rm -f "$D/in" "$D/next"
  elif [ ! -e "$D/kept" ]; then stop "$(now)"; fi
  stand_down && { say "OK ${NO} /Users/runner/lab/backup/$(cat "$D/kept")9  298b339"; exit 0; }
  say "NOTE  1  stay"; exit 2
}
unstop() {
  local f; for f in "$S".stopped-*; do [ -e "$f" ] || continue; mv "$f" "$K-state/$(basename "$f")-$(date +%H%M%S)-$$" && say ''; done; ! ls "$S".stopped-* > /dev/null 2>&1
}

src() { local a; for a in "$K/JerisLink.app" "$K/copy/JerisLink.app" "$OLDB" /Users/runner/lab/backup/*/JerisLink.app /Users/runner/lab/backup/*/copy/JerisLink.app; do isold "$a" && { echo "$a"; return 0; }; done; return 1; }
set0() { local a; for a in "$K-state/video-settings.plist" "$K/copy/video-settings.plist" /Users/runner/lab/backup/*-state/video-settings.plist; do is "$(sum "$a")" $SET && { echo "$a"; return 0; }; done; return 1; }
miss() { case $MISS in *"$1"*) ;; *) MISS=$MISS${MISS:+}$1;; esac; }
helper() { set -- $(printf '%s\n' $JOBS | sed -n 's/^input-helper:running://p'); [ $# = 1 ] && is "$(exe "$1")" "$P/Contents/Helpers/JerisLink Input Helper.app/Contents/MacOS/JerisLinkInputHelper"; }
again() {
  local n r; for n in 0 1 2 3; do
    there; r=$?; if [ $r = 0 ]; then within 30 up $O2 && return 0; WHY=' service  298b339'; return 1; fi
    [ $n != 0 ] && [ $r = 2 ] && { WHY=' service '; return 1; }
    [ $n != 3 ] || break; [ $n = 0 ] || grep -q requiresApproval "$D/status.txt" || { host --unregister; within 15 quiet; }
    sleep 3; host --register; within 30 there
  done; WHY='298b339  service '; return 1
}
undo() {
  local a r; awake; WHY=' 298b339'
  if ! isold "$P"; then
    a=$(src) || return 1
    if good "$P" $N2; then host --unregister || return 1; elif [ -x "$P/$M" ]; then host --unregister; fi
    within 15 quiet || return 1
    [ ! -e "$P" ] || mv "$P" "$K/taken-out-$(date +%H%M%S)-$$.app" || return 1
    change 120 ditto "$a" "$P" && isold "$P" || return 1
  fi
  unstop || miss '298b339 '
  WHY=''; is "$(sum "$S")" "$SE" || { [ "$SE" = $SET ] && a=$(set0) && cp "$a" "$S" && is "$(sum "$S")" $SET; } || return 1
  mark && again || return 1; WHY='video service '; within 20 ready || { kick && within 20 ready; } || return 1
  alive || return 1; facts; r=$?; [ -z "$GONE" ] || echo "$WHY" > "$D/gap-$RUN"
  [ ! -e "$D/gap-$RUN" ] || { is "$(sum "$S")" "$SE" || return 1; rm -f "$D/expect"; copy || case $LK in "$D"/look.?*) rm -f "$LK/log";; esac; return 4; }
  [ $r = 0 ] || return 1; WHY=''; J=$JB; note $O2 off "$SE" || return 1
  final; r=$?; [ $r != 3 ] || { [ "$JOBS" = "$(exp jobs)" ] && [ "$(using)" = "$SW" ] && serves; } || r=1; return $r
}
unmoved() { local l; isold "$P" || return 1; l=$(ls "$K" 2>/dev/null) || { say "NOTE  ${K} app $(now)  "; exit 3; }; case $l in *.app*) return 1;; esac; }
keep() {
  local f x= s c; s=$(exp service); EV=$K-state/evidence-$(date +%Y%m%d-%H%M%S)-$$; JB=0
  if facts; then c=1; say "$(counts) $(printf '%s\n' "$FA" | grep -c .) "; [ "$s" != $O2 ] || JB=$J
  else say "${WHY}"; s="$s?"; copy && c=1 && HN=$(cat "$LK/log") && ER=$(cat "$LK/err") && scan || say 'log '; say " log  $(printf '%s\n' "$FA" | grep -c .) "; fi
  if mkdir "$EV" 2>/dev/null; then
    cp "$LK/log" "$EV/jerislink-host.log" 2>/dev/null || x="$x jerislink-host.log"; cp "$LK/err" "$EV/jerislink-host.err" 2>/dev/null || x="$x jerislink-host.err"
    for f in "$CL" "$S" "$D/expect" "$D/faults" "$D/test.log"; do [ "$f" = "$D/faults" ] && [ ! -e "$f" ] || cp "$f" "$EV/" 2>/dev/null || x="$x ${f##*/}"; done
    if [ -z "$x" ]; then say " ${EV}"; else say "${x# } ${EV}"; fi
  else say " ${EV}"; EV=; fi
  [ -n "$c" ] && [ "$s" != "$O2?" ] || echo "${WHY}" > "$D/gap-$RUN" || say ''
  [ "$s" = $O2 ] || { case $s in $O2*) ;; *) aside;; esac; [ -n "$c" ] && zero && note $O2 off "$SE"; } || say ''
}
finish() {
  local h=
  if [ $2 != 1 ]; then
    { [ -n "$EV" ] && cp "$LK/log" "$EV/after-host.log" && cp "$LK/err" "$EV/after-host.err" && { [ ! -e "$D/faults" ] || cp "$D/faults" "$EV/after-faults"; }; } 2>/dev/null || say ' log '
    mv "$D/current" "$D/done-$RUN" && { rm -f "$D/in" "$D/back" "$D/next"; return 0; }; WHY=''
  elif good "$P" $N2; then
    there; [ $? != 1 ] || { sleep 3; host --register; }; within 20 up $N2 && { say "NOTE ${1}$(now)${REOPEN}  $(retry)"; exit 3; }
  fi
  ! grep -q requiresApproval "$D/status.txt" 2>/dev/null || h='macOS  System Settings > General > Login Items & Extensions  JerisLink'
  say "NOTE ${1}${WHY}$(now)${h}$(retry)"; exit 3
}
stage() { local f; for f in current kept; do [ ! -e "$D/$f" ] || echo "$f $(cat "$D/$f" 2>/dev/null)"; done; }
restore() {
  local x was; WHY=; was=$(stage); if [ -z "$was" ]; then lock; else within 300 turn || stop ' 5  status '; fi
  [ "$(stage)" = "$was" ] || stop "$(now)"
  [ -n "$was" ] || back
  if job || on 10; then
    ask restore; x=$?; case $x in 126) say 'NOTE  status '; exit 3;; 125) WHY='';; *) cat "$OUT"; ! { [ ! -e "$D/current" ] && [ ! -e "$D/kept" ] && isold "$P" && up $O2; } || { within 30 off || timer; exit $x; }; WHY='';; esac
  fi
  echo "${WHY}"; lock; (back); x=$?; [ -e "$D/current" ] || stand_down || timer; exit $x
}
other() { local h; h=$(sum "$P/$X") && [ "$h" != "$N2" ] && [ "$h" != $O2 ] && look 60 codesign --verify --strict --deep "$P" 2>/dev/null; }
back() {
  local x m f; WHY=; f=$D/current; [ -e "$f" ] || f=$D/kept
  if [ ! -e "$f" ]; then
    isold "$P" || stop " 298b339$(now)  "
    ! { up $O2 && there; } || stop "$(now)"
    trap '' INT TERM; awake; again && { say "NOTE  service log $(now)"; exit 2; }
    say "NOTE ${WHY}$(now)"; exit 3
  fi
  RUN=$(cat "$f") && [ -n "$RUN" ] || stop " ${f}$(now)  "
  [ "$f" = "$D/current" ] || ! other || stop " JerisLink #131 298b339  "
  K=/Users/runner/lab/backup/$RUN
  m=' 298b339 service '
  if unmoved && SE=$(sum "$S"); then m='298b339  service'; else SE=$SET; fi
  [ "$(sum "$P/$X")" != $V040 ] || stop " v0.4.0 script $(now)  "
  is "$(sum "$S")" "$SE" || set0 > /dev/null || stop "$(now)  "
  isold "$P" || src > /dev/null || stop " 298b339${K}${K}/copy${OLDB} $(now)  "
  if ! isold "$P"; then
    heal "${N%/*}" $N2
    if [ -e "$N" ] && [ ! -e "${N%/*}/try.app" ]; then movable "$N"; case $? in 1) stop "macOS  app$(now)   bot ";; esac; fi
  fi
  trap '' INT TERM; [ "$f" = "$D/current" ] || mv "$f" "$D/current" && mkdir -p "$K" "$K-state" && : > "$D/back" || stop ""
  say " 1  JerisLink  1 ${REOPEN}"; keep
  [ ! -e "$S" ] || is "$(sum "$S")" "$SE" || is "$(sum "$S")" "$(sum "$EV/video-settings.plist")" || miss ''
  undo; x=$?; [ $x != 1 ] || good "$P" $N2 || { sleep 5; undo; x=$?; }
  finish '' $x; helper || miss 'input-helper  PID'; m=$m${MISS:+$MISS}
  case $x in 2) say "NOTE ${m}${EARLY}"; exit 2;; 3) say "NOTE ${m}${WHY}  "; exit 2;; 4) say "NOTE ${m}log log    log${EV:-}"; exit 2;; esac
  [ -z "$MISS" ] || { say "NOTE ${m}  ${REOPEN}"; exit 2; }; say "OK ${m}${REOPEN}"; exit 0
}

disk() { local o; o=$(df -P "$1") && printf '%s\n' "$o" | awk 'END {if ($4 < 2000000) exit 1; print $1}'; }
hub() { local n=$1; shift; look $n env -i HOME=/var/empty PATH="$PATH" GIT_CONFIG_NOSYSTEM=1 GIT_TERMINAL_PROMPT=0 git "$@"; }
merged() {
  local t m r=1; WHY=' GitHub  main'; t=$(mktemp -d "$D/main.XXXXXX") || return 1
  if hub 20 init --quiet --bare --template= "$t" && hub 120 -C "$t" fetch --quiet --no-tags "$HUB" refs/heads/main && m=$(hub 20 -C "$t" rev-parse FETCH_HEAD) && [ ${#m} = 40 ]; then
    WHY=' commit  GitHub main '
    if hub 20 -C "$t" merge-base --is-ancestor "$1" "$m" 2>/dev/null; then WHY="commit  tree  ${TREE:0:7}"; [ "$(hub 20 -C "$t" rev-parse "$1^{tree}")" != $TREE ] || r=0; fi
  fi
  rm -rf "$t"; return $r
}
known() {
  local c a v h w; WHY=' build'; c=$(take commit) && a=$(take app) && h=$(take service) && w=$(take whole) || return 1
  WHY="build.txt  tree  ${TREE:0:7}"; [ "$(take tree)" = $TREE ] || return 1; [ -n "$1" ] || merged "$c" || return 1
  WHY='app  commit  build.txt '; v=$(plutil -p "$a/Contents/Info.plist") && v=$(val "$v" JLBuildSHA) && [ ${#v} -ge 7 ] && case $c in "$v"*) ;; *) false;; esac || return 1
  WHY=' build '; is "$(whole "$a")" "$w" && good "$a" "$h" || return 1; WHY=
}
fit() {
  local c x; [ ! -e /Users/runner/lab/pr130/current ] || stop 'pr130.sh  restore'
  closed; alone || stop " JerisLink"
  isold "$P" && up $O2 && there || stop " 298b339$(now)"
  is "$(sum "$S")" $SET && [ "$(want)" = off ] || stop " HEVC18 Mbps60 fps"
  if began ' video-service: starting video ' "$HL" > /dev/null; then [ "$(using)" = off ] && serves; else adopted && { [ -z "$IN" ] || say ' 298b339  FPS  captureAutoRecovery log  60 '; }; fi || stop " 298b339 "
  for x in "$HL" "$HE"; do c=$(wc -c < "$x") && [ $((c)) -lt 9500000 ] || stop "${x} 10 MB "; done
}
install() {
  local x; minutes "$1"; [ ! -e "$D/current" ] || stop "$(cat "$D/current") restore$(now)"; [ ! -e "$D/kept" ] || stop "$(now)"
  heal "${N%/*}" $N2; known || stop "${WHY}"; fit
  x=$(cat "$D/drilled" 2>/dev/null) && [ -n "$x" ] && [ $(($(secs)-x)) -lt 43200 ] || stop ' 12  drill'
  within 5 turn || stop ''; [ ! -e "$D/current" ] && [ ! -e "$D/kept" ] && off || stop "$(timer)"; on $1 || { x=$WHY; stand_down; stop "${x}$(timer)"; }
  ask install; x=$?; case $x in 125) stand_down; stop "$(timer)";; 126) say "NOTE  status $(timer)"; exit 3;; esac
  [ -e "$D/current" ] || within 30 off || timer; cat "$OUT"; exit $x
}
put() {
  local a c x m; WHY=; rm -f "$D/in" "$D/back" "$D/next"
  able || stop "${WHY}JerisLink "; known here || stop "${WHY}"; a=$(take whole) || stop " build.txt"; fit
  RUN=pr131-$(date +%Y%m%d-%H%M%S); K=/Users/runner/lab/backup/$RUN
  [ ! -e "$K" ] && [ ! -e "$K-state" ] && mkdir "$K-state" "$K" "$K/copy" || stop " ${K}"
  x=$(disk "$K") && c=$(disk "$P") && [ -n "$x" ] && [ "$x" = "$c" ] || stop " 1 GB"
  for x in "$K-state" "$K/copy"; do cp "$S" "$x/video-settings.plist" && is "$(sum "$x/video-settings.plist")" $SET || stop ""; done
  (cd "${P%/*}" && find JerisLink.app -type f -exec shasum -a 256 {} + && shasum -a 256 "$S") > "$K-state/before.sha256" || stop ""
  look 120 ditto "$P" "$K/copy/JerisLink.app" && isold "$K/copy/JerisLink.app" || stop " 298b339  ${K}/copyJerisLink "
  trap '' INT TERM; awake; copy && aside && zero || stop " host log"
  is "$(disk "$K")" "$c" && [ "$(viewers)" = 0 ] && ! window && is "$(sum "$S")" $SET || stop " JerisLink  1 GB"
  rm -f "$D/expect"; echo "$RUN" > "$D/current.new" && mv "$D/current.new" "$D/current" && [ "$(cat "$D/current")" = "$RUN" ] || { rm -f "$D/current"; stop " ${D}/current"; }
  say " ${K}"; mark
  x=1; note $N2 off $SET && host --unregister && within 15 quiet && is "$(sum "$S")" $SET && unstop &&
    mv "$P" "$K/JerisLink.app" && isold "$K/JerisLink.app" && change 120 ditto "$N" "$P" && is "$(whole "$P")" "$a" && good "$P" $N2 && sleep 3 && host --register &&
    within 30 there && within 30 up $N2 && within 20 ready && printf '%s\n' "$t" | grep -q '^JerisLink Host v0.4.1' && clean &&
    alive && facts && J=0 LV=0 && note $N2 off $SET && { final; x=$?; }
  case $x in 0|2) secs > "$D/in" && count "$(tv for)" || x=1;; esac
  WB=$(timer); [ $x != 2 ] || { say "NOTE  #131${NC:0:7}${EARLY}${WB}${K}"; exit 2; }
  if [ $x = 0 ]; then
    case $WB in WAY_BACK_ON*) ;; *) say "NOTE  #131${NC:0:7}${WB}${K}"; exit 2;; esac
    say "OK  #131${NC:0:7}captureAutoRecovery ${WB}${K}"; exit 0
  fi
  m=' 298b339'; if unmoved && SE=$(sum "$S"); then m='app '; else SE=$SET; fi
  rm -f "$D/in"; : > "$D/back"; say "${WHY:-}"; keep; undo; x=$?; [ $x != 1 ] || good "$P" $N2 || { sleep 5; undo; x=$?; }
  finish '' $x; helper || miss 'input-helper  PID'; m=$m${MISS:+$MISS}; case $x in 2) m="${m}${EARLY}";; 3) m="${m}${WHY}";; 4) m="${m}log log    log${EV:-}";; esac; say "NOTE ${m}$(now)"; exit 2
}

req() { local o; o=$(look 60 codesign -d -r- "$1" 2>&1) && printf '%s\n' "$o" | grep 'designated =>'; }
ent() { local o; o=$(look 60 codesign -d --entitlements - "$1" 2>&1) || return 1; printf '%s\n' "$o" | grep -v '^Executable='; echo end; }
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
  look 120 cc -O2 -Wall -Werror "-DSCRIPT=\"$D/pr131.sh\"" -o "$D/jl-back" "$D/jl-back.c" && look 120 codesign --force --options runtime --timestamp=none --identifier "$JOB" --sign "$1" "$D/jl-back" 2>/dev/null &&
    look 60 codesign --verify --strict "$D/jl-back" 2>/dev/null && o=$(look 60 codesign -dvv "$D/jl-back" 2>&1) && printf '%s\n' "$o" | grep -q '^Identifier='
}
build() {
  local c=$1 i C O a p v w s; [[ $c =~ ^[0-9a-f]{40}$ ]] || stop "build < 40  commit >"
  C=/Users/runner/work/jl-pr131-${c:0:7}; O=/Users/runner/lab/builds/pr131-${c:0:7}; a=$O/JerisLink.app
  [ ! -e "$D/build.txt" ] && [ ! -e "$C" ] && [ ! -e "$O" ] || stop "build.txt${C}  ${O} "
  isold "$P" || stop " 298b339"
  i=$(look 60 codesign -dvv "$P" 2>&1) && i=$(printf '%s\n' "$i" | sed -n 's/^Authority=\(Developer ID Application: .*\)$/\1/p' | head -n 1); case $i in *'(TEAM)') ;; *) stop "";; esac
  merged "$c" || stop "${WHY}JerisLink "
  hub 600 clone --quiet "$HUB" "$C" && hub 60 -C "$C" -c advice.detachedHead=false checkout --quiet --detach "$c" || stop "clone  checkout  10 JerisLink "
  [ "$(hub 20 -C "$C" rev-parse HEAD)" = "$c" ] && [ "$(hub 20 -C "$C" rev-parse 'HEAD^{tree}')" = $TREE ] || stop "clone  ${c:0:7} tree JerisLink "
  echo "commit  tree  8 ${i}"
  (cd "$C/personal/mac-host" && look 1200 env -u JERISLINK_SIGN_KEYCHAIN -u JERISLINK_SIGN_IDENTITY -u JERISLINK_ALLOW_ADHOC JERISLINK_DEVELOPER_ID="$i" zsh ./Deploy/build-apps.sh "$O") > "$D/build.log" 2>&1 || stop " 20  ${D}/build.logJerisLink "
  grep -qx 'Signing: developer-id' "$D/build.log" && look 60 codesign --verify --strict --deep "$a" 2>/dev/null && [ -z "$(hub 60 -C "$C" status --porcelain || echo '?')" ] || stop " source JerisLink "
  for p in '' '/Contents/Library/Helpers/JerisLink Service.app' '/Contents/Helpers/JerisLink Input Helper.app' '/Contents/Library/Helpers/JerisLink Send.app'; do
    v=$(req "$P$p") && w=$(req "$a$p") || stop "JerisLink.app${p}  "; [ "$v" = "$w" ] || stop " 298b339 JerisLink.app${p}  "
    v=$(ent "$P$p") && w=$(ent "$a$p") || stop " entitlementsJerisLink.app${p}  "; [ "$v" = "$w" ] || stop "entitlements  298b339 JerisLink.app${p}  "
  done
  for p in video control input-helper; do p=Contents/Library/LaunchAgents/org.jeris.jerislink.agent.$p.plist; v=$(sum "$P/$p") && [ "$(sum "$a/$p")" = "$v" ] || stop "service  298b339 ${p}  "; done
  LC_ALL=C grep -qa sharing.stopped_at_the_mac "$a/$X" && [ "$(look 60 "$a/$M" --version)" = 'JerisLink Host v0.4.1' ] || stop "build  #131JerisLink "
  starter "$i" || stop 'JerisLink '
  s=$(sum "$a/$X") && w=$(whole "$a") || stop " hash"
  printf '%s\n' "commit=$c" "tree=$TREE" "app=$a" "service=$s" "whole=$w" "starter=$(sum "$D/jl-back")" > "$D/build.new" && mv "$D/build.new" "$D/build.txt" && [ "$(take whole)" = "$w" ] || stop " build.txt"
  known || { v=$WHY; mv "$D/build.txt" "$D/build.bad"; stop "${v}JerisLink "; }
  cat "$D/build.txt"; say "OK  ${c:0:7}tree  entitlements  298b339 JerisLink "; exit 0
}

status() {
  if runs $N2; then echo " #131${NC:0:7}$([ ! -e "$D/kept" ] || echo )$([ ! -e "$D/current" ] || echo ) captureAutoRecovery$(word "$(want)")"
  elif runs $O2; then echo " v0.4.1298b339$([ ! -e "$D/current" ] || echo '')"
  elif quiet; then echo 'JerisLink 9 '
  else echo 'JerisLink 9  '; fi
  WB=$(timer); echo "$WB"; if ! quiet && ! hears; then echo "${HELP}"; fi; if alive; then echo " service${JOBS% }"; else echo "$(lack)${JOBS% }"; fi
  if [ ! -e "$L" ] || (within 3 free); then echo ''; else echo "$(cat "$D/doing" 2>/dev/null || echo  script )"; ps -o pid=,etime=,command= -p "$(look 20 lsof -t -- "$L" 2>/dev/null | paste -sd, -)" 2>/dev/null; fi
  echo "$(viewers)$(cat "$D/current" "$D/kept" 2>/dev/null || true)host log $(wc -c < "$HL" 2>/dev/null | tr -d ' ') bytes sha256 $(sum "$S" || echo )"
  [ -e "$D/current" ] || return 0
  if facts; then
    counts; printf '%s\n' "$HN" | LC_ALL=C grep -E '^Capture session [0-9]+: ' | tail -n 1; [ -z "$ER" ] || { echo 'host.err '; printf '%s\n' "$ER"; }
  fi
  [ -z "$FA" ] || { echo " $(printf '%s\n' "$FA" | grep -c .) "; printf '%s\n' "$FA"; }
  if ! sound; then echo "${WHY}"; elif [ $J != "$NJ" ]; then echo " ${J} ${NJ} joined"; else echo ''; fi
  case $WB in WAY_BACK_BROKEN*) echo "$WB"; return 1;; esac
}
button() { printf '%s\n' '#!/bin/bash' clear "echo \"\$(date '+%F %T') $1\" >> $D/test.log" "bash $D/pr131.sh $2" 'rc=$?' 'echo; echo ' 'exit $rc' > "$D/$1.command" && chmod +x "$D/$1.command" && bash -n "$D/$1.command"; }
buttons() { button '0 ' status && button '8 ' drill && button '9  298b339' restore && ls "$D" && echo "OK " || { echo "STOP "; exit 1; }; }

LK= IN= OUT= MISS= WB=; [ -d "$D" ] || { echo "STOP  ${D}"; exit 1; }
case $1,$# in build,2) build "$2";; drill,1) drill;; install,2) install "$2";; idle,1) idle;; joined,1) joined;; guard,2) both; guard "$2";; stay,1) both; stay;; restore,1) restore;; status,1) status;; buttons,1) buttons;; tick,1) tick;; *) sed -n '2,14p' "$0"; exit 1;; esac
