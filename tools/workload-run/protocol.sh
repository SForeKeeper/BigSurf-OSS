#!/bin/bash
# protocol.sh PARAMS: root, on the Surface, started by launch.sh. One measured boot's run,
# every time an absolute up time from PARAMS (tools/workload-run.py writes them; `workload-run.py schedule` prints them).
# Base system only (bash, perl, awk, ioreg, sysctl): the Surface has no python3 and no developer tools.
# It never sends a key to an application except the targeted Spaces shortcut, never locks the session, and never
# force-quits: System Settings is quit by name through BigSurfGUI's `quit`.
# Exit codes: 1 boot-args read empty; 2 WindowServer route; 4 locked; 5 too late for the window;
# 6 HWP error or rollback; 8 F3 scheduler stop rule; 9 boot-args token missing.
# Output /Users/Shared/workload-run (or WR_OUT): pre/, cap/, a1mid/, cpuclk/, gtfreq/, trace.ktrace,
# run007.out, status.txt (lines for live status), state (pre-reads, end-reads, done rc=N).
P=${1:?PARAMS}; . "$P"
R=${SURFACE_DOUBLE_ROOT:-}
O=${WR_OUT:-/Users/Shared/workload-run}; B=$O/pre; X=$(dirname "$P"); D=$WR_LABEL; N=$WR_N
U=$WR_USER; G=${WR_GUI:-/Users/$U/Applications/BigSurfGUI.app/Contents/MacOS/BigSurfGUI}
SETMODE=${WR_SETMODE:-${R}/Users/Shared/bigsurf-ext1/setmode}
NVMTL_LOG=${WR_NVMTL_LOG:-/tmp/nvmtl.log}
SPOOL_GLOB=${WR_SPOOL_GLOB:-/private/var/tmp/BigSurfShaderSpool/.nvmtl-route.WindowServer.*}
rm -rf "$O"; mkdir -p "$B" "$O/cap"; chmod 755 "$O" "$B" "$O/cap"
# The detached launcher can return before this directory has been reset.
printf '%s\n' "${WR_RUN_ID:-}" > "$O/run-id" || exit 1
chmod 644 "$O/run-id"
bt=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
if [ -z "$bt" ]; then
  if [ -n "${SURFACE_DOUBLE_ROOT:-}" ]; then bt=$(date +%s); else st_ "boot $D: kern.boottime read came back empty"; finish 1; fi
fi
upt() { echo $(( $(date +%s) - bt )); }
st_() { echo "$*" >> "$O/status.txt"; }
state() { echo "$1" > "$O/state"; chmod 644 "$O/state"; }
finish() { chmod -R a+rX "$O"; state "done rc=$1"; exit "$1"; }
# Under root on the Surface, drop privileges to WR_USER; under host doubles as WR_USER, run directly without sudo.
as_user() { if [ "$(id -un)" = "$U" ]; then "$@"; else sudo -u "$U" "$@"; fi; }
g() { as_user "$G" "$@"; }
locked() { local u n; u=$(stat -f %Su /dev/console 2>/dev/null); n=$(ioreg -n Root -d1 -a | grep -c CGSSessionScreenIsLocked)
  [ -z "$u" ] && { echo unreachable; return; }; [ "$u" = root ] || [ "$u" = loginwindow ] && { echo nouser; return; }
  [ "$n" -gt 0 ] && echo yes || echo no; }
ws() { pgrep -x WindowServer | head -1; }
rep() { ioreg -a -l -w0 -r -c BigSurfXe > "$B/$1.plist"; ioreg -l -w0 -r -c BigSurfXe | grep BigSurfXeDisplay > "$B/$1.txt"
        sysctl -b debug.bigsurfxe_log > "$B/$1.ring"; }
