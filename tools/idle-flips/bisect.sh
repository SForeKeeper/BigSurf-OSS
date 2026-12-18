#!/bin/bash
# bisect.sh [OUT] [WIN]: root, on the Surface, unattended over ssh, base-system tools only. Finds what keeps the
# internal panel flipping at idle (~92 flips/s in ~770 ms bursts once a second). Steps (RUNBOOK-idle-flips.md):
#   baseline, then for each suspect in rank order: stop it, wait 3 s, measure WIN s (default 10), restore it, wait
#   5 s; then the dtrace pass (ws-ca.d.sh) and a final baseline. Prints and writes OUT/table.txt:
#     step  internal flips/s  bursts  burst_ms  XDR flips/s  WindowServer CPU ms/s  note
# Internal flips: the `recorded` counter and samples of `sysctl -b debug.bigsurfxe_display_flips` (xe slot 0).
# XDR flips: ext-slot1 flip-count of the BigSurfXeDisplay report (after debug.bigsurfxe_display_report=1).
# Everything the script stops it restores before the next step; the last step checks each one is back.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-/Users/Shared/idle-flips/$(date +%Y%m%dT%H%M%S)}; WIN=${2:-10}
mkdir -p "$OUT"; chmod 755 "$OUT"
LOG=$OUT/run.log; TABLE=$OUT/table.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 2; }

bt=$(sysctl -n kern.boottime | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
now() { perl -MTime::HiRes=time -e "printf '%.3f', time-$bt"; }
note() { echo "$(now) $*" | tee -a "$LOG"; }

# Base-system tools only: a developer-tool shim names xcselect and would put an install dialog on the screen.
for t in awk od sysctl ioreg launchctl dtrace perl ps pgrep lsappinfo caffeinate open sed stat; do
    p=$(command -v $t) || { note "missing tool $t"; exit 2; }
    if [ "$(grep -a -c xcselect "$p")" != 0 ]; then note "tool $p is a developer-tool shim; stop"; exit 2; fi
done

U=$(stat -f %Su /dev/console); UIDN=$(id -u "$U")
[ "$U" != root ] && [ -n "$UIDN" ] || { note "no console user (at the login window?)"; exit 2; }
asu() { launchctl asuser "$UIDN" sudo -u "$U" "$@"; }
G=/Users/$U/Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI
gui() { [ -x "$G" ] && sudo -u "$U" "$G" "$@"; }
front() { asu lsappinfo info -only name "$(asu lsappinfo front)" 2>/dev/null | sed -E 's/.*="?([^"]*)"?.*/\1/'; }
WS=$(pgrep -x WindowServer | head -1)

# Keep the panel lit without posting user activity (a dark panel flips 0 and would read as a pass).
caffeinate -d -i -w $$ &
note "start uuid=$(sysctl -n kern.bootsessionuuid) user=$U uid=$UIDN ws=$WS win=$WIN out=$OUT"
LOCKED=$(ioreg -n Root -d1 -a 2>/dev/null | grep -A1 CGSSessionScreenIsLocked | grep -c true)
note "screen locked=$LOCKED front=$(front) uptime=$(now)"
[ "$LOCKED" = 0 ] || note "WARNING: the session is on the lock screen; the readings do not show the desktop"
up=$(now); up=${up%.*}
if [ "$up" -lt 240 ]; then note "waiting to up 240 s (3 min idle after login)"; sleep $((240 - up)); fi

dump() { sysctl -b debug.bigsurfxe_display_flips > "$1" 2>/dev/null; }
rec() { od -A n -v -t u4 "$1" | awk -f "$HERE/flips.awk" -v mode=rec; }
xdr() {
    sysctl -w debug.bigsurfxe_display_report=1 > /dev/null 2>&1
    ioreg -l -w0 -r -c BigSurfXe | grep '"BigSurfXeDisplay"' | head -1 | grep -o '"ext-slot1"={[^}]*}' \
        | grep -o '"flip-count"=[0-9]*' | head -1 | sed 's/.*=//'
}
wscpu() { ps -o time= -p "$WS" | awk '{ n = split($1, a, ":"); s = 0; for (i = 1; i <= n; i++) s = s * 60 + a[i]; printf "%.3f\n", s }'; }
saver() { pgrep -x ScreenSaverEngine > /dev/null || pgrep -f legacyScreenSaver > /dev/null && echo " screensaver-running"; }

printf "%-22s %8s %6s %8s %8s %8s  %s\n" step int/s bursts burst_ms xdr/s ws_ms/s note > "$TABLE"
measure() {   # measure STEP NOTE
    local s=$1 d0=$OUT/$1.0.bin d1=$OUT/$1.1.bin r0 r1 x0 x1 c0 c1 t0 t1 sum
    dump "$d0"; r0=$(rec "$d0"); x0=$(xdr); c0=$(wscpu); t0=$(now)
    sleep "$WIN"
    dump "$d1"; r1=$(rec "$d1"); x1=$(xdr); c1=$(wscpu); t1=$(now)
    sum=$(od -A n -v -t u4 "$d1" | awk -f "$HERE/flips.awk" -v from="$r0" -v to="$r1")
    echo "$s $sum" >> "$OUT/bursts.txt"
    awk -v s="$s" -v r0="$r0" -v r1="$r1" -v x0="${x0:-0}" -v x1="${x1:-0}" -v c0="$c0" -v c1="$c1" -v t0="$t0" \
        -v t1="$t1" -v sum="$sum" -v n="$2$(saver)" 'BEGIN { dt = t1 - t0; split(sum, f, " ")
        printf "%-22s %8.1f %6d %8.1f %8.1f %8.1f  %s\n", s, (r1 - r0) / dt, f[4], f[6], (x1 - x0) / dt,
            1000 * (c1 - c0) / dt, n }' | tee -a "$TABLE"
    rm -f "$d0"
}
winlist() { asu "$HERE/winlist" ${2:-} > "$OUT/windows-$1.txt" 2>&1; note "windows $1: $(grep -vc '^#' "$OUT/windows-$1.txt") lines"; }

