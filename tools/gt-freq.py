#!/usr/bin/env python3
"""GT 0's clock across the #118 fixed workload: per phase, and around each animation's opening (#1045).

  gt-freq.py <run dir> [--samples F] [--workload F] [--label L] [--out DIR]
      Writes <out>/gt-freq-<label>.md and .json (default out: the run dir, label: its name).

Inputs, on the mach_absolute_time clock of one boot (converted with the workload's numer/denom):
  gtfreq/samples.bin  tools/workload-run/gtfreq.py's poll of debug.bigsurfxe_gt_freq: 56-byte GtFreqRecord v1
                      records (kexts/BigSurfXe/glue/xnu/service/ServiceSysctl.cpp), little-endian.
  workload.jsonl      BigSurfGUI workload phase markers (as frame-budget.py).

act is the frequency the GT ran at when read (0 in RC6), cur the host's request (the fixed request without SLPC).
A ramp at an animation's start shows as act below RP0 in the opening's first samples while cur sits at RP0 (pcode
or hardware holding the clock down; the throttle reasons name why) or as cur itself rising (SLPC or the waitboost).
"""
import argparse
import importlib.util
import json
import os
import statistics
import struct
import sys

_here = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location('frame_budget', os.path.join(_here, 'frame-budget.py'))
fb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fb)

RECORD = struct.Struct('<IiQIIIIIIIiII')   # version, err, tick, act, cur, rpn, rpe, rp0, min, max, minmax_err,
                                           # reasons, c_state
FIELDS = ('version', 'err', 'tick', 'act', 'cur', 'rpn', 'rpe', 'rp0', 'min', 'max', 'minmax_err', 'reasons', 'c')
# GT0_PERF_LIMIT_REASONS bits under GT0_PERF_LIMIT_REASONS_MASK (Linux 6.14 regs/xe_gt_regs.h, xe_gt_throttle.c)
REASONS = ((0, 'prochot'), (1, 'thermal'), (5, 'ratl'), (6, 'vr_thermalert'), (7, 'vr_tdc'), (8, 'pl4'),
           (10, 'pl1'), (11, 'pl2'))
OPENINGS = ('mission_control_open', 'space_switch_away', 'stage_manager_away')
BEFORE_MS, AFTER_MS, BIN_MS = 100, 300, 20