fb() { ioreg -l -w0 -r -c BigSurfIntelFramebuffer | grep -E '"BigSurf(KmsHead|VBLSource|VBLDelivered|DisplayCapability|BootHold[A-Za-z]*|Framebuffer(Modes|CurrentMode))"' > "$B/$1.fb.txt"; }
pw0() { ioreg -l -d1 -w0 | grep -E '"BigSurfPower(Thermal[0-9]+|Package)"' | cut -c1-400; }
pw() { ioreg -l -d1 -w0 | grep -E '"BigSurfPower(CPU[0-9]+|Sample0|Thermal[0-9]+|Package)?"' | cut -c1-400; }
SCHED=${WR_SCHED_BIN:-/usr/local/libexec/bigsurf-sched}
# BigSurfSched off -> shadow 60 s -> enforce. 8 = the F3 stop rule.
schedon() { sst() { sysctl -n kern.bigsurf_sched.status; }
  sst > "$B/sched-status-0.txt" 2>&1
  grep -q 'route=installed (H1 H2 H3) enable=off' "$B/sched-status-0.txt" || { echo "F3 STOP: route not installed or not off at boot"; return 8; }
  grep -q 'prev=on aboveui=on link=0x00' "$B/sched-status-0.txt" || { echo "F3 STOP: switches or link missing"; return 8; }
  # A user read of the kernel-only OID must fail with EPERM (the CLI exits 0 only on EPERM): as the user, not root.
  as_user "$SCHED" link-read > "$B/link-user-read.txt" 2>&1 ||
    { echo "F3 STOP: kern.bigsurf_power.link answered a user read (or the CLI lacks link-read)"; return 8; }
  sysctl -w kern.bigsurf_sched.enable=1 > "$B/sched-enable-shadow.txt" 2>&1
  sleep 60; { sst; "$SCHED" stats; sysctl -n kern.bigsurf_watchdog.status; } > "$B/sched-shadow-stats.txt" 2>&1
  for i in $(seq 1 24); do
    sleep 5; sysctl -w kern.bigsurf_sched.enable=2 >> "$B/sched-enable-enforce.txt" 2>&1
    sst > "$B/sched-status-1.txt" 2>&1; grep -q 'enable=enforce' "$B/sched-status-1.txt" && break
  done
  grep -q 'enable=enforce' "$B/sched-status-1.txt" && grep -q 'self-off=0 ' "$B/sched-status-1.txt" &&
    grep -q 'prev=on aboveui=on link=0x0f' "$B/sched-status-1.txt" || { echo "F3 STOP: enforce not reached"; return 8; }
  "$SCHED" stats > "$B/sched-stats-0.txt" 2>&1
  echo "sched enforce up $(upt)"; return 0; }

MB=$WR_MB
[ "$MB" -gt "$T_LATEST_START" ] && { st_ "boot $D: measured-boot started at up $MB, too late for this boot's trace window (up $N)"; finish 5; }
# Record session identity and NVRAM before the running boot-args gate so a token failure keeps both for diagnosis.
{ echo "up=$(upt)"; echo "uuid=$(sysctl -n kern.bootsessionuuid 2>/dev/null)"; nvram boot-args; } > "$B/boot-pre.txt" 2>&1
if ! sysctl -n kern.bootargs > "$B/bootargs-check.txt" 2> "$B/bootargs-check.err" || [ ! -s "$B/bootargs-check.txt" ]; then
  cat "$B/bootargs-check.err" >> "$B/bootargs-check.txt" 2>/dev/null; rm -f "$B/bootargs-check.err"
  st_ "boot $D: kern.bootargs read came back empty"; finish 1