# --- our launchd agents in the console user's GUI domain -------------------------------------------------------
plist_of() { for p in /Library/LaunchAgents/$1.plist /Users/$U/Library/LaunchAgents/$1.plist; do [ -f "$p" ] && { echo "$p"; return; }; done; }
running() { launchctl print "gui/$UIDN/$1" 2>/dev/null | grep -q 'state = running'; }
stop_agent() { launchctl bootout "gui/$UIDN/$1" 2>> "$LOG"; sleep 3; }
start_agent() {
    local p; p=$(plist_of "$1")
    launchctl bootstrap "gui/$UIDN" "$p" 2>> "$LOG" || launchctl kickstart "gui/$UIDN/$1" 2>> "$LOG"
    sleep 5; running "$1" && note "restored $1" || note "RESTORE FAILED $1 (plist $p)"
}
AGENTS="org.bigsurf.touch-keyboard org.bigsurf.wifi.ui org.bigsurf.ace org.bigsurf.pen-session org.bigsurf.surface-gui"
INIT=""
for a in $AGENTS; do running $a && INIT="$INIT $a"; note "agent $a running=$(running $a && echo 1 || echo 0) plist=$(plist_of $a)"; done

# --- steps ---------------------------------------------------------------------------------------------------
FRONT0=$(front); note "front at start: $FRONT0"
winlist baseline; winlist baseline-all -a
measure baseline "front=$FRONT0"

TE=$(pgrep -x TextEdit | head -1)
if [ -n "$TE" ]; then
    # 1a: TextEdit loses key focus (its insertion caret stops blinking); nothing is hidden.
    asu open -a Finder; sleep 3
    measure textedit-defocus "front=$(front)"
    asu open -a TextEdit; sleep 5; note "restored front=$(front)"
    # 1b: TextEdit hidden (Cmd-H while it is frontmost, posted by BigSurfGUI's server, which posts nothing
    # unless TextEdit is still frontmost at the post: --app).
    if [ "$(front)" = TextEdit ] && gui --app com.apple.TextEdit key 4 cmd > /dev/null 2>&1; then
        sleep 3; measure textedit-hidden "front=$(front)"
        asu open -a TextEdit; sleep 5; note "restored front=$(front)"
    else
        note "textedit-hidden skipped (TextEdit not frontmost or no BigSurfGUI server)"
    fi
else
    note "TextEdit not running: steps 1a/1b skipped"
fi

for a in $AGENTS; do
    if running "$a"; then stop_agent "$a"; measure "stop-${a#org.bigsurf.}" "front=$(front)"; start_agent "$a"
    else note "$a not running: skipped"; fi
done

# All of ours at once (an effect that needs two of them).
STOPPED=""
for a in $AGENTS; do running "$a" && { launchctl bootout "gui/$UIDN/$a" 2>> "$LOG"; STOPPED="$STOPPED $a"; }; done
sleep 3; measure stop-all-ours "stopped=${STOPPED# }"
for a in $STOPPED; do start_agent "$a"; done

# Other apps: hide every regular app but Finder (Option-Cmd-H from Finder), then unhide each by name.
APPS=$(lsappinfo list 2>/dev/null | awk -F'"' '/^ *[0-9]+\) "/ { name = $2 } /type="Foreground"/ && name != "" { print name; name = "" }' | grep -v -x -e Finder -e BigSurfGUI)
note "foreground apps: $(echo $APPS)"
if [ -n "$APPS" ]; then
    asu open -a Finder; sleep 2
    if [ "$(front)" = Finder ] && gui --app com.apple.finder key 4 cmd+alt > /dev/null 2>&1; then
        sleep 3; measure hide-other-apps "hidden=$(echo $APPS | tr ' ' ',')"
    else note "hide-other-apps skipped (Finder not frontmost or no BigSurfGUI server)"; fi
    echo "$APPS" | while IFS= read -r a; do [ -n "$a" ] && asu open -a "$a"; done
    sleep 3; [ -n "$FRONT0" ] && asu open -a "$FRONT0"; sleep 5; note "restored front=$(front)"
fi

# dtrace while the stream runs (everything restored).
winlist after-restore
"$HERE/ws-ca.d.sh" "$OUT" "$WIN" TextEdit; note "dtrace done: $(tr '\n' ' ' < "$OUT/dtrace-pids.txt")"
measure final "front=$(front)"

for a in $INIT; do running "$a" || note "NOT RUNNING at end: $a (was running at start)"; done
note "end front=$(front) (start $FRONT0)"
echo; cat "$TABLE"
