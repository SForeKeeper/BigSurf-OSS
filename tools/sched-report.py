#!/usr/bin/env python3
"""Compute placement metrics M1-M6 from one recorded scheduler session (#116). Run with -I.

  sched-report.py reduce SESSION [--out DIR] [--rings F ...] [--stats F ...]
      SESSION is a directory written by tools/sched-record.py record. Prints a Markdown table and writes
      DIR/report.json (default SESSION/report.json) and DIR/report.md.
  sched-report.py compare A B [--out DIR]
      A and B are session directories or report.json files (for example the stock baseline and enforce); prints
      both side by side with B - A.
  sched-report.py chosen RINGS... --tid TID [--workload workload.jsonl] [--ktrace trace.ktrace]
      #463 S4a: of TID's H1 placements, the share that ran on the core H1 chose (paired with the thread's next
      placement across all rings, whose hint is its last core), the misses by where it ran, and its most-used core;
      per workload phase with --workload (frame-budget's phase windows), else over the whole ring file.

Inputs found in SESSION (a missing one makes its metrics "not measured" with the file named):
  trace.ktrace (or ktrace.txt)  `ktrace dump` S0x0140: on-core intervals, wake-ups, priorities      M1-M4
  snapshot.csv                   50 Hz kern.bigsurf_sched.snapshot: perfcontrol class of the running thread
  energy.txt                     MSR 0x611/0x606 at 1 Hz                                            M5 package
  power-front.txt                SAMPowerSource Voltage/Amperage/ExternalConnected at 1 Hz         M5 battery
  trace*.csv, rings*.csv         kext ring records (`bigsurf-sched trace-all`, or per-CPU `trace`)  classes, M4, M6
  stats*.txt                     `bigsurf-sched stats` dumps (any order; ordered by their counters)  M4 leaves, M6

Thread classes are the kext's (Policy.hpp classify): pass-through, interactive, default, utility, background.
A thread in the trace gets, in this order: idle (it records MACH_IDLE; its time is idle CPU time); pass-through
if it belongs to kernel_task (perfcontrol KERNEL) or, per on-core interval, if it was switched in with
sched_pri >= 97; the majority class of its kext ring records (tid low 32 bits); classFromBasePri of the majority
base_pri of its MACH_SCHED_CHANGE_PRIORITY events (arg2 = base_pri). For both, an on-core interval switched in
after such an event with a base_pri of 0..63 takes the class of the base_pri in effect then (the kext classifies each decision by the current base_pri:
a daemon thread whose QoS drops to background is background at that instant); classFromPerfcontrol of the majority
perfcontrol class of the snapshot samples taken while it ran on that CPU at the sched_pri the snapshot shows.
Anything else is unclassified; its share of on-core time is reported.
"""
import argparse
import bisect
import collections
import hashlib
import importlib.util
import json
import math
import os
import pathlib
import re
import statistics
import struct
import sys
import tempfile

_spec = importlib.util.spec_from_file_location('ktrace_sched', pathlib.Path(__file__).with_name('ktrace_sched.py'))
kts = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(kts)

CLASSES = ['interactive', 'default', 'utility', 'background', 'pass-through']
RANK = {'pass-through': 5, 'interactive': 4, 'default': 3, 'utility': 2, 'background': 1}  # Policy.hpp rank()
P_CPUS, CPUS = 4, 8                      # P = CPUs 0-3, E = CPUs 4-7 (layout B)
REALTIME_PRI = 97                        # BASEPRI_RTQUEUES, Policy.hpp RealtimePri
BLOCK_NS = 10_000_000                    # stage 3: threads that block at least every 10 ms
MOVES_LIMIT = 20.0                       # M4: no thread above 20 moves/s
RUNNING = 6                              # processor_t state PROCESSOR_RUNNING in the snapshot
REC = struct.Struct('<qBQhh')            # switch record: time, cpu, incoming thread, its sched_pri, its base_pri (-1)
REPRI = 0x80                             # cpu flag: not a switch, the running thread's priority changed
NS = 1e9


def class_from_base_pri(b):
    if b < 0 or b > 63:
        return 'pass-through'
    return 'interactive' if b >= 32 else 'default' if b >= 21 else 'utility' if b >= 5 else 'background'


def class_from_perfctl(c):
    return {4: 'background', 5: 'utility', 6: 'default', 7: 'interactive', 8: 'interactive',
            9: 'interactive'}.get(c, 'pass-through')


def ring_class(name):
    return 'pass-through' if name == 'pass' else name if name in RANK else None


def cluster(cpu):
    return 'P' if cpu < P_CPUS else 'E'


def pct(values, q):
    """Nearest rank on sorted values."""
    if not values:
        return None
    return values[min(len(values) - 1, max(0, math.ceil(q / 100 * len(values)) - 1))]


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 22), b''):
            h.update(block)
    return h.hexdigest()


def not_measured(*why):
    return {'measured': False, 'missing': '; '.join(why)}


# ---------------------------------------------------------------- inputs

def find_inputs(session, rings=(), stats=()):
    s = pathlib.Path(session)
    pick = lambda *names: next((s / n for n in names if (s / n).is_file()), None)
    found = {'ktrace': pick('trace.ktrace', 'ktrace.txt'), 'snapshot': pick('snapshot.csv'),
             'energy': pick('energy.txt'), 'power': pick('power-front.txt'), 'status': pick('status-before.txt')}
    ring_files = [pathlib.Path(p) for p in rings] or sorted(
        p for p in s.glob('*.csv') if (p.name.startswith('trace') or p.name.startswith('rings')) and ring_header(p))
    stat_files = [pathlib.Path(p) for p in stats] or sorted(s.glob('stats*.txt'))
    return found, ring_files, stat_files


def ring_header(path):
    with open(path, errors='replace') as f:
        for line in f:
            if not line.startswith('#'):
                return line.strip().split(',') if 'tid' in line and 'class' in line else None
    return None


def read_snapshot(path):
    out = []
    with open(path, errors='replace') as f:
        for line in f:
            p = line.strip().split(',')
            if len(p) >= 5 and p[0].isdigit():
                out.append((int(p[0]), int(p[1]), int(p[2]), int(p[3]), int(p[4])))
    out.sort()
    return out