fi
rm -f "$B/bootargs-check.err"
# Conflicting duplicates can make the kernel select a different value than a membership check would accept.
MISS=$(awk -v required="$WR_TOKENS" '
  { for (i = 1; i <= NF; i++) { split($i, a, "="); count[a[1]]++; actual[a[1]] = $i } }
  END {
    n = split(required, tokens, " ")
    for (i = 1; i <= n; i++) {
      split(tokens[i], a, "=")
      if (count[a[1]] != 1 || actual[a[1]] != tokens[i]) printf " %s", tokens[i]
    }
  }' "$B/bootargs-check.txt")
[ -z "$MISS" ] || { st_ "boot $D: needs$MISS in the running boot-args (see bootargs-check.txt)"; finish 9; }
if [ "$WR_SCHED" = 1 ]; then
  schedon | tee "$B/schedon.txt"; [ ${PIPESTATUS[0]} = 0 ] || { st_ "boot $D: F3 stop (see schedon.txt)"; finish 8; }
fi
dmesg > "$B/dmesg-early.txt" 2>&1
{ ls -l /Library/Logs/DiagnosticReports/*.panic; nvram -p | grep -E "bigsurfxe-guard|bigsurf-gpu-power-guard"; } >> "$B/boot-pre.txt" 2>&1
# console user session
for i in $(seq 1 60); do l=$(locked); case $l in yes|no) break;; esac; sleep 10; done
echo "console $l up $(upt)" > "$B/console.txt"; pw0 > "$B/power-console.txt"; date +%s > "$B/console.t"
WS=$(ws); echo "ws-before $WS up $(upt)" > "$B/wspid.txt"
: > "$B/start-lines.txt"
if [ -n "$WS" ]; then
  for i in $(seq 1 12); do grep -a "pid $WS " "$NVMTL_LOG" 2>/dev/null | grep -a -E 'BigSurfMTLDevice \+load|#123 optimisations|memory model \(#117\)' > "$B/start-lines.txt"
    [ $(grep -c . "$B/start-lines.txt") -ge 3 ] && break; sleep 5; done
fi
cut -c1-300 "$B/start-lines.txt"
if [ -n "$WR_ROUTE" ]; then
  grep -q -E "route=$WR_ROUTE( |$)" "$B/start-lines.txt" || { st_ "boot $D: WindowServer start line has no route=$WR_ROUTE; stopping before the run"; finish 2; }
fi
ls /Library/Logs/DiagnosticReports/ 2>/dev/null | grep -i windowserver > "$B/ips-before.txt"
U0=$(date +%s)
[ "$l" = no ] || { st_ "boot $D: locked at up $(upt) after measured-boot's unlocked start"; finish 4; }
W=$(( $(date +%s) - U0 )); echo "unlocked up $(upt) after ${W}s" >> "$B/console.txt"
UP=$((MB - 30))   # measured-boot: its unlocked reading is at most MB - 30
as_user nohup /usr/bin/caffeinate -d -u -t $(( T_CAFF_END - UP )) > /dev/null 2>&1 < /dev/null &
if [ "$W" -gt 5 ]; then st_ "UNLOCKED: starting in 30 s, hands off (boot $D; the workload runs at up $T_WORKLOAD, about $(( (${T_WORKLOAD%.*} - UP) / 60 + 1 )) min from now, HANDS FREE follows)"
else st_ "boot $D: the automatic login came up unlocked (no unlock needed); hands off the Surface from now until HANDS FREE (workload at up $T_WORKLOAD, about $(( (${T_WORKLOAD%.*} - UP) / 60 + 1 )) min)"; fi
# settle: GUI helper, then the desktop settle (at least SETTLE s after the unlock)
for i in $(seq 1 40); do s=$(g status 2>/dev/null); echo "$s" | grep -q '"ok":true' && break; sleep 3; done
echo "gui $s" | cut -c1-200 >> "$B/boot-pre.txt"
while [ $(upt) -lt $((UP + WR_SETTLE)) ]; do sleep 5; done
# The window lists go to JSON; the host writes their summary lines in place of these markers (no python3 here).
g windows > "$B/windows-at-unlock.json" 2>&1; echo "windows-at-unlock @windows-at-unlock.json" >> "$B/boot-pre.txt"
g windows > "$B/windows-before-run.json" 2>&1; echo "windows-before-run @windows-before-run.json" >> "$B/boot-pre.txt"
echo "up=$(upt)" >> "$B/boot-pre.txt"
state pre-reads; rep pre; fb pre
pw > "$B/power-boot.txt"; sysctl kern.bootargs > "$B/bootargs-running.txt"
grep -o '"BigSurfPowerCPU[0-9]" = "apic=[0-9]* type=[0-9]*\|caps=[0-9a-f]*\|readback=[0-9a-f]*\|applied=[0-9]\|restored=[0-9]\|error=[0-9]*' "$B/power-boot.txt" | paste - - - - - - > "$B/hwp.txt"
if grep -q -E 'error=[1-9]|restored=1|applied=0' "$B/hwp.txt" || grep -q 'RESET required' "$B/power-boot.txt"; then st_ "boot $D: HWP error or rollback before the workload; workload skipped"; finish 6; fi
nohup bash "$X/mid-clock.sh" "$P" > "$O/a1mid.out" 2>&1 < /dev/null &
as_user "$SETMODE" list > "$B/modes.txt" 2>&1
as_user system_profiler SPDisplaysDataType > "$B/spdisplays.txt" 2>&1
cat $SPOOL_GLOB > "$B/route-before.txt" 2>&1
sysctl -b debug.bigsurfxe_uapi_stats > "$B/xe-before.bin"
echo "up before run007 $(upt)" >> "$B/wspid.txt"
# Re-read lock state right before run007: autoLoginUserScreenLocked can engage between unlock and workload start.
l=$(locked); s=$(g status 2>/dev/null)
echo "before-run007 up $(upt) locked=$l $(echo "$s" | grep -o -E '"(locked|frontmost)":("[^"]*"|[a-z]+)' | tr '\n' ' ')" >> "$B/console.txt"
if [ "$l" != no ] || echo "$s" | grep -q -E '"locked":true|"frontmost":"loginwindow"'; then
  printf '{"ok":false,"error":"the session locked after the unlock (lock shield up at up %s, before run007)"}\n' "$(upt)" > "$B/workload-reply.json"
  st_ "boot $D: the session locked after the unlock (lock shield up before run007); workload not started"; finish 4
fi
U7=$(upt); [ "$U7" -gt "$T_LATEST_RUN" ] && { st_ "boot $D: up $U7 > $T_LATEST_RUN before run007 (window N=$N); workload not started"; finish 5; }
echo "boot 2 up=$U7 uuid=$(sysctl -n kern.bootsessionuuid) N=$N" | tee "$B/boot.txt"
bash "$X/run007.sh" "$P" > "$O/run007.out" 2>&1 < /dev/null
for i in $(seq 1 30); do grep -q "all done" "$O/a1mid/t.txt" && grep -q "all done" "$O/cpuclk/t.txt" && grep -q "all done" "$O/gtfreq/t.txt" && break; sleep 5; done
pw > "$B/power-end.txt"
cat $SPOOL_GLOB > "$B/route-after.txt" 2>&1
sysctl -b debug.bigsurfxe_uapi_stats > "$B/xe-end.bin"
echo "ws-end $(ws) up $(upt)" >> "$B/wspid.txt"
state end-reads; rep end; fb end
ls /Library/Logs/DiagnosticReports/ 2>/dev/null | grep -i windowserver > "$B/ips-after.txt"
echo done
finish 0
