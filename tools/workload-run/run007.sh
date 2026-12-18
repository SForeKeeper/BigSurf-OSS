#!/bin/bash
# run007.sh PARAMS: root, on the Surface, called by protocol.sh.
# Every up time comes from PARAMS (defaults: N-45 TextEdit, N-40 Spaces, N-20 streams, N-1 WindowServer CPU,
# N+0.5 System Settings and its samplers, N+10 rings, N+18 workload, N+L+15 end), plus pass-timer touching around
# chosen away switches (WR_PASS_AWAY) and `top` snapshots from the workload launch (WR_TOP).
# The Surface has no python3 and `log` is a zsh builtin there: /usr/bin/log throughout; `log show --start/--end`
# returns the whole store, so windows are cut with win.awk. Output: /Users/Shared/workload-run/cap (or WR_OUT/cap).
P=${1:?PARAMS}; . "$P"
R=${SURFACE_DOUBLE_ROOT:-}
O=${WR_OUT:-/Users/Shared/workload-run}; C=$O/cap; S=$(dirname "$P"); LOG=${R}/usr/bin/log; U=$WR_USER; N=$WR_N
G=${WR_GUI:-/Users/$U/Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI}
DOC=${WR_DOC:-/Users/Shared/bigsurf-d4a/d4a.txt}
SCHED=${WR_SCHED_BIN:-/usr/local/libexec/bigsurf-sched}
NVMTL_LOG=${WR_NVMTL_LOG:-/tmp/nvmtl.log}
M=/var/folders/zz/zyxvpxvq6csfxvn_n00000b000002r/C/WindowServer/nvmtl-mesa
as_user() { if [ "$(id -un)" = "$U" ]; then "$@"; else sudo -u "$U" "$@"; fi; }
g() { as_user "$G" "$@"; }
bt=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
if [ -z "$bt" ]; then
  if [ -n "${SURFACE_DOUBLE_ROOT:-}" ]; then bt=$(date +%s); else echo "kern.boottime read came back empty" >&2; exit 1; fi
fi
now() { perl -MTime::HiRes=time -e "printf '%.3f', time-$bt"; }
until_up() { perl -MTime::HiRes=time,sleep -e "my \$d=$1-(time-$bt); sleep(\$d) if \$d>0"; }
note() { echo "$(now) $*" >> "$C/run.log"; }
# Checked before TextEdit opens and before the workload; a lock ends the run with the reason in workload-reply.json.
locked_now() { ioreg -n Root -d1 -a | grep -c CGSSessionScreenIsLocked; }
stop_locked() { kill $LS $TP $RP 2>/dev/null; note "workload not started: $1"; printf '{"ok":false,"error":"%s"}\n' "$1" > "$C/workload-reply.json"
  chmod -R a+rX "$C"; note "done"; exit 0; }
