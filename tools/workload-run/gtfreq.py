#!/usr/bin/python3 -I
"""gtfreq.py PARAMS: root, on the Surface, started by mid-clock.sh beside cpuclk.sh.

Polls BigSurfXe's debug.bigsurfxe_gt_freq (one 56-byte record of GT 0's frequency per read: mach_absolute_time,
act, requested, RPn/RPe/RP0, SLPC min/max, throttle reasons, C state; GtFreqRecord in
kexts/BigSurfXe/glue/xnu/service/ServiceSysctl.cpp) every WR_GTFREQ_INTERVAL s from T_POLL_START to T_POLL_END, so
tools/gt-freq.py can lay the GT clock over the workload's animations. The records are kept in memory and written once
at the end; nothing is written while the workload runs. Each read wakes GT 0 out of RC6 for its forcewake, which only
matters while RC6 is on (the display-sleep standby), not during the workload.

Output: WR_OUT/gtfreq/samples.bin (the records back to back) and t.txt ("poll start", "poll end ... polls N errors E
errno X", "all done"). WR_GTFREQ_INTERVAL 0 writes t.txt with "gtfreq: off". A kext without the sysctl answers
ENOENT: after 50 failed reads in a row and no good one the poller stops and says so in t.txt.
"""
import ctypes
import os
import shlex
import subprocess
import sys
import time

RECORD = 56
NAME = b'debug.bigsurfxe_gt_freq'


def params(path):
    v = {}
    for line in open(path):
        line = line.strip()
        if '=' in line and not line.startswith('#'):
            k, _, val = line.partition('=')
            v[k] = ' '.join(shlex.split(val))
    return v


def boottime():
    # As cpuclk.sh: up seconds are wall time minus kern.boottime, the clock every workload step schedules on.
    out = subprocess.run(['sysctl', '-n', 'kern.boottime'], capture_output=True, text=True).stdout
    try:
        return float(out.split('sec =')[1].split(',')[0])
    except (IndexError, ValueError):
        if os.environ.get('SURFACE_DOUBLE_ROOT'):
            return time.time()
        sys.exit('kern.boottime read came back empty')


def main():
    p = params(sys.argv[1])
    out = os.path.join(p.get('WR_OUT') or os.environ.get('WR_OUT') or '/Users/Shared/workload-run', 'gtfreq')
    os.makedirs(out, exist_ok=True)
    t = open(os.path.join(out, 't.txt'), 'w', buffering=1)
    interval = float(p.get('WR_GTFREQ_INTERVAL', '0.002'))
    bt = boottime()
    up = lambda: time.time() - bt
    if interval <= 0:
        t.write('gtfreq: off\nall done %.3f\n' % up())
        return
    start, end = float(p['T_POLL_START']), float(p['T_POLL_END'])
    libc = ctypes.CDLL('/usr/lib/libSystem.B.dylib', use_errno=True)
    mib = (ctypes.c_int * 8)()
    miblen = ctypes.c_size_t(8)
    have_mib = libc.sysctlnametomib(NAME, mib, ctypes.byref(miblen)) == 0
    buf = ctypes.create_string_buffer(RECORD)
    size = ctypes.c_size_t()
    data = bytearray()
    polls = errors = good = 0
    first_errno = 0
    d = start - up()
    if d > 0:
        time.sleep(d)
    t.write('poll start %.3f interval %g mib %d\n' % (up(), interval, int(have_mib)))
    due = time.monotonic()
    while up() < end:
        size.value = RECORD
        if have_mib:
            rc = libc.sysctl(mib, miblen.value, buf, ctypes.byref(size), None, 0)
        else:
            rc = -1
            ctypes.set_errno(2)  # ENOENT: no such sysctl in this kext
        polls += 1
        if rc == 0 and size.value == RECORD:
            data += buf.raw
            good += 1
        else:
            errors += 1
            first_errno = first_errno or ctypes.get_errno() or -1
            if good == 0 and errors >= 50:
                t.write('gtfreq: unavailable errno %d\n' % first_errno)
                break
        # Absolute schedule; after a stall (a preempted poller) the next read is due one interval from now, not
        # a burst of the missed ones.
        due += interval
        now = time.monotonic()
        if due < now:
            due = now + interval
        time.sleep(due - now)
    with open(os.path.join(out, 'samples.bin'), 'wb') as f:
        f.write(bytes(data))
    t.write('poll end %.3f polls %d errors %d errno %d\n' % (up(), polls, errors, first_errno))
    os.chmod(out, 0o755)
    for name in os.listdir(out):
        os.chmod(os.path.join(out, name), 0o644)
    t.write('all done %.3f\n' % up())


if __name__ == '__main__':
    main()
