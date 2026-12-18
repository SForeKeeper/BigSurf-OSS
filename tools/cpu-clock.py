#!/usr/bin/env python3
"""Effective CPU clock per core and per workload phase, and the clock WindowServer's main thread ran at (#39, #123).

  cpu-clock.py <run dir> [--power F] [--workload F] [--ktrace F] [--e-cores 4,5,6,7] [--label L] [--out DIR]
      Writes <out>/cpu-clock-<label>.md and .json (default out: the run dir, label: its name).

Inputs, all on the mach_absolute_time clock of one boot (converted with the workload's numer/denom):
  power.txt       cpuclk.sh's poll of BigSurfPower's IORegistry root properties
                  (boot-arg -bsp-telemetry): "BigSurfPowerSample<n>" holds CPU n's cumulative IA32_APERF,
                  IA32_MPERF and TSC with the kernel's mach_absolute_time of the read (time_ns), taken on that CPU
                  in one rendezvous every bsp-policy sample= ms (BigSurfPower.cpp sample/action);
                  "BigSurfPowerCPU<n>" holds the CPUID core type (0x40 P, 0x20 E), IA32_PM_ENABLE,
                  IA32_HWP_CAPABILITIES and the request read back after the write.
  workload.jsonl  BigSurfGUI workload phase markers (as frame-budget.py).
  trace.ktrace    `ktrace dump` of S0x0140 (as frame-budget.py): WindowServer's on-core intervals and their CPU.

Per phase and CPU: busy MHz = base_mhz x dAPERF / dMPERF (MPERF counts at the nominal rate of CPUID 0x16, so this is
Linux turbostat's Bzy_MHz) and busy % = dMPERF / dTSC, summed over the counter intervals the phase overlaps
(an interval partly inside contributes its overlapping fraction). Main thread: WindowServer's thread with the most
on-core time; each of its on-core pieces is weighted by the busy MHz of its CPU's counter interval that holds it.
The poll interval bounds the resolution; a CPU's busy MHz includes every thread that ran on it in the interval.
HWP levels are converted as Linux intel_pstate does on Lunar Lake: P cores x 86957 kHz
(HYBRID_SCALING_FACTOR_LNL), E cores x 100000 kHz, rounded down to 100 MHz.
"""
import argparse
import bisect
import collections
import importlib.util
import json
import os
import re
import sys

_here = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location('frame_budget', os.path.join(_here, 'frame-budget.py'))
fb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fb)
kts = fb.kts

PROP = re.compile(r'"BigSurfPower(Sample|CPU)(\d+)" = "([^"]*)"')
FIELD = re.compile(r'(\w+)=(\S+)')
PHASES = fb.PHASES   # the fixed workload's phases, stage_manager included (#866)
P_TYPE, E_TYPE = 0x40, 0x20


def read_power(lines):
    """-> (samples {cpu: [dict sorted by time_ns]}, cpus {cpu: last BigSurfPowerCPU fields})."""
    samples, cpus = collections.defaultdict(dict), {}
    for line in lines:
        for kind, n, text in PROP.findall(line):
            f = dict(FIELD.findall(text))
            n = int(n)
            if kind == 'CPU':
                cpus[n] = f
                continue
            try:
                if f.get('raw_valid') != '1' or f.get('topology_valid') != '1':
                    continue
                s = {k: int(f[k]) for k in ('aperf', 'mperf', 'tsc', 'time_ns', 'generation', 'apic', 'base_mhz')}
            except (KeyError, ValueError):
                continue
            samples[n][s['time_ns']] = s
    return {n: [d[t] for t in sorted(d)] for n, d in samples.items()}, cpus