def read_rings(paths):
    """Kext ring records: per tid (low 32 bits) the class counts; per kind and class the records and how many of
    a (shadow: stock CPU; place: hint) and b (shadow: policy CPU; place: returned CPU) are P cores; decision time
    (stage 2 `ns`, stage 3 `ticks`)."""
    by_tid = collections.defaultdict(collections.Counter)
    kinds = collections.defaultdict(lambda: {'records': 0, 'a_on_P': 0, 'b_on_P': 0})
    times, unit, count, span, leave_us = [], None, 0, [None, None], []
    place_us = collections.defaultdict(list)
    for path in paths:
        header = ring_header(path)
        if not header:
            continue
        col = {n: i for i, n in enumerate(header)}
        a, b = ('a_cpu', 'b_cpu') if 'a_cpu' in col else ('stock_cpu', 'policy_cpu')
        tcol = 'ticks' if 'ticks' in col else 'ns'
        unit = unit or ('TSC ticks' if tcol == 'ticks' else 'ns')
        with open(path, errors='replace') as f:
            for line in f:
                p = line.strip().split(',')
                if len(p) != len(header) or not p[col['tid']].isdigit():
                    continue
                count += 1
                cls = ring_class(p[col['class']])
                kind = p[col['kind']] if 'kind' in col else 'shadow'
                if cls:
                    by_tid[int(p[col['tid']])][cls] += 1
                k = kinds[(kind, cls or p[col['class']])]
                k['records'] += 1
                k['a_on_P'] += 0 <= int(p[col[a]]) < P_CPUS
                k['b_on_P'] += 0 <= int(p[col[b]]) < P_CPUS
                times.append(int(p[col[tcol]]))
                if kind == 'leave' and 'time_us' in col:
                    leave_us.append(int(p[col['time_us']]))
                elif kind == 'place' and 'time_us' in col:
                    place_us[int(p[col['tid']])].append(int(p[col['time_us']]))
    times.sort()
    return {'by_tid': by_tid, 'kinds': kinds, 'times': times, 'unit': unit, 'records': count, 'leave_us': leave_us,
            'place_us': place_us}


STAT_PHASE = re.compile(r'^(shadow|enforce) \(.*\): decisions=(\d+)')
# Stage 4 (BigSurfSched-006): `H2 avoid: ... since_load_ms=T`, `H2 enforce (forced leaves): decisions=N leaves=L ...`
# and, under each H2 phase, `H2 cost per decision: mean X ns max Y ns`.
STAT_H2 = re.compile(r'^H2 (shadow|enforce) \(.*\): decisions=(\d+) leaves=(\d+)')
STAT_H2_TIME = re.compile(r'^H2 cost per decision: mean ([\d.]+) ns max ([\d.]+) ns')
STAT_TIME = re.compile(r'time per decision: mean ([\d.]+) ns max ([\d.]+) ns(?: over (\d+) decisions)?'
                       r'(?:; (.*) mean ([\d.]+) ns)?')


def read_stats(path):
    """One `bigsurf-sched stats` dump -> {'calls', 'trace_keep', phase: {decisions, mean, max, stock, stock_mean}}.
    Stage 2 printed one phase (`shadow:` header, `over N decisions`); stage 3 prints `shadow (...)` and
    `enforce (...)` sections."""
    out, phase, h2 = {'phases': {}, 'h2': {}}, None, None
    with open(path, errors='replace') as f:
        text = f.read().splitlines()
    for line in text:
        s = line.strip()
        m = re.search(r'^H2 avoid: .*\bsince_load_ms=(\d+)', s)
        if m:
            out['since_load_ms'] = int(m.group(1))
        m = STAT_H2.match(s)
        if m:
            h2 = m.group(1)
            out['h2'][h2] = {'decisions': int(m.group(2)), 'leaves': int(m.group(3))}
            continue
        m = STAT_H2_TIME.match(s)
        if m and h2:
            out['h2'][h2]['mean_ns'], out['h2'][h2]['max_ns'] = float(m.group(1)), float(m.group(2))
            continue
        m = re.search(r'\bcalls=(\d+)', s)
        if m and 'calls' not in out:
            out['calls'] = int(m.group(1))
        m = re.search(r'\btrace=1/(\d+)', s)
        if m:
            out['trace_keep'] = int(m.group(1))
        m = STAT_PHASE.match(s)
        if m:
            phase = m.group(1)
            out['phases'][phase] = {'decisions': int(m.group(2))}
            continue
        m = STAT_TIME.search(s)
        if m:
            if m.group(3) is not None:            # stage 2
                phase = 'shadow'
                out['phases'][phase] = {'decisions': int(m.group(3))}
            if phase:
                d = out['phases'][phase]
                d['mean_ns'], d['max_ns'] = float(m.group(1)), float(m.group(2))
                if m.group(5) is not None:
                    d['stock'], d['stock_mean_ns'] = m.group(4), float(m.group(5))
    return out if out['phases'] else None


def read_energy(path):
    samples = []
    with open(path, errors='replace') as f:
        text = f.read().splitlines()
    for line in text:
        m = re.match(r'time_ns=(\d+) msr606=(0x[0-9a-f]+) msr611=(0x[0-9a-f]+)', line.strip())
        if m:
            samples.append((int(m.group(1)), int(m.group(2), 16), int(m.group(3), 16)))
    return samples


def read_power(path):
    """power-front.txt: an epoch-seconds line, then ioreg `"Key" = value` lines -> [(t, V, mA, on AC)]."""
    out, cur = [], None
    def flush():
        if cur and 'Voltage' in cur and 'Amperage' in cur:
            a = cur['Amperage']
            a = a - (1 << 64) if a >= 1 << 63 else a
            out.append((cur['t'], cur['Voltage'] / 1000, a, cur.get('ExternalConnected')))
    with open(path, errors='replace') as f:
        text = f.read().splitlines()
    for line in text:
        s = line.strip()
        if s.isdigit():
            flush(); cur = {'t': int(s)}
            continue
        m = re.search(r'"(Voltage|Amperage|ExternalConnected)" = (\S+)', s)
        if m and cur is not None:
            v = m.group(2)
            cur[m.group(1)] = v == 'Yes' if m.group(1) == 'ExternalConnected' else int(v)
    flush()
    return out


# ---------------------------------------------------------------- pass 1: decode, write switches