wall() { date '+%Y-%m-%d %H:%M:%S'; }
icpu() { echo "$(now) $1 $(/bin/ps -axo pid=,time=,comm= | awk '$3 ~ /iconservices(d|agent)$/ {printf "%s %s %s; ", $1, $2, $3}')" >> "$C/icons.txt"; }
boost_read() {
  { now; echo; ${R}/usr/sbin/sysctl -n kern.bigsurf_power.status
    ${R}/usr/sbin/ioreg -n Root -d1 -w0 | /usr/bin/grep -E '"BigSurfPower(CPU[0-9]+|Package)"'
  } > "$C/boost-$1.txt" 2>&1
}
ICONS='subsystem BEGINSWITH "com.apple.iconservices" OR process == "iconservicesd" OR process == "iconservicesagent"'
mesa() { note "mesa files=$(find $M -type f 2>/dev/null | wc -l | tr -d ' ') kb=$(du -sk $M 2>/dev/null | cut -f1)"; }
ST=/Library/Caches/com.apple.iconservices.store
UC=$(as_user getconf DARWIN_USER_CACHE_DIR)
store() { { echo "== $(now) $1 $(wall)"
  echo "-- system store"; ls -lde@O $ST; ls -laeO@ $ST; du -sk $ST; echo "files $(find $ST -type f 2>/dev/null | wc -l | tr -d ' ')"
  ls -laeO@R $ST 2>&1 | head -400
  echo "-- user cache $UC"
  for p in $(ls -d "$UC"com.apple.iconservices* 2>/dev/null | sort -u); do
    echo "- $p"; ls -lde@O "$p"; ls -laeO@ "$p" | head -100; du -sk "$p"; echo "files $(find "$p" -type f 2>/dev/null | wc -l | tr -d ' ')"
  done
  echo "-- all users"; ls -ldeO /var/folders/*/*/C/com.apple.iconservices* 2>&1; du -sk /var/folders/*/*/C/com.apple.iconservicesagent 2>&1
  ls -ldeO /var/folders/*/*/T/com.apple.iconservicesagent 2>&1
} > "$C/store-$1.txt" 2>&1; note "store $1 kb=$(du -sk $ST 2>/dev/null | cut -f1)"; }
# Pass-timer toucher: waits for the GUI helper's own passtime request (file mtime changes on iteration 3) and
# re-touches it every 40 ms across the requested away-switch windows (WR_PASS_AWAY: switch numbers 1-5).
PT=${WR_PASSTIME_REQ:-/tmp/nvmtl-passtime-request}
pt_toucher() { WR_PASS_AWAY="$WR_PASS_AWAY" perl -MTime::HiRes=time,sleep,stat -e '
  my $f=shift; my @o=stat $f; my $m0=@o ? $o[9] : 0; my $dl=time+150; my $a;
  printf "start %.3f m0 %.3f\n", time, $m0;
  while (time < $dl) { my @s=stat $f; if (@s && $s[9] > $m0) { $a=$s[9]; last } sleep 0.005 }
  die "no anchor within 150 s\n" unless $a; printf "anchor %.6f (seen %.6f)\n", $a, time;
  my @w=([11.015,-0.25,0.30],[14.28,-0.30,0.35],[17.54,-0.30,0.35],[20.83,-0.35,0.40],[24.13,-0.40,0.45]);
  for my $i (map { $_ - 1 } split " ", $ENV{WR_PASS_AWAY}) { my ($o,$b,$e)=@{$w[$i]}; my $t=$a+$o+$b; my $d=$t-time; sleep $d if $d>0; my $end=$a+$o+$e; my $n=0; my $t1=time;
    while (time < $end) { utime(undef,undef,$f); $n++; sleep 0.04 }
    printf "away%d touches %d from +%.3f to +%.3f (wall %.3f..%.3f)\n", $i+1, $n, $t1-$a, time-$a, $t1, time }' "$PT"; }

rm -rf "$C"; mkdir -p "$C/settings" "$C/settings2" "$C/i105"; chmod 755 "$C"
# The GUI helper runs as the user and writes the screenshots: ensure the directory is writable by WR_USER.
chown "$U:staff" "$C/settings" "$C/settings2" 2>/dev/null; chmod 777 "$C/settings" "$C/settings2"
rm -f "$PT"
echo "$(now) start boot=2 uuid=$(sysctl -n kern.bootsessionuuid)" > "$C/run.log"
if as_user touch "$C/settings/.w" && rm -f "$C/settings/.w"; then note "settings dir writable by $U"
else note "settings dir NOT writable by $U"; fi
note "gui status $(g status | tr -d '\n')"
mesa
until_up "$T_TEXTEDIT"; mesa
[ "$(locked_now)" = 0 ] || stop_locked "the session is locked at up $(now), before TextEdit opens"
# -F (fresh): no window of TextEdit's saved state is restored; only d4a.txt opens, then wait up to 15 s for its window.
g open -F -a TextEdit "$DOC" >> "$C/run.log" 2>&1
te_window() { g windows 2>/dev/null | perl -MJSON::PP -0777 -ne 'my $d = eval { decode_json($_) } || {};
  for (@{$d->{windows} || []}) { my $f = $_->{frame} || []; if (($_->{owner} // "") eq "TextEdit" && !$_->{layer}
  && ($f->[2] // 0) >= 200 && ($f->[3] // 0) >= 150) { print "yes"; last } }'; }
w=0; until [ "$(te_window)" = yes ]; do
  w=$((w + 1)); [ $w -le 60 ] || stop_locked "TextEdit showed no d4a.txt window within 15 s of its open"; sleep 0.25
done; note "TextEdit window after $w polls"
# Move to Desktop 2 (from whatever space TextEdit activated on) before taking the pre-workload window list.
until_up "$T_SPACE"
# Finder can take the front after the window shows: the key is then refused, not sent. Opening
# the same document again brings TextEdit forward by name; up to two such retries, never a key to whatever is in front.
k=0; until g --app TextEdit key 123 ctrl+fn > "$C/space-key.json" 2>&1; do
  k=$((k + 1)); [ $k -le 2 ] || stop_locked "space key refused: $(tr -d '\n"' < "$C/space-key.json" | cut -c1-200)"
  note "space key refused ($(tr -d '\n"' < "$C/space-key.json" | cut -c1-120)); reopening $DOC"
  g open -a TextEdit "$DOC" >> "$C/run.log" 2>&1; sleep 1
done
sleep 1.5; g --any key 123 ctrl+fn > /dev/null; sleep 1.5; g --any key 123 ctrl+fn > /dev/null; sleep 1.5
g --any key 124 ctrl+fn > /dev/null; note "spaces: left x3, right x1"
until_up "$T_WINDOWS"
g windows > "$C/windows-before.json" 2>&1
$LOG stream --style compact --predicate 'eventMessage CONTAINS "BigSurfPipe"' > "$C/pipe-stream.log" 2>&1 &
LS=$!
note "streams"
# WindowServer CPU once a second over the window.
WS=$(pgrep -x WindowServer | head -1)
(until_up "$T_WSCPU"; echo "wscpu-start up=$(now) epoch=$(date +%s)"
 top -l "$WSCPU_COUNT" -s 1 -pid "$WS" -stats pid,command,cpu 2>/dev/null | awk '$1 ~ "^20[0-9][0-9]/[0-9][0-9]/[0-9][0-9]$" {ts=$2} /WindowServer/{n++; print n, ts, $0}') > "$C/wscpu.txt" &
TP=$!
# Every H1 placement (trace-shift 0) for RINGS_FOR s from T_RINGS, then restore 1-in-16 default; enforce boots only.
RP=
if [ "$WR_SCHED" = 1 ] && [ -x "$SCHED" ] && sysctl -n kern.bigsurf_sched.status | grep -q 'enable=enforce'; then
  (until_up "$T_RINGS"; "$SCHED" trace-shift 0 > "$C/trace-shift.txt" 2>&1
   "$SCHED" trace-all "$RINGS_FOR" > "$C/rings.csv" 2> "$C/rings.err"
   "$SCHED" trace-shift 4 >> "$C/trace-shift.txt" 2>&1) &
  RP=$!
fi
store before-settings1
# bsample NAME SECONDS LIMIT FILE OUT: `sample NAME SECONDS -wait`, stopped after LIMIT s (-wait has no bound of its own).
bsample() { sample "$1" "$2" -wait -file "$4" > "$5" 2>&1 & local p=$!
  ( sleep "$3"; kill "$p" 2>/dev/null && echo "bsample: $1 not sampled within $3 s, stopped" >> "$5" ) & }
# Two iconservicesagent processes run (the user's and a system user's): sample the user's by pid.
(until_up "$T_ICONS_SAMPLE"; note "sample start iconservicesagent"
 sample $(pgrep -u "$U" -x iconservicesagent | head -1) 15 -file "$C/icons.sample.txt" > "$C/sample-icons.out" 2>&1
 note "sample icons done") &
IP=$!
(until_up "$T_SAMPLES"; note "sample start settings+ws"
 bsample "System Settings" 8 30 "$C/settings.sample.txt" "$C/sample-settings.out"
 sample WindowServer 8 10 -file "$C/ws.sample.txt" > "$C/sample-ws.out" 2>&1 &
 until_up "$T_THEME"; note "sample start theme"
 bsample ThemeWidgetControlViewService 5 30 "$C/theme.sample.txt" "$C/sample-theme.out"
 wait; note "samples done") &
SP=$!
until_up "$T_ICPU"; icpu before-settings1; W1A=$(wall)
bash "$S/settings.sh" "$C/settings" "$T_SETTINGS" "$P"
icpu after-settings1; W1B=$(wall)
store after-settings1
PTT=
BP=
if [ -n "$WR_PASS_AWAY" ]; then until_up "$T_TOUCHER"; pt_toucher > "$C/pt-toucher.log" 2>&1 & PTT=$!; note "pt-toucher pid $PTT away $WR_PASS_AWAY"; fi
if [ "${WR_POWER_BOOST:-0}" = 1 ]; then
  until_up "$T_TOUCHER"
  boost_read pre &
fi
until_up "$T_WORKLOAD"
[ "$(locked_now)" = 0 ] || stop_locked "the session is locked at up $(now), before the workload"
note "workload-launch"
[ "$WR_TOP" = 1 ] && (top -l 4 -s 15 -o cpu -n 20 -stats pid,command,cpu,time > "$C/top-workload.txt" 2>&1 &)
g workload TextEdit > "$C/workload-reply.json" 2>&1
note "workload-done rc=$?"
if [ "${WR_POWER_BOOST:-0}" = 1 ]; then
  boost_read post
  ( /bin/sleep 10; boost_read post10 ) &
  BP=$!
fi
[ -n "$PTT" ] && { wait $PTT; note "pt-toucher rc=$? $(tail -1 "$C/pt-toucher.log")"; }
wait $SP $IP
# The kernel window ends at N+L; the plugin flushes its trace at the end of its own window.
until_up "$T_STOP"
[ -z "$BP" ] || wait "$BP"
kill $LS; wait $TP
[ -n "$RP" ] && wait $RP && note "rings $(grep -c ',place,' "$C/rings.csv") placements, $(grep '^# cpu=' "$C/rings.csv" | tr '\n' ' ')"
# pipe.log comes from the log stream: dmesg glues some trace lines to other kernel messages.
grep -ao 'BigSurfPipe .*' "$C/pipe-stream.log" > "$C/pipe.log"
note "pipe trace=$(grep -c 'BigSurfPipe trace ' "$C/pipe.log") $(grep -o 'window end .*' "$C/pipe.log" | grep -o 'events=[0-9]*') dropped-lines=$(grep -c 'trace dropped=' "$C/pipe.log")"
cp "$NVMTL_LOG" "$C/plugin.log"
# Cut the IconServices log over the Settings open using wall clock via win.awk.
$LOG show --style compact --predicate "$ICONS" > "$C/icons-all.log" 2>&1
awk -v a="$W1A" -v b="$W1B" -f "$S/win.awk" "$C/icons-all.log" > "$C/icons-settings1.log"
note "icons log lines settings1=$(wc -l < "$C/icons-settings1.log" | tr -d ' ') settings2="
# Collect agent plugin logs from named lines and T-folder searches into agent-logs/.
BW=$(date -r $bt '+%Y-%m-%d %H:%M:%S')
mkdir -p "$C/agent-logs"
awk -v a="$BW" -v b="9999-12-31 23:59:59" -f "$S/win.awk" "$C/icons-all.log" | grep -a 'NVMTL: log file ' > "$C/agent-logs/named.txt"
{ grep -ao 'NVMTL: log file [^ ]*' "$C/agent-logs/named.txt" | awk '{print $4}'
  find /var/folders -maxdepth 5 -path '*/T/*' -name nvmtl.log 2>/dev/null; } | sort -u > "$C/agent-logs/paths.txt"
i=0; while read -r p; do [ -f "$p" ] || continue; i=$((i+1))
  cp "$p" "$C/agent-logs/nvmtl-$i.log"; echo "nvmtl-$i.log $(stat -f '%z %Sm %Su' "$p") $p" >> "$C/agent-logs/index.txt"
done < "$C/agent-logs/paths.txt"
note "agent logs $i named=$(wc -l < "$C/agent-logs/named.txt" | tr -d ' ')"
$LOG show --info --debug --style compact --predicate 'process == "iconservicesd"' 2>&1 \
  | awk -v a="$BW" -v b="9999-12-31 23:59:59" -f "$S/win.awk" > "$C/iconsd-boot.log"
grep -a -n -B12 -A12 'Error setting permissions on file at path' "$C/iconsd-boot.log" > "$C/iconsd-fault.txt"
note "iconsd faults=$(grep -ac 'Error setting permissions on file at path' "$C/iconsd-boot.log") private=$(grep -a 'Error setting permissions on file at path' "$C/iconsd-boot.log" | grep -c '<private>') lines=$(wc -l < "$C/iconsd-boot.log" | tr -d ' ')"
for t in $(grep -a 'Error setting permissions on file at path' "$C/iconsd-boot.log" | awk '{print $1"T"substr($2,1,8)}'); do
  a=$(date -j -v-3S -f '%Y-%m-%dT%H:%M:%S' "$t" '+%Y-%m-%d %H:%M:%S'); b=$(date -j -v+3S -f '%Y-%m-%dT%H:%M:%S' "$t" '+%Y-%m-%d %H:%M:%S')
  echo "== $t"; awk -v a="$a" -v b="$b" -f "$S/win.awk" "$C/icons-all.log"
done > "$C/iconsd-fault-around.txt"
DIRS="/Library/GPUBundles/nvmtl $(dirname $M)"
FC=$(find $DIRS -name '*.fc1.*.c3.spv' -size +600k -print0 2>/dev/null | xargs -0 ls -t 2>/dev/null | head -1)
LL=$(find $DIRS -name '*.ll' -print0 2>/dev/null | xargs -0 grep -l 'fixed_frag_lph_cph' 2>/dev/null | head -1)
[ -n "$FC" ] && cp "$FC" "$C/i105/"; [ -n "$LL" ] && cp "$LL" "$C/i105/"
note "i105 fc=${FC:-none} ll=${LL:-none}"
ls -l "$PT" >> "$C/run.log" 2>&1
mesa
store end
chmod -R a+rX "$C"
note "done"