def intervals(series):
    """Consecutive samples of one CPU -> [(start, end, dA, dM, dT, base_mhz)]; a generation change, an APIC
    change or a counter that did not advance ends the run."""
    out = []
    for a, b in zip(series, series[1:]):
        dA, dM, dT = b['aperf'] - a['aperf'], b['mperf'] - a['mperf'], b['tsc'] - a['tsc']
        if a['generation'] != b['generation'] or a['apic'] != b['apic'] or dA < 0 or dM <= 0 or dT <= 0:
            continue
        out.append((a['time_ns'], b['time_ns'], dA, dM, dT, b['base_mhz']))
    return out


def hwp_mhz(level, core_type):
    khz = level * (86957 if core_type == P_TYPE else 100000)
    return khz // 100000 * 100


def describe_cpu(f):
    """BigSurfPowerCPU fields -> dict with core type, HWP state and, when HWP is enabled, its levels in MHz."""
    try:
        core_type = int(f.get('type', '0'), 16)
        enable, caps = int(f.get('enable', '0'), 16), int(f.get('caps', '0'), 16)
        readback, applied = int(f.get('readback', '0'), 16), f.get('applied') == '1'
    except ValueError:
        return {'type': '?'}
    d = {'type': 'P' if core_type == P_TYPE else 'E' if core_type == E_TYPE else hex(core_type),
         'apic': f.get('apic'), 'hwp_applied': applied, 'pm_enable_at_capture': enable & 1}
    if caps:
        highest, guaranteed, efficient, lowest = caps & 255, (caps >> 8) & 255, (caps >> 16) & 255, (caps >> 24) & 255
        d['caps'] = {'highest': highest, 'guaranteed': guaranteed, 'efficient': efficient, 'lowest': lowest,
                     'highest_mhz': hwp_mhz(highest, core_type), 'guaranteed_mhz': hwp_mhz(guaranteed, core_type)}
    if applied:
        d['request'] = {'min': readback & 255, 'max': (readback >> 8) & 255, 'desired': (readback >> 16) & 255,
                        'epp': (readback >> 24) & 255, 'max_mhz': hwp_mhz((readback >> 8) & 255, core_type)}
    return d


def overlap(a, b, lo, hi):
    return max(0, min(b, hi) - max(a, lo))


def per_phase_cpu(ivs, windows):
    """-> {phase: {cpu: {busy_mhz, busy_pct, covered_ms}}} from the counter intervals."""
    sums = collections.defaultdict(lambda: [0.0, 0.0, 0.0, 0.0, 0])  # A, M, T, covered ns, base MHz
    for phase, lo, hi in windows:  # the iterations of one phase are summed
        for cpu, iv in ivs.items():
            for a, b, dA, dM, dT, base in iv:
                o = overlap(a, b, lo, hi)
                if o > 0:
                    s, w = sums[(phase, cpu)], o / (b - a)
                    s[0] += dA * w; s[1] += dM * w; s[2] += dT * w; s[3] += o; s[4] = base
    out = collections.defaultdict(dict)
    for (phase, cpu), (A, M, T, cover, base) in sums.items():
        if M > 0 and T > 0:
            out[phase][cpu] = {'busy_mhz': round(base * A / M), 'busy_pct': round(100 * M / T, 1),
                               'covered_ms': round(cover / 1e6, 1)}
    return out


def main_thread(ktrace_path, ns):
    """-> (tid, [(start ns, end ns, cpu)]) of WindowServer's thread with the most on-core time."""
    on, owner, runs = kts.OnCore(), {}, collections.defaultdict(list)
    for t, name, _a1, a2, _a3, _a4, cur, cpu, proc, pid in kts.events(kts.lines(ktrace_path)):
        owner[cur] = proc
        iv = on.feed(t, name, a2, cpu)
        if iv:
            runs[iv[0]].append((ns(iv[2]), ns(iv[3]), iv[1]))
    ws = {tid: sum(b - a for a, b, _ in r) for tid, r in runs.items() if owner.get(tid) == 'WindowServer'}
    if not ws:
        return None, []
    tid = max(ws, key=ws.get)
    return tid, runs[tid]