class Decode:
    """Pass 1 over the ktrace events. Writes every switch (time, cpu, incoming thread, its sched_pri) to `out`
    and collects what classifying needs: owners, idle threads, base_pri, snapshot votes; and per thread the
    wake-ups (M1), cross-cluster moves (M4) and the longest on-core time between two wake-ups (stage 3's
    "blocks at least every 10 ms")."""

    def __init__(self, out, snapshot=()):
        self.out = out
        self.waits, self.wake = kts.Waits(), []
        self.owner, self.idle = {}, set()
        self.base_pri = collections.defaultdict(collections.Counter)
        self.votes = collections.defaultdict(collections.Counter)
        self.snap, self.si = snapshot, 0
        self.snap_used = self.snap_agree = 0
        self.cur = {}                            # cpu -> [tid, switched in at]
        self.pri = {}                            # tid -> last sched_pri seen
        self.base_now = {}                       # tid -> base_pri of its last MACH_SCHED_CHANGE_PRIORITY
        self.cluster, self.moves = {}, collections.Counter()
        self.burst, self.max_burst = collections.Counter(), {}
        self.first = self.last = None
        self.switches = self.backwards = 0

    def feed(self, ev):
        t, name, a1, a2, a3, a4, thread, cpu, proc, pid = ev
        if self.first is None:
            self.first = t
        if self.last is not None and t < self.last:
            self.backwards += 1
        self.last = max(t, self.last or t)
        while self.si < len(self.snap) and self.snap[self.si][0] <= t:
            self.sample(self.snap[self.si]); self.si += 1
        self.owner[thread] = (proc, pid)
        w = self.waits.feed(t, name, a1, a2, thread)
        if w:
            self.wake.append(w)
        if name in kts.SWITCH:
            new, pri = int(a2, 16), int(a4, 16)
            c = self.cur.get(cpu)
            if c:
                self.burst[c[0]] += t - c[1]
            self.cur[cpu] = [new, t]
            self.pri[new] = pri
            cl = cluster(cpu)
            if self.cluster.get(new, cl) != cl:
                self.moves[new] += 1
            self.cluster[new] = cl
            self.out.write(REC.pack(t, cpu, new, pri, self.base_now.get(new, -1)))
            self.switches += 1
        elif name == 'MACH_MKRUNNABLE':
            tid = int(a1, 16)
            self.end_burst(tid)
        elif name == 'MACH_IDLE':
            self.idle.add(thread)
        elif name == 'MACH_SCHED_CHANGE_PRIORITY':   # arg1 thread, arg2 base_pri, arg3 sched_pri
            tid = int(a1, 16)
            self.base_pri[tid][int(a2, 16)] += 1
            self.base_now[tid] = int(a2, 16)
            self.pri[tid] = int(a3, 16)
            # The thread is on core: replay re-classes its interval from here (REPRI), as the kext's next H2
            # decision for it uses this base_pri. Round A quiet: ModelCatalogAgent switched onto an E core at 37 and
            # dropped to base 4 7 us later; the record counted it as interactive on E for 17.4 ms.
            for c, cur in self.cur.items():
                if cur[0] == tid:
                    self.out.write(REC.pack(t, c | REPRI, tid, int(a3, 16), int(a2, 16)))
                    break

    def end_burst(self, tid):
        b = self.burst.pop(tid, 0)
        if b > self.max_burst.get(tid, -1):
            self.max_burst[tid] = b

    def sample(self, s):
        _t, cpu, state, cur_pri, perfctl = s
        c = self.cur.get(cpu)
        if state != RUNNING or not c or c[0] in self.idle:
            return
        self.snap_used += 1
        if self.pri.get(c[0]) == cur_pri:      # the snapshot saw the thread the trace has on that CPU
            self.snap_agree += 1
            self.votes[c[0]][perfctl] += 1

    def finish(self):
        for cpu, (tid, t0) in self.cur.items():
            self.burst[tid] += self.last - t0
        for tid in list(self.burst):
            self.end_burst(tid)


class Classes:
    def __init__(self, d, rings):
        self.d, self.ring = d, rings['by_tid'] if rings else {}
        self.memo = {}

    def of(self, tid):
        """tid -> (class or 'idle' or 'unclassified', source)."""
        r = self.memo.get(tid)
        if r is None:
            r = self.memo[tid] = self._of(tid)
        return r

    def _of(self, tid):
        d = self.d
        if tid in d.idle:
            return 'idle', 'idle'
        if d.owner.get(tid, (None, None))[1] == 0:
            return 'pass-through', 'kernel_task'
        r = self.ring.get(tid & 0xffffffff)
        if r:
            return r.most_common(1)[0][0], 'kext trace'
        b = d.base_pri.get(tid)
        if b:
            return class_from_base_pri(b.most_common(1)[0][0]), 'base_pri'
        v = d.votes.get(tid)
        if v:
            return class_from_perfctl(v.most_common(1)[0][0]), 'snapshot'
        return 'unclassified', 'unclassified'

    def at(self, tid, pri, base=-1):
        if pri >= REALTIME_PRI and tid not in self.d.idle:
            return 'pass-through', 'realtime'
        r = self.of(tid)
        # The kext classifies each decision by the base_pri in effect (Policy.hpp classify), so an interval
        # switched in after a MACH_SCHED_CHANGE_PRIORITY takes that base_pri's class whatever the thread's majority
        # is. Run J idle: 1.56 s of the 1.78 s 'interactive on E' were threads at base_pri 31, 20 or 4 at that
        # moment (opendirectoryd, bigsurf-btusb, BigSurfWiFi: 31/37 QoS overrides) whose majority was interactive.
        # A base_pri above 63 keeps the trace class: the kext maps WindowServer's fixed 79 to interactive (aboveUI).
        if 0 <= base <= 63 and r[1] in ('base_pri', 'kext trace'):
            return class_from_base_pri(base), r[1]
        return r


# ---------------------------------------------------------------- pass 2: replay the switches

def replay(f, classes, end):
    """Per segment between two switches: on-core time per class and cluster; M2's rule (a class's time on P,
    plus its time on E while a P core was idle or ran a lower class); M3's rule (time on E, plus time on P while
    an E core was idle); per interactive thread the same M2 sums."""
    state = [None] * CPUS                 # (class, tid) of the running thread; None = not seen yet
    on = collections.defaultdict(lambda: {'P': 0, 'E': 0})
    m2 = collections.defaultdict(lambda: [0, 0])   # class -> [on P, counted]
    m3 = collections.defaultdict(lambda: [0, 0])   # class -> [on E, counted]
    m2_tid = collections.defaultdict(lambda: [0, 0])
    source, ran = collections.Counter(), collections.defaultdict(set)
    # #463's 5 ms records, passively: a P core switching to its idle thread while an interactive thread runs on an
    # E core opens a record for that E core; the E core's next switch closes it (the thread moved, blocked or
    # was preempted). A record is dropped when no P core is idle any more (the idle capacity it waited for went to
    # another thread first; H2 leaves only for an idle core) or when its thread stops being interactive on core.
    # Round A quiet: a bluetoothd record ran 9.1 ms because P3 was retaken 9 us after it idled; the thread left
    # 3 us after the next P core idled.
    pending, idle_left, slow = {}, [], []

    def close(e, t, why):
        t0, sub, sub_src, sub_pri, since = pending.pop(e)
        if why == 'left' or t - t0 > 5_000_000:   # a cancelled record already past 5 ms is a miss all the same
            idle_left.append(t - t0)
        if t - t0 > 5_000_000:
            slow.append({'t_ns': t0, 'ms': (t - t0) / 1e6, 'cpu': e, 'tid': sub, 'class_source': sub_src,
                         'sched_pri': sub_pri[0], 'base_pri': sub_pri[1], 'ended': why, 'since_ns': since})

    sin = [0] * CPUS                      # switch-in time of the running thread
    spri = [(-1, -1)] * CPUS             # (sched_pri, base_pri or -1) of the running thread at switch-in or change
    tprev = None

    def account(dt):
        p_low, e_idle = 99, False          # lowest class rank on a P core (idle = 0); is an E core idle
        for c in range(CPUS):
            s = state[c]
            if s is None:
                continue
            if c < P_CPUS:
                r = 0 if s[0] == 'idle' else RANK.get(s[0])
                if r is not None and r < p_low:
                    p_low = r
            elif s[0] == 'idle':
                e_idle = True
        for c in range(CPUS):
            s = state[c]
            if s is None or s[0] == 'idle':
                continue
            k, tid, src = s
            cl = 'P' if c < P_CPUS else 'E'
            on[k][cl] += dt
            source[src] += dt
            if k not in RANK:
                continue
            avail = p_low < RANK[k]         # a P core is idle or runs a lower class
            if cl == 'P':
                m2[k][0] += dt; m2[k][1] += dt
                m3[k][1] += dt * e_idle
            else:
                m3[k][0] += dt; m3[k][1] += dt
                if avail:
                    m2[k][1] += dt
            if k == 'interactive':
                t = m2_tid[tid]
                t[0] += dt * (cl == 'P'); t[1] += dt * (cl == 'P' or avail)

    while True:
        b = f.read(REC.size)
        if len(b) < REC.size:
            break
        t, cpu, tid, pri, base = REC.unpack(b)
        if tprev is not None and t > tprev:
            account(t - tprev)
        tprev = t if tprev is None else max(t, tprev)
        if cpu & REPRI:
            cpu &= ~REPRI
            if state[cpu] and state[cpu][1] == tid and state[cpu][0] != 'idle':
                k, src = classes.at(tid, pri, base)
                state[cpu] = (k, tid, src)
                spri[cpu] = (pri, base)
                if k != 'interactive' and cpu in pending:
                    close(cpu, t, 'class')
            continue
        k, src = classes.at(tid, pri, base)
        if cpu in pending:
            close(cpu, t, 'left')
        if k == 'idle' and cpu < P_CPUS and not (state[cpu] and state[cpu][0] == 'idle'):
            for e in range(P_CPUS, CPUS):
                if state[e] and state[e][0] == 'interactive' and e not in pending:
                    pending[e] = (t, state[e][1], state[e][2], spri[e], sin[e])
        state[cpu] = (k, tid, src)
        spri[cpu] = (pri, base)
        sin[cpu] = t
        if pending and cpu < P_CPUS and k != 'idle' and not any(s and s[0] == 'idle' for s in state[:P_CPUS]):
            for e in list(pending):
                close(e, t, 'no idle P')
        if k != 'idle':
            ran[k].add(tid)
    if tprev is not None and end > tprev:
        account(end - tprev)
    return on, m2, m3, m2_tid, source, ran, (idle_left, slow)


