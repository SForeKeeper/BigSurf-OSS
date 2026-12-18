#!/bin/bash
# mid-clock.sh PARAMS: root, on the Surface, started by protocol.sh before the workload.
# Captures scheduler ktrace, display report reads, flip/cursor/vblank dumps, and starts cpuclk.sh and gtfreq.py.
# No WindowServer `sample` (a 1 ms sampler interrupts the thread whose clock is measured). Read-only on the system;
# output only in /Users/Shared/workload-run/{a1mid,cpuclk,gtfreq,trace.ktrace} (or WR_OUT).
P=${1:?PARAMS}; . "$P"
W=${WR_OUT:-/Users/Shared/workload-run}; O=$W/a1mid; KT=$W/trace.ktrace; mkdir -p "$O"; rm -f "$KT"
bt=$(sysctl -n kern.boottime 2>/dev/null | sed -E 's/^\{ sec = ([0-9]+),.*/\1/')
if [ -z "$bt" ]; then
  if [ -n "${SURFACE_DOUBLE_ROOT:-}" ]; then bt=$(date +%s); else echo "kern.boottime read came back empty" >&2; exit 1; fi
fi
now() { perl -MTime::HiRes=time -e "printf '%.3f', time-$bt"; }
until_up() { perl -MTime::HiRes=time,sleep -e "my \$d=$1-(time-$bt); sleep(\$d) if \$d>0"; }
rd() { until_up "$1"; echo "$2 start $(now)" >> "$O/t.txt"; sysctl debug.bigsurfxe_display_report=1 > /dev/null
       ioreg -l -w0 -r -c BigSurfXe | grep BigSurfXeDisplay > "$O/$2.txt"; sysctl -n kern.bigsurf_watchdog.status > "$O/$2.wd.txt"
       echo "$2 end $(now)" >> "$O/t.txt"; }
if [ "${WR_CPUCLK:-1}" = 1 ]; then
    (bash "$(dirname "$P")/cpuclk.sh" "$P" > "$W/cpuclk.out" 2>&1) &
else
    mkdir -p "$W/cpuclk"
    echo "cpuclk: off" > "$W/cpuclk/t.txt"
    echo "all done $(now)" >> "$W/cpuclk/t.txt"
fi
# The GT clock poller (gtfreq.py) runs over the same window as the CPU clock polls; it writes gtfreq/t.txt itself,
# "gtfreq: off" included.
(/usr/bin/python3 -I "$(dirname "$P")/gtfreq.py" "$P" > "$W/gtfreq.out" 2>&1) &
if [ "${WR_KTRACE:-1}" = 1 ]; then
    # A shifted trace can start after the first report. Keep both schedules independent.
    (
        until_up "$T_KTRACE"
        echo "ktrace start $(now)" >> "$O/t.txt"
        ktrace dump -f S0x0140,C0x07 -T "$KTRACE_FOR" "$KT" > "$O/ktrace.out" 2>&1
        echo "ktrace end $(now) rc $?" >> "$O/t.txt"
    ) &
else
    echo "ktrace: off" >> "$O/t.txt"
fi
rd "$T_READ_FIRST" first; rd "$T_READ_END" end
sysctl -b debug.bigsurfxe_display_flips > "$O/flips-end.bin"; flips_rc=$?; echo "flips $(now) rc $flips_rc" >> "$O/t.txt"
sysctl -b debug.bigsurfxe_cursor_times > "$O/cursor-times.bin"
cursor_rc=$?
echo "cursor-times $(now) rc $cursor_rc" >> "$O/t.txt"
until_up "$T_VBLANK"; sysctl debug.bigsurfxe_display_vblank_sample=1000 > "$O/vblank-sample.txt" 2>&1
sysctl -b debug.bigsurfxe_display_vblanks > "$O/vblanks-workload-rate.bin"; vblanks_rc=$?; echo "vblanks $(now) rc $vblanks_rc" >> "$O/t.txt"
wait; chmod -R a+rX "$O"; chmod 644 "$KT" 2>/dev/null; echo "all done $(now)" >> "$O/t.txt"