def main_clock(runs, ivs, windows, e_cores):
    """-> {phase: {...}}: the main thread's on-core ms on P and E, and its time-weighted busy MHz."""
    starts = {cpu: [i[0] for i in iv] for cpu, iv in ivs.items()}
    out = {}
    for phase, lo, hi in windows:
        acc = out.setdefault(phase, {'P': [0.0, 0.0], 'E': [0.0, 0.0], 'uncovered_ms': 0.0, 'by_cpu_ms': {}})
        for a, b, cpu in runs:
            a, b = max(a, lo), min(b, hi)
            if b <= a:
                continue
            side = 'E' if cpu in e_cores else 'P'
            acc['by_cpu_ms'][cpu] = acc['by_cpu_ms'].get(cpu, 0.0) + (b - a) / 1e6
            iv, st = ivs.get(cpu, []), starts.get(cpu, [])
            covered = 0.0
            for i in range(max(0, bisect.bisect_right(st, a) - 1), len(iv)):
                s, e, dA, dM, _dT, base = iv[i]
                if s >= b:
                    break
                o = overlap(s, e, a, b)
                if o > 0:
                    acc[side][0] += o
                    acc[side][1] += o * base * dA / dM
                    covered += o
            acc['uncovered_ms'] += (b - a - covered) / 1e6
    res = {}
    for phase, acc in out.items():
        t = acc['P'][0] + acc['E'][0]
        res[phase] = {
            'on_core_ms': round(t / 1e6 + acc['uncovered_ms'], 1),
            'on_p_pct': round(100 * acc['P'][0] / t, 1) if t else None,
            'mhz': round((acc['P'][1] + acc['E'][1]) / t) if t else None,
            'mhz_on_p': round(acc['P'][1] / acc['P'][0]) if acc['P'][0] else None,
            'mhz_on_e': round(acc['E'][1] / acc['E'][0]) if acc['E'][0] else None,
            'uncovered_ms': round(acc['uncovered_ms'], 1),
            'by_cpu_ms': {str(c): round(v, 1) for c, v in sorted(acc['by_cpu_ms'].items())},
        }
    return res


def fmt(v, unit=''):
    return '-' if v is None else '%s%s' % (v, unit)