# ---------------------------------------------------------------- metrics

def m1(d, classes):
    lat = collections.defaultdict(list)
    threads = collections.defaultdict(set)
    for tid, t0, t1, pri in d.wake:
        k, _ = classes.at(tid, pri)
        if k == 'idle':
            continue
        lat[k].append(t1 - t0); threads[k].add(tid)
    out = {}
    for k in CLASSES + ['unclassified']:
        v = sorted(lat.get(k, []))
        out[k] = {'wakeups': len(v), 'threads': len(threads.get(k, ())),
                  'p50_us': pct(v, 50) / 1e3 if v else None, 'p95_us': pct(v, 95) / 1e3 if v else None,
                  'p99_us': pct(v, 99) / 1e3 if v else None}
    out['unclosed_waits'] = d.waits.unclosed
    return out


def m4(d, classes, seconds, rings, stats):
    rates = {}
    for tid, n in d.moves.items():
        k, _ = classes.of(tid)
        if k != 'idle':
            rates[tid] = (n / seconds, k)
    ran = [tid for tid in d.cluster if classes.of(tid)[0] != 'idle']
    all_rates = sorted(rates.get(tid, (0, None))[0] for tid in ran)
    top = sorted(rates.items(), key=lambda x: -x[1][0])[:5]
    per_class = {}
    for k in CLASSES + ['unclassified']:
        ts = [tid for tid in ran if classes.of(tid)[0] == k]
        per_class[k] = {'threads': len(ts), 'moves_per_s': sum(d.moves[t] for t in ts) / seconds,
                        'max_thread_moves_per_s': max((d.moves[t] / seconds for t in ts), default=0)}
    out = {'threads': len(ran), 'seconds': seconds, 'moves_per_s': sum(d.moves[t] for t in ran) / seconds,
           'median_thread_moves_per_s': statistics.median(all_rates) if all_rates else None,
           'threads_above_limit': sum(r > MOVES_LIMIT for r in all_rates),
           'top': [{'tid': tid, 'process': d.owner.get(tid, ('?', -1))[0], 'pid': d.owner.get(tid, ('?', -1))[1],
                    'class': k, 'moves_per_s': r} for tid, (r, k) in top],
           'per_class': per_class}
    # PLAN-sched.md 4.3 M4 sets "system median below 50 leaves/s": the median over the trace's full seconds of the
    # ring's leave records (times unwrapped to the trace window), scaled by the trace sampling 1/N.
    keep = next((s['trace_keep'] for s in stats if 'trace_keep' in s), None)
    median = None
    if rings and rings.get('leave_us') and keep and d.first is not None:
        lo = d.first / 1000
        n = int(seconds)
        per = collections.Counter()
        for u in rings['leave_us']:
            u += round((lo - u) / WRAP_US) * WRAP_US
            if lo <= u < lo + n * 1e6:
                per[int((u - lo) // 1e6)] += 1
        if n:
            median = {'per_s': statistics.median(per.get(i, 0) * keep for i in range(n)), 'seconds': n, 'keep': keep}
    out['forced_leaves_median'] = median
    # Stage 4: the enforce leave counter of two stats dumps over the time between them (exact, not sampled).
    timed = sorted((s for s in stats if 'enforce' in s.get('h2', {}) and 'since_load_ms' in s),
                   key=lambda s: s['since_load_ms'])
    if len(timed) >= 2 and timed[-1]['since_load_ms'] > timed[0]['since_load_ms']:
        a, b = timed[0], timed[-1]
        n = b['h2']['enforce']['leaves'] - a['h2']['enforce']['leaves']
        sec = (b['since_load_ms'] - a['since_load_ms']) / 1000
        out['forced_leaves'] = {'measured': True, 'per_s': n / sec, 'leaves': n, 'seconds': sec, 'source': 'stats'}
        return out
    leaves = sum(v['records'] for (kind, _), v in rings['kinds'].items() if kind == 'leave') if rings else 0
    if not rings:
        out['forced_leaves'] = not_measured('no kext ring records (trace*.csv) in the session')
    elif not leaves:
        out['forced_leaves'] = not_measured('no leave record among %d ring records (H2 arrives in stage 4)'
                                            % rings['records'])
    else:
        out['forced_leaves'] = (not_measured('stats give no trace=1/N for the ring sample') if keep is None else
                                {'measured': True, 'per_s': leaves * keep / seconds, 'records': leaves})
    return out


def m5(found):
    out = {}
    e = read_energy(found['energy']) if found['energy'] else []
    if len(e) >= 2:
        joules = 0
        for (t0, u0, c0), (t1, u1, c1) in zip(e, e[1:]):
            joules += ((c1 - c0) % (1 << 32)) / (1 << ((u1 >> 8) & 0x1f))
        sec = (e[-1][0] - e[0][0]) / NS
        out['package'] = {'measured': True, 'watts': joules / sec, 'samples': len(e), 'seconds': sec,
                          'file': str(found['energy'])}
    else:
        out['package'] = not_measured('energy.txt' + (' has fewer than 2 samples' if found['energy'] else ' missing'))
    p = read_power(found['power']) if found['power'] else []
    batt = [(t, v * -a / 1000) for t, v, a, ac in p if ac is False]
    if batt:
        out['battery'] = {'measured': True, 'watts': sum(w for _, w in batt) / len(batt), 'samples': len(batt),
                          'on_ac_samples': len(p) - len(batt)}
    elif p:
        out['battery'] = not_measured('power-front.txt: on AC for all %d samples (ExternalConnected=Yes)' % len(p))
    else:
        out['battery'] = not_measured('power-front.txt ' + ('has no SAMPowerSource Voltage/Amperage lines'
                                                            if found['power'] else 'missing'))
    return out


def m6(stats, rings):
    if not stats:
        return not_measured('no stats*.txt (`bigsurf-sched stats`) in the session')
    dumps = sorted(stats, key=lambda s: (s.get('calls', 0), sum(p['decisions'] for p in s['phases'].values())))
    out = {'measured': True, 'dumps': len(dumps), 'phases': {}}
    first, last = dumps[0], dumps[-1]
    for phase, p in last['phases'].items():
        if not p['decisions']:
            continue
        r = {'boot_decisions': p['decisions'], 'boot_mean_ns': p.get('mean_ns'), 'boot_max_ns': p.get('max_ns'),
             'stock': p.get('stock'), 'boot_stock_mean_ns': p.get('stock_mean_ns')}
        q = first['phases'].get(phase)
        if q is not None and len(dumps) > 1 and p['decisions'] > q['decisions'] and 'mean_ns' in p:
            n = p['decisions'] - q['decisions']
            r['window_decisions'] = n
            r['window_mean_ns'] = (p['mean_ns'] * p['decisions'] - q.get('mean_ns', 0) * q['decisions']) / n
            if 'stock_mean_ns' in p:
                r['window_stock_mean_ns'] = (p['stock_mean_ns'] * p['decisions'] -
                                             q.get('stock_mean_ns', 0) * q['decisions']) / n
        out['phases'][phase] = r
    if rings and rings['times']:
        t = rings['times']
        out['ring'] = {'measured': True, 'records': len(t), 'unit': rings['unit'], 'mean': sum(t) / len(t), 'p99': pct(t, 99)}
    else:
        out['ring'] = not_measured('no kext ring records: H1 p99 needs them')
    h2 = [s for s in dumps if s.get('h2', {}).get('enforce', {}).get('decisions')]
    if h2 and 'mean_ns' in h2[-1]['h2']['enforce']:
        p, q = h2[-1]['h2']['enforce'], h2[0]['h2']['enforce']
        out['h2'] = {'measured': True, 'boot_decisions': p['decisions'], 'boot_mean_ns': p['mean_ns'],
                     'boot_max_ns': p['max_ns']}
        if len(h2) > 1 and p['decisions'] > q['decisions']:
            n = p['decisions'] - q['decisions']
            out['h2']['window_decisions'] = n
            out['h2']['window_mean_ns'] = (p['mean_ns'] * p['decisions'] - q.get('mean_ns', 0) * q['decisions']) / n
    else:
        out['h2'] = not_measured('the stats print no H2 enforce decision (H2 arrives in stage 4, BigSurfSched-006)')
    return out


def ring_summary(rings):
    if not rings:
        return not_measured('no kext ring records (trace*.csv) in the session')
    rows = {}
    for (kind, cls), v in sorted(rings['kinds'].items()):
        n = v['records']
        rows['%s/%s' % (kind, cls)] = {'records': n, 'a_on_P': v['a_on_P'] / n, 'b_on_P': v['b_on_P'] / n}
    return {'measured': True, 'records': rings['records'], 'rows': rows}


def kext_placed(ring, stats, x):
    """Whether H1 traced a placement of the record's thread for the wake that put it on its E core: a place record
    in the 2 ms before its switch-in. H1 traces only the classes it places (interactive, background in performance),
    so with trace=1/1 no record means the kext did not class that wake interactive. None without a 1/1 ring."""
    keep = next((s['trace_keep'] for s in stats if 'trace_keep' in s), None)
    if not ring or keep != 1:
        return None
    u = x['since_ns'] / 1000
    for v in ring['place_us'].get(x['tid'] & 0xffffffff, ()):
        v += round((u - v) / WRAP_US) * WRAP_US
        if u - 2000 <= v <= u:
            return True
    return False


def reduce(session, rings=(), stats=(), tmpdir=None):
    found, ring_files, stat_files = find_inputs(session, rings, stats)
    inputs = {k: str(v) for k, v in found.items() if v}
    ring = read_rings(ring_files) if ring_files else None
    if ring and not ring['records']:
        ring = None
    st = [s for s in (read_stats(p) for p in stat_files) if s]
    report = {'session': str(pathlib.Path(session).resolve()), 'inputs': {}, 'mode': None}
    for p in [v for v in found.values() if v] + ring_files + stat_files:
        report['inputs'][str(p)] = {'sha256': sha256(p), 'bytes': os.path.getsize(p)}
    if found['status']:
        m = re.search(r'\bmode=(\w+)', pathlib.Path(found['status']).read_text(errors='replace'))
        report['mode'] = m.group(1) if m else None
    report['M5'] = m5(found)
    report['M6'] = m6(st, ring)
    report['kext_records'] = ring_summary(ring)
    if not found['ktrace']:
        why = 'trace.ktrace missing (`ktrace dump -f S0x0140` during the session)'
        for k in ('M1', 'M2', 'M3', 'M4'):
            report[k] = not_measured(why)
        report['classification'] = not_measured(why)
        return report
    snap = read_snapshot(found['snapshot']) if found['snapshot'] else []
    with tempfile.TemporaryFile(dir=tmpdir) as f:
        d = Decode(f, snap)
        for ev in kts.events(kts.lines(found['ktrace'])):
            d.feed(ev)
        if d.first is None:
            why = '%s has no scheduler events' % found['ktrace']
            for k in ('M1', 'M2', 'M3', 'M4'):
                report[k] = not_measured(why)
            report['classification'] = not_measured(why)
            return report
        d.finish()
        classes = Classes(d, ring)
        f.seek(0)
        on, m2, m3, m2_tid, source, ran, (idle_left, slow) = replay(f, classes, d.last)
    seconds = (d.last - d.first) / NS
    total = sum(source.values()) or 1
    report['window'] = {'first_ns': d.first, 'last_ns': d.last, 'seconds': seconds, 'switches': d.switches,
                        'events_out_of_order': d.backwards}
    report['classification'] = {
        'on_core_s': total / NS,
        'by_source': {k: v / total for k, v in sorted(source.items())},
        'unclassified_share': source.get('unclassified', 0) / total,
        'snapshot': ({'samples_running': d.snap_used, 'joined': d.snap_agree} if snap else
                     not_measured('snapshot.csv missing')),
        'ring_threads': len(ring['by_tid']) if ring else 0}
    report['on_core'] = {k: {'P_s': v['P'] / NS, 'E_s': v['E'] / NS, 'threads': len(ran.get(k, ()))}
                         for k, v in on.items()}
    report['M1'] = m1(d, classes)
    rule2 = {k: {'share_P': v[0] / v[1] if v[1] else None, 'counted_s': v[1] / NS, 'threads': len(ran.get(k, ()))}
             for k, v in m2.items()}
    block = [tid for tid in m2_tid if d.max_burst.get(tid, 1 << 62) <= BLOCK_NS]
    num, den = sum(m2_tid[t][0] for t in block), sum(m2_tid[t][1] for t in block)
    report['M2'] = {'measured': True, 'interactive': rule2.get('interactive', {'share_P': None}),
                    'interactive_blocking_10ms': {'share_P': num / den if den else None, 'counted_s': den / NS,
                                                  'threads': len(block), 'of_threads': len(m2_tid)},
                    'per_class': rule2,
                    'p_idle_records': {'records': len(idle_left),
                                       'within_5ms': (sum(1 for x in idle_left if x <= 5_000_000) / len(idle_left)
                                                      if idle_left else None),
                                       'p99_ms': pct(sorted(idle_left), 99) / 1e6 if idle_left else None,
                                       'max_ms': max(idle_left) / 1e6 if idle_left else None,
                                       # Each record above 5 ms, to audit: base_pri -1 means no
                                       # MACH_SCHED_CHANGE_PRIORITY for the thread before the record, so its class
                                       # is its majority one, not the kext's at that moment.
                                       'over_5ms': [dict(x, process=d.owner.get(x['tid'], ('?', -1))[0],
                                                         kext_placed=kext_placed(ring, st, x)) for x in slow]}}
    rule3 = {k: {'share_E': v[0] / v[1] if v[1] else None, 'counted_s': v[1] / NS, 'threads': len(ran.get(k, ()))}
             for k, v in m3.items()}
    bu = [m3.get('background', [0, 0]), m3.get('utility', [0, 0])]
    n3, d3 = sum(x[0] for x in bu), sum(x[1] for x in bu)
    report['M3'] = {'measured': True, 'background_utility': {
        'share_E': n3 / d3 if d3 else None, 'counted_s': d3 / NS,
        'threads': len(ran.get('background', ())) + len(ran.get('utility', ()))}, 'per_class': rule3}
    report['M4'] = m4(d, classes, seconds, ring, st)
    return report


# ---------------------------------------------------------------- output

def fmt(v, unit='', digits=1):
    if v is None:
        return '-'
    if isinstance(v, float):
        return ('%.' + str(digits) + 'f%s') % (v, unit)
    return '%s%s' % (v, unit)


def share(v):
    return '-' if v is None else '%.1f %%' % (100 * v)


def rows(r):
    """report -> [(metric, value text)] in a fixed order; the same rows feed reduce and compare."""
    out = []
    def nm(name, m):
        out.append((name, 'not measured: ' + m['missing']))
    for k in ('M1', 'M2', 'M3', 'M4'):
        if not r[k].get('measured', True):
            nm(k, r[k])
    if r['M1'].get('measured', True):
        for c in CLASSES + ['unclassified']:
            x = r['M1'][c]
            if x['wakeups']:
                out.append(('M1 %s p50/p95/p99 us' % c, '%s / %s / %s  (%d wake-ups, %d threads)' % (
                    fmt(x['p50_us']), fmt(x['p95_us']), fmt(x['p99_us']), x['wakeups'], x['threads'])))
        out.append(('M1 wake-ups seen running without a switch record (not measured)',
                    str(r['M1']['unclosed_waits'])))
    if r['M2'].get('measured', True):
        x, y = r['M2']['interactive'], r['M2']['interactive_blocking_10ms']
        out.append(('M2 interactive on P', '%s  (%s s counted, %s threads)' % (
            share(x.get('share_P')), fmt(x.get('counted_s'), digits=2), x.get('threads', 0))))
        out.append(('M2 interactive on P, blocking every 10 ms', '%s  (%s s, %d of %d threads)' % (
            share(y['share_P']), fmt(y['counted_s'], digits=2), y['threads'], y['of_threads'])))
        z = r['M2'].get('p_idle_records')
        if z:
            out.append(('M2 P core idles, interactive on E: off E within 5 ms', '%s  (%d records, p99 %s ms, max %s ms)' % (
                share(z['within_5ms']), z['records'], fmt(z['p99_ms'], digits=2), fmt(z['max_ms'], digits=2))))
            for x in sorted(z.get('over_5ms', []), key=lambda x: -x['ms'])[:5]:
                out.append(('M2 record above 5 ms', '%s ms %s tid %#x CPU%d class from %s%s' % (
                    fmt(x['ms'], digits=2), x['process'], x['tid'], x['cpu'], x['class_source'],
                    ', sched_pri %d, base_pri %s, H1 place record %s, ended by %s' % (
                        x['sched_pri'], x['base_pri'] if x['base_pri'] >= 0 else 'not traced yet',
                        {True: 'yes', False: 'none', None: 'unknown (trace not 1/1)'}[x['kext_placed']], x['ended']))))
        for c, x in sorted(r['M2']['per_class'].items()):
            out.append(('M2 rule, %s on P' % c, '%s  (%s s, %d threads)' % (
                share(x['share_P']), fmt(x['counted_s'], digits=2), x['threads'])))
    if r['M3'].get('measured', True):
        x = r['M3']['background_utility']
        out.append(('M3 background+utility on E', '%s  (%s s counted, %d threads)' % (
            share(x['share_E']), fmt(x['counted_s'], digits=2), x['threads'])))
        for c, x in sorted(r['M3']['per_class'].items()):
            out.append(('M3 rule, %s on E' % c, '%s  (%s s, %d threads)' % (
                share(x['share_E']), fmt(x['counted_s'], digits=2), x['threads'])))
    if r['M4'].get('measured', True):
        x = r['M4']
        out.append(('M4 cross-cluster moves/s (system)', '%s  (%d threads, %s s)' % (
            fmt(x['moves_per_s']), x['threads'], fmt(x['seconds']))))
        out.append(('M4 median thread moves/s', fmt(x['median_thread_moves_per_s'], digits=3)))
        out.append(('M4 threads above %g moves/s' % MOVES_LIMIT, str(x['threads_above_limit'])))
        if x['top']:
            t = x['top'][0]
            out.append(('M4 most moves', '%s/s %s(%d) tid %#x %s' % (fmt(t['moves_per_s']), t['process'], t['pid'],
                                                                     t['tid'], t['class'])))
        fl = x['forced_leaves']
        out.append(('M4 forced leaves/s (mean)', fmt(fl['per_s']) if fl['measured'] else 'not measured: ' + fl['missing']))
        fm = x.get('forced_leaves_median')
        out.append(('M4 forced leaves/s, median second (limit 50)',
                    '%s  (%d full seconds, ring 1/%d)' % (fmt(fm['per_s']), fm['seconds'], fm['keep']) if fm else
                    'not measured: no ring leave records with trace=1/N'))
    for k, label in (('package', 'M5 package power W'), ('battery', 'M5 battery discharge W')):
        x = r['M5'][k]
        out.append((label, '%s  (%d samples)' % (fmt(x['watts'], digits=2), x['samples']) if x['measured']
                    else 'not measured: ' + x['missing']))
    x = r['M6']
    if not x['measured']:
        nm('M6', x)
    else:
        for phase, p in x['phases'].items():
            out.append(('M6 H1 %s decision mean ns' % phase, '%s window (%s decisions), %s boot, max %s; %s %s' % (
                fmt(p.get('window_mean_ns'), digits=0), p.get('window_decisions', '-'),
                fmt(p['boot_mean_ns'], digits=0), fmt(p['boot_max_ns'], digits=0), p.get('stock') or '',
                fmt(p.get('window_stock_mean_ns', p.get('boot_stock_mean_ns')), ' ns', 0) if p.get('stock') else '')))
        ring = x['ring']
        out.append(('M6 H1 p99 (ring sample)', '%s %s  (mean %s, %d records)' % (
            fmt(ring['p99']), ring['unit'], fmt(ring['mean']), ring['records']) if ring['measured']
                    else 'not measured: ' + ring['missing']))
        h = x['h2']
        out.append(('M6 H2 enforce decision mean ns', '%s window (%s decisions), %s boot, max %s' % (
            fmt(h.get('window_mean_ns'), digits=0), h.get('window_decisions', '-'), fmt(h['boot_mean_ns'], digits=0),
            fmt(h['boot_max_ns'], digits=0)) if h['measured'] else 'not measured: ' + h['missing']))
    c = r['classification']
    if c.get('measured', True):
        out.append(('thread class: unclassified share of on-core time', share(c['unclassified_share'])))
        out.append(('thread class: sources', ', '.join('%s %s' % (k, share(v)) for k, v in c['by_source'].items())))
    return out


def markdown(r):
    lines = ['# sched-report: %s' % r['session'], '', 'mode: %s' % r.get('mode')]
    if 'window' in r:
        lines.append('trace window: %.1f s, %d switches' % (r['window']['seconds'], r['window']['switches']))
    lines += ['', '| metric | value |', '| --- | --- |']
    lines += ['| %s | %s |' % row for row in rows(r)]
    k = r['kext_records']
    if k['measured']:
        lines += ['', 'kext ring records (%d): a = stock CPU (shadow) or hint (place), b = policy CPU (shadow) or '
                  'returned CPU (place)' % k['records'], '', '| kind/class | records | a on P | b on P |',
                  '| --- | --- | --- | --- |']
        lines += ['| %s | %d | %s | %s |' % (n, v['records'], share(v['a_on_P']), share(v['b_on_P']))
                  for n, v in k['rows'].items()]
    lines += ['', 'inputs:'] + ['- %s sha256 %s' % (p, v['sha256']) for p, v in r['inputs'].items()]
    return '\n'.join(lines) + '\n'


NUMBER = re.compile(r'^(-?[\d.]+)')


def compare(a, b):
    ra, rb = dict(rows(a)), dict(rows(b))
    keys = list(ra) + [k for k in rb if k not in ra]
    lines = ['# sched-report compare', '', 'A: %s (mode %s)' % (a['session'], a.get('mode')),
             'B: %s (mode %s)' % (b['session'], b.get('mode')), '', '| metric | A | B | B - A |', '| --- | --- | --- | --- |']
    diffs = {}
    for k in keys:
        va, vb = ra.get(k, '-'), rb.get(k, '-')
        delta = '-'
        if 'p50/p95/p99' in k:
            pa, pb = [re.findall(r'[\d.]+|-', v.split('(')[0]) for v in (va, vb)]
            if len(pa) == len(pb) == 3:
                delta = ' / '.join('%+.1f' % (float(y) - float(x)) if x != '-' and y != '-' else '-'
                                   for x, y in zip(pa, pb))
        else:
            ma, mb = NUMBER.match(va), NUMBER.match(vb)
            if ma and mb:
                d = float(mb.group(1)) - float(ma.group(1))
                delta = '%+.1f%s' % (d, ' pp' if '%' in va else '')
        diffs[k] = {'A': va, 'B': vb, 'B-A': delta}
        lines.append('| %s | %s | %s | %s |' % (k, va, vb, delta))
    return '\n'.join(lines) + '\n', {'A': a['session'], 'B': b['session'], 'rows': diffs}


WRAP_US = 1 << 32                        # ring record times: microseconds of mach_absolute_time, low 32 bits


def ring_wakes(paths, tid, ref_us=None):
    """H1's placements (kind `place`) of thread TID (low 32 bits) from every CPU's ring, in time order, and the
    records each ring lost: ([(time_us, ring_cpu, seq, hint, chosen)], {cpu: lost}). hint (a_cpu) is the processor
    XNU handed choose_processor, the thread's last processor (-1: none); chosen (b_cpu) is the core H1 returned.
    Times are unwrapped to the value nearest REF_US (default the first record's)."""
    tid &= 0xffffffff
    out, lost = [], {}
    for path in paths:
        header = ring_header(path)
        if not header:
            continue
        col = {n: i for i, n in enumerate(header)}
        if 'kind' not in col or 'a_cpu' not in col:   # stage-2 shadow rings have no placements
            continue
        with open(path, errors='replace') as f:
            for line in f:
                m = re.match(r'# cpu=(\d+) lost=(\d+)', line)
                if m:
                    lost[int(m.group(1))] = lost.get(int(m.group(1)), 0) + int(m.group(2))
                    continue
                p = line.strip().split(',')
                if (len(p) != len(header) or p[col['kind']] != 'place' or not p[col['tid']].isdigit()
                        or int(p[col['tid']]) != tid):
                    continue
                out.append([int(p[col['time_us']]), int(p[col['cpu']]) if 'cpu' in col else -1,
                            int(p[col['seq']]) if 'seq' in col else 0, int(p[col['a_cpu']]), int(p[col['b_cpu']])])
    if out:
        ref = out[0][0] if ref_us is None else ref_us
        for r in out:
            r[0] += round((ref - r[0]) / WRAP_US) * WRAP_US
    out.sort()
    return [tuple(r) for r in out], lost


def ktrace_switch_ins(path, tid, ref_us):
    """Switch-ins of thread TID (low 32 bits) in a scheduler ktrace: sorted [(time_us, cpu)], times in the rings'
    unit (mach_absolute_time in microseconds; ticks are ns on x86) unwrapped to the value nearest REF_US."""
    tid &= 0xffffffff
    out = []
    for t, name, a1, a2, a3, a4, thread, cpu, proc, pid in kts.events(kts.lines(path)):
        if name in kts.SWITCH and int(a2, 16) & 0xffffffff == tid:
            u = t / 1000
            out.append((u + round((ref_us - u) / WRAP_US) * WRAP_US, cpu))
    out.sort()
    return out


def chosen_core(wakes, windows=None, switch_ins=None):
    """'Ran on the chosen core' per window name (key None without WINDOWS). Each wake-up is paired with the
    thread's next placement in time order across every CPU's ring; the last wake-up has no pair. Where it ran:
    with SWITCH_INS (ktrace_switch_ins), the CPU of the thread's first switch-in between the two placements;
    without, the next placement's hint, the thread's last processor. The hint is -1 whenever the thread's last
    pset had no idle core at the next wake: choose_starting_pset then starts at another pset and drops the hint
    (sched_prim.c:5470-5485), so the hint does not say where the wake-up ran. Such a wake-up (or one with no
    switch-in) is counted as 'unknown', not as a miss, and the shares are of the wake-ups whose CPU is known.
    WINDOWS: [(name, lo_us, hi_us)]; a wake-up counts once in each name whose window holds its time."""
    out = {}
    times = [s[0] for s in switch_ins] if switch_ins is not None else None
    for w, nxt in zip(wakes, wakes[1:]):
        names = {None} if windows is None else {n for n, lo, hi in windows if lo <= w[0] <= hi}
        hint, chosen = w[3], w[4]
        if switch_ins is None:
            ran = nxt[3]
        else:
            i = bisect.bisect_left(times, w[0])
            ran = switch_ins[i][1] if i < len(times) and times[i] < nxt[0] else -1
        for n in names:
            x = out.setdefault(n, {'wakes': 0, 'unknown': 0, 'on_chosen': 0, 'miss_other_p': 0, 'miss_e': 0,
                                   'miss_after_p_choice': 0, 'miss_p_to_other_p': 0, 'miss_p_to_e': 0,
                                   'miss_prev_pick': 0, 'ran': collections.Counter()})
            x['wakes'] += 1
            if ran < 0:
                x['unknown'] += 1
                continue
            x['ran'][ran] += 1
            if ran == chosen:
                x['on_chosen'] += 1
                continue
            x['miss_other_p' if ran < P_CPUS else 'miss_e'] += 1
            if 0 <= chosen < P_CPUS:
                x['miss_after_p_choice'] += 1
                x['miss_p_to_other_p'] += ran < P_CPUS
                x['miss_p_to_e'] += ran >= P_CPUS
            x['miss_prev_pick'] += chosen == hint   # H1 had picked the thread's previous core
    for x in out.values():
        known = x['wakes'] - x['unknown']
        x['misses'] = known - x['on_chosen']
        x['on_chosen_pct'] = 100 * x['on_chosen'] / known if known else 0.0
        top = x['ran'].most_common(1)
        x['top_cpu'], n = top[0] if top else (None, 0)
        x['top_pct'] = 100 * n / known if known else 0.0
        x['ran'] = {str(c): k for c, k in sorted(x['ran'].items())}
    return out


def chosen_text(x):
    if not x:
        return 'no paired wake-ups'
    return ('ran on the chosen core %d of %d known (%.1f %%), %d unknown; misses %d: another P core %d, an E core '
            '%d; after a P choice %d (another P core %d, an E core %d); after a previous-core pick %d; '
            'most-used CPU%s %.1f %% of known switch-ins' % (
                x['on_chosen'], x['wakes'] - x['unknown'], x['on_chosen_pct'], x['unknown'], x['misses'],
                x['miss_other_p'], x['miss_e'], x['miss_after_p_choice'], x['miss_p_to_other_p'], x['miss_p_to_e'],
                x['miss_prev_pick'], x['top_cpu'], x['top_pct']))


def workload_windows_us(path):
    """frame-budget's phase windows of a workload.jsonl, in microseconds: [(phase, lo_us, hi_us)]."""
    spec = importlib.util.spec_from_file_location('frame_budget', pathlib.Path(__file__).with_name('frame-budget.py'))
    fb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fb)
    with open(path) as f:
        (numer, denom), markers, _ = fb.read_workload(f)
    return [(ph, lo / 1000, hi / 1000) for ph, lo, hi in fb.phase_windows(markers, lambda t: t * numer / denom)]


def load(path, tmpdir=None):
    p = pathlib.Path(path)
    if p.is_file():
        return json.loads(p.read_text())
    if (p / 'report.json').is_file():
        return json.loads((p / 'report.json').read_text())
    return reduce(p, tmpdir=tmpdir)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='command', required=True)
    r = sub.add_parser('reduce')
    r.add_argument('session')
    r.add_argument('--out')
    r.add_argument('--rings', action='append', default=[])
    r.add_argument('--stats', action='append', default=[])
    c = sub.add_parser('compare')
    c.add_argument('a'); c.add_argument('b')
    c.add_argument('--out')
    h = sub.add_parser('chosen')
    h.add_argument('rings', nargs='+')
    h.add_argument('--tid', required=True, type=lambda s: int(s, 0))
    h.add_argument('--workload')
    h.add_argument('--ktrace', help='scheduler ktrace of the same boot: where each wake-up ran')
    a = ap.parse_args(argv)
    if a.command == 'chosen':
        windows = workload_windows_us(a.workload) if a.workload else None
        wakes, lost = ring_wakes(a.rings, a.tid, windows[0][1] if windows else None)
        ins = ktrace_switch_ins(a.ktrace, a.tid, wakes[0][0] if wakes else 0) if a.ktrace else None
        res = chosen_core(wakes, windows, ins)
        for name in ([None] if windows is None else list(dict.fromkeys(n for n, _, _ in windows))):
            print('tid %d %-15s %s' % (a.tid, name or 'all', chosen_text(res.get(name))))
        print('ring records lost: %d (%s)' % (sum(lost.values()), ' '.join('cpu%d=%d' % kv for kv in sorted(lost.items()))))
        return
    out = pathlib.Path(a.out) if a.out else None
    if out:
        out.mkdir(parents=True, exist_ok=True)
    if a.command == 'reduce':
        report = reduce(a.session, a.rings, a.stats, tmpdir=out)
        text = markdown(report)
        out = out or pathlib.Path(a.session)
        (out / 'report.json').write_text(json.dumps(report, indent=1) + '\n')
        (out / 'report.md').write_text(text)
    else:
        text, diff = compare(load(a.a), load(a.b))
        if out:
            (out / 'compare.json').write_text(json.dumps(diff, indent=1) + '\n')
            (out / 'compare.md').write_text(text)
    sys.stdout.write(text)


if __name__ == '__main__':
    main()