def read_samples(data):
    if len(data) % RECORD.size:
        raise ValueError('samples.bin: %d bytes is not a multiple of %d' % (len(data), RECORD.size))
    out = []
    for i in range(0, len(data), RECORD.size):
        r = dict(zip(FIELDS, RECORD.unpack_from(data, i)))
        if r['version'] != 1:
            raise ValueError('samples.bin: record %d has version %d' % (i // RECORD.size, r['version']))
        out.append(r)
    return out


def reason_names(bits):
    return [n for b, n in REASONS if bits & (1 << b)] or ['none']


def summary(rows):
    if not rows:
        return None
    acts = [r['act'] for r in rows]
    reasons = 0
    for r in rows:
        reasons |= r['reasons']
    rp0 = max(r['rp0'] for r in rows)
    return {'n': len(rows), 'act_min': min(acts), 'act_median': statistics.median(acts), 'act_max': max(acts),
            'below_rp0': sum(1 for a in acts if a < rp0), 'rc6': sum(1 for r in rows if r['c'] == 1),
            'cur': sorted({r['cur'] for r in rows}), 'reasons': reason_names(reasons)}


def analyse(samples, markers, ns):
    t = [ns(r['tick']) for r in samples]
    windows = fb.phase_windows(markers, ns)
    gaps = [(b - a) / 1e6 for a, b in zip(t, t[1:])]
    r = {'samples': len(samples), 'read_errors': sum(1 for s in samples if s['err']),
         'interval_ms_median': round(statistics.median(gaps), 3) if gaps else None,
         'interval_ms_max': round(max(gaps), 3) if gaps else None,
         'fixed': {k: sorted({s[k] for s in samples}) for k in ('rpn', 'rpe', 'rp0', 'min', 'max', 'minmax_err')},
         'phases': {}, 'openings': []}
    per_phase = {}
    for ph, a, b in windows:   # a phase that repeats (five Mission Control openings) pools its windows
        per_phase.setdefault(ph, []).extend(s for s, x in zip(samples, t) if a <= x <= b)
    r['phases'] = {ph: summary(rows) for ph, rows in per_phase.items()}
    for ev, tick in markers:
        if ev not in OPENINGS:
            continue
        o = ns(tick)
        rows = [(x - o, s) for s, x in zip(samples, t) if -BEFORE_MS * 1e6 <= x - o <= AFTER_MS * 1e6]
        bins = {}
        for dt, s in rows:
            if dt >= 0:
                bins.setdefault(int(dt // (BIN_MS * 1e6)), []).append(s['act'])
        r['openings'].append({'event': ev, 'at_ms': round(o / 1e6, 1),
                              'before': summary([s for dt, s in rows if dt < 0]),
                              'after': summary([s for dt, s in rows if dt >= 0]),
                              'bins': [min(bins[k]) if k in bins else None for k in range(AFTER_MS // BIN_MS)]})
    return r


def fmt_sum(s):
    if not s:
        return '- | - | - | - | - | -'
    return '%d | %d / %g / %d | %d | %d | %s | %s' % (s['n'], s['act_min'], s['act_median'], s['act_max'],
                                                       s['below_rp0'], s['rc6'], ','.join(map(str, s['cur'])),
                                                       ' '.join(s['reasons']))


def markdown(r):
    L = ['# GT 0 frequency: %s' % r['label'], '',
         'Run `%s`. %d samples of `debug.bigsurfxe_gt_freq`, interval median %s ms (max %s ms), %d with a read error '
         '(cur 0). act is the GT clock when read (0 in RC6), cur the host request. Fixed values: %s.' % (
             r['run'], r['samples'], r['interval_ms_median'], r['interval_ms_max'], r['read_errors'],
             ', '.join('%s %s' % (k, '/'.join(map(str, v))) for k, v in r['fixed'].items())), '',
         '## Per phase', '',
         '| phase | samples | act min / median / max (MHz) | act < RP0 | in RC6 | cur (MHz) | throttle reasons |',
         '| --- | --- | --- | --- | --- | --- | --- |']
    for ph in fb.PHASES:
        if r['phases'].get(ph):
            L.append('| %s | %s |' % (ph, fmt_sum(r['phases'][ph])))
    L += ['', '## Openings (%d ms before to %d ms after each opening marker)' % (BEFORE_MS, AFTER_MS), '',
          'Bins: the lowest act in each %d ms after the marker.' % BIN_MS, '',
          '| opening | at (ms) | before: act min / median / max | after: act min / median / max | after: cur | '
          'after: reasons | bins (MHz) |', '| --- | --- | --- | --- | --- | --- | --- |']
    for o in r['openings']:
        b, a = o['before'], o['after']
        mm = lambda s: '%d / %g / %d' % (s['act_min'], s['act_median'], s['act_max']) if s else '-'
        L.append('| %s | %s | %s | %s | %s | %s | %s |' % (
            o['event'], o['at_ms'], mm(b), mm(a), ','.join(map(str, a['cur'])) if a else '-',
            ' '.join(a['reasons']) if a else '-', ' '.join('-' if v is None else str(v) for v in o['bins'])))
    return '\n'.join(L) + '\n'


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('run')
    ap.add_argument('--samples'); ap.add_argument('--workload')
    ap.add_argument('--label'); ap.add_argument('--out')
    a = ap.parse_args(argv)
    run = os.path.abspath(a.run)
    label = a.label or os.path.basename(run.rstrip('/'))
    samples_path = a.samples or os.path.join(run, 'gtfreq', 'samples.bin')
    workload = a.workload or os.path.join(run, 'workload.jsonl')
    for need in (samples_path, workload):
        if not os.path.exists(need):
            sys.exit('gt-freq: not found: %s' % need)
    with fb.open_lines(workload) as f:
        (numer, denom), markers, _ = fb.read_workload(f)
    with open(samples_path, 'rb') as f:
        samples = read_samples(f.read())
    if not samples:
        sys.exit('gt-freq: no samples in %s' % samples_path)
    r = analyse(samples, markers, lambda tick: tick * numer / denom)
    r.update(label=label, run=run)
    out = a.out or run
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'gt-freq-%s.json' % label), 'w') as f:
        json.dump(r, f, indent=1)
    with open(os.path.join(out, 'gt-freq-%s.md' % label), 'w') as f:
        f.write(markdown(r))
    print(os.path.join(out, 'gt-freq-%s.md' % label))


if __name__ == '__main__':
    main()
