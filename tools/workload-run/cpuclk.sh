#!/bin/bash
# cpuclk.sh PARAMS: on the Surface, started by mid-clock.sh, in a boot with -bsp-telemetry.
# Polls BigSurfPower's per-CPU APERF/MPERF/TSC samples from the IORegistry root every WR_POLL_INTERVAL s
# (default 0.25 s) from T_POLL_START to T_POLL_END (defaults W-6..W+67, W = workload launch), plus the per-CPU
# HWP state once before and once after. Base system only: bash, perl, ioreg, grep, sleep, sysctl. Read-only.
# Output: /Users/Shared/workload-run/cpuclk/power.txt and t.txt (or WR_OUT/cpuclk).
P=${1:?PARAMS}; . "$P"
O=${WR_OUT:-/Users/Shared/workload-run}/cpuclk; mkdir -p "$O"; : > "$O/power.txt"; : > "$O/t.txt"
bt=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
if [ -z "$bt" ]; then
  if [ -n "${SURFACE_DOUBLE_ROOT:-}" ]; then bt=$(date +%s); else echo "kern.boottime read came back empty" >&2; exit 1; fi
fi
now() { perl -MTime::HiRes=time -e "printf '%.3f', time-$bt"; }
until_up() { perl -MTime::HiRes=time,sleep -e "my \$d=$1-(time-$bt); sleep(\$d) if \$d>0"; }
state() { echo "== state $1 up $(now)" >> "$O/power.txt"
          ioreg -l -d1 -w0 | grep -E '"BigSurfPower(CPU[0-9]+|Package)?"' >> "$O/power.txt"; }
until_up "$T_POLL_START"; echo "poll start $(now)" >> "$O/t.txt"
state before
n=0
while perl -MTime::HiRes=time -e "exit((time-$bt) < $T_POLL_END ? 0 : 1)"; do
  echo "== poll $n up $(now)" >> "$O/power.txt"
  ioreg -l -d1 -w0 | grep -E '"BigSurfPowerSample[0-9]+"' >> "$O/power.txt"
  n=$((n+1)); sleep "${WR_POLL_INTERVAL:-0.25}"
done
echo "poll end $(now) polls $n" >> "$O/t.txt"
state after
chmod -R a+rX "$O"; echo "all done $(now)" >> "$O/t.txt"