def markdown(r):
    out = ['# CPU clock: %s' % r['label'], '',
           'Run `%s`. Busy MHz = base_mhz x dAPERF/dMPERF while unhalted (turbostat Bzy_MHz); busy %% = dMPERF/dTSC. '
           'Counter intervals: median %s ms.' % (r['run'], fmt(r['median_interval_ms'])), '',
           '## HWP state per CPU (BigSurfPowerCPU)', '',
           '| CPU | type | HWP applied | caps highest/guaranteed (MHz) | request min/max/desired/EPP |',
           '| --- | --- | --- | --- | --- |']
    for cpu, d in sorted(r['cpus'].items(), key=lambda x: int(x[0])):
        c, q = d.get('caps'), d.get('request')
        out.append('| %s | %s | %s | %s | %s |' % (
            cpu, d.get('type'), 'yes' if d.get('hwp_applied') else 'no (HWP off: legacy P-states)',
            '%d/%d (%d/%d)' % (c['highest'], c['guaranteed'], c['highest_mhz'], c['guaranteed_mhz']) if c else '-',
            '%d/%d/%d/%d (max %d MHz)' % (q['min'], q['max'], q['desired'], q['epp'], q['max_mhz']) if q else '-'))
    cpus = sorted({int(c) for ph in r['phases'].values() for c in ph})
    out += ['', '## Busy MHz / busy % per CPU and phase', '',
            '| phase | ' + ' | '.join('CPU%d %s' % (c, r['cpus'].get(str(c), {}).get('type', '')) for c in cpus) + ' |',
            '| --- |' + ' --- |' * len(cpus)]
    for phase in PHASES:
        row = r['phases'].get(phase, {})
        out.append('| %s | ' % phase + ' | '.join(
            '%d / %.0f%%' % (row[str(c)]['busy_mhz'], row[str(c)]['busy_pct']) if str(c) in row else '-'
            for c in cpus) + ' |')
    if r.get('main_thread_not_measured'):
        out += ['', 'WindowServer main thread: not measured — ' + r['main_thread_not_measured']]
    m = r.get('main_thread')
    if m:
        out += ['', '## WindowServer main thread (tid %s)' % m['tid'], '',
                '| phase | on core ms | on P | MHz (time-weighted) | on P | on E | ms per CPU | not covered ms |',
                '| --- | --- | --- | --- | --- | --- | --- | --- |']
        for phase in PHASES:
            p = m['phases'].get(phase)
            if p:
                out.append('| %s | %s | %s | %s | %s | %s | %s | %s |' % (
                    phase, p['on_core_ms'], fmt(p['on_p_pct'], ' %'), fmt(p['mhz']), fmt(p['mhz_on_p']),
                    fmt(p['mhz_on_e']), ', '.join('%s: %s' % kv for kv in p['by_cpu_ms'].items()), p['uncovered_ms']))
    return '\n'.join(out) + '\n'


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('run')
    ap.add_argument('--power'); ap.add_argument('--workload')
    trace = ap.add_mutually_exclusive_group()
    trace.add_argument('--ktrace')
    trace.add_argument('--no-ktrace', action='store_true', help='do not read or auto-discover a scheduler trace')
    ap.add_argument('--e-cores', help='comma-separated E-core CPU numbers (default 4-7)')
    ap.add_argument('--label'); ap.add_argument('--out')
    a = ap.parse_args(argv)
    run = os.path.abspath(a.run)
    label = a.label or os.path.basename(run.rstrip('/'))
    path = lambda opt, name: opt if opt else os.path.join(run, name)
    power, workload, ktrace = path(a.power, 'power.txt'), path(a.workload, 'workload.jsonl'), path(a.ktrace, 'trace.ktrace')
    for need in (power, workload):
        if not os.path.exists(need):
            sys.exit('cpu-clock: not found: %s' % need)
    e_cores = frozenset(int(x) for x in a.e_cores.split(',')) if a.e_cores else fb.E_CORES
    with fb.open_lines(workload) as f:
        (numer, denom), markers, _ = fb.read_workload(f)
    ns = lambda t: t * numer / denom
    windows = fb.phase_windows(markers, ns)
    with fb.open_lines(power) as f:
        samples, cpus = read_power(f)
    if not samples:
        sys.exit('cpu-clock: no valid BigSurfPowerSample records in %s (was -bsp-telemetry set?)' % power)
    ivs = {cpu: [(ns(s), ns(e), dA, dM, dT, b) for s, e, dA, dM, dT, b in intervals(series)]
           for cpu, series in samples.items()}
    lengths = sorted((e - s) / 1e6 for iv in ivs.values() for s, e, *_ in iv)
    r = {'label': label, 'run': run, 'median_interval_ms': round(lengths[len(lengths) // 2], 1) if lengths else None,
         'cpus': {str(c): describe_cpu(f) for c, f in cpus.items()},
         'phases': {ph: {str(c): v for c, v in d.items()} for ph, d in per_phase_cpu(ivs, windows).items()}}
    if a.no_ktrace:
        r['main_thread_not_measured'] = 'ktrace: off (thread residency, on-P share and thread-weighted MHz)'
    elif os.path.exists(ktrace):
        tid, runs = main_thread(ktrace, ns)
        if tid is not None:
            r['main_thread'] = {'tid': '%x' % tid, 'phases': main_clock(runs, ivs, windows, e_cores)}
    out = a.out or run
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'cpu-clock-%s.json' % label), 'w') as f:
        json.dump(r, f, indent=1)
    with open(os.path.join(out, 'cpu-clock-%s.md' % label), 'w') as f:
        f.write(markdown(r))
    print(os.path.join(out, 'cpu-clock-%s.md' % label))


if __name__ == '__main__':
    main()
