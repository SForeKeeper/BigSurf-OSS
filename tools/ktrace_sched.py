"""Decoding of `ktrace dump` scheduler captures (DBG_MACH_SCHED, S0x0140), shared by frame-budget.py and
sched-report.py. Load it with importlib from the tool's directory (the tools run under python3 -I).

A .ktrace file is decoded by the system's `ktrace trace -t -R`; any other file is read as that command's text
output. One text line is: abstime, delta, debug-id name, arg1-arg4 (hex), thread-id (hex), cpu ("0(AP)"),
process-name(pid). The thread, cpu and process columns name the thread running when the event was recorded.
"""
import re
import subprocess

LINE = re.compile(r'^(\d+)\s+\S+\s+(\S+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+([0-9a-f]+)'
                  r'\s+(\d+)\S*\s+(.*)\((\d+)\)\s*$')
# xnu sched_prim.c thread_invoke: MACH_SCHED and MACH_STKHANDOFF are recorded by the outgoing thread on the CPU
# that switches; arg2 = the incoming thread, arg3 = the outgoing thread's sched_pri, arg4 = the incoming one's.
SWITCH = ('MACH_SCHED', 'MACH_STKHANDOFF')


def events(lines):
    """Text lines -> (abstime, name, arg1, arg2, arg3, arg4, thread, cpu, process, pid). The four args are hex
    strings (decoded by the caller when it needs them); lines that are not events are skipped."""
    for line in lines:
        m = LINE.match(line)
        if m:
            g = m.groups()
            yield (int(g[0]), g[1], g[2], g[3], g[4], g[5], int(g[6], 16), int(g[7]), g[8].strip(), int(g[9]))


def lines(path, strict=False):
    """A .ktrace file is decoded by the system's ktrace; anything else is read as its text output.
    strict=True rejects an unsuccessful decoder exit instead of accepting a partial inventory."""
    path = str(path)
    with open(path, 'rb') as f:
        head = f.read(64)
    if path.endswith('.ktrace') or not head[:1].isascii() or b'\0' in head:
        p = subprocess.Popen(['ktrace', 'trace', '-t', '-R', path], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             text=True, errors='replace')
        try:
            yield from p.stdout
        finally:
            p.stdout.close(); p.wait()
        if strict and p.returncode:
            raise RuntimeError('ktrace decoder failed (exit %s): %s' % (p.returncode, path))
    else:
        with open(path, 'r', errors='replace') as f:
            yield from f


class Waits:
    """Run-queue waits. A wait opens at MACH_MKRUNNABLE (arg1 = the thread; arg2 = its sched_pri, kept as the
    wait's `pri`) and closes at the next MACH_SCHED or MACH_STKHANDOFF that switches to it. A runnable thread seen
    running (as the event's thread) without a switch record is counted in `unclosed` and its wait is not
    measured."""

    def __init__(self):
        self.pending, self.unclosed = {}, 0

    def feed(self, t, name, a1, a2, thread):
        """One event; returns (tid, runnable time, on-core time, pri at wake) when it closes a wait."""
        if thread in self.pending:
            del self.pending[thread]; self.unclosed += 1
        if name == 'MACH_MKRUNNABLE':
            tid = int(a1, 16)
            if tid not in self.pending:
                self.pending[tid] = (t, int(a2, 16))
        elif name in SWITCH:
            tid = int(a2, 16)
            w = self.pending.pop(tid, None)
            if w is not None:
                return tid, w[0], t, w[1]
        return None


class OnCore:
    """On-core intervals. A MACH_SCHED or MACH_STKHANDOFF on a CPU ends the interval of the thread that CPU last
    switched to and starts one for the incoming thread (arg2); a CPU's first switch has no interval before it."""

    def __init__(self):
        self.current = {}

    def feed(self, t, name, a2, cpu):
        """One event; returns (tid, cpu, start, end) when it closes an interval."""
        if name not in SWITCH:
            return None
        prev = self.current.get(cpu)
        self.current[cpu] = (int(a2, 16), t)
        if prev is not None:
            return prev[0], cpu, prev[1], t
        return None
