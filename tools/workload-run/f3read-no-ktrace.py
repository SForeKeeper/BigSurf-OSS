#!/usr/bin/env python3
"""F3 frame/power readings without scheduler ktrace; never discover or open a trace.

The legacy private f3read.py/cmpclk.py require main-thread residency. This path
uses frame-budget's slow JSON only for frame counts, not for scheduler costs.
"""
import argparse
import json
import re
from pathlib import Path

ONTIME = {'drag': 97, 'sweep': 97, 'mission_control': 95, 'space_switch': 90}


def watts(path):
    """Package energy between the two state records, divided by the time between those records."""
    packages, states = [], []
    for line in path.read_text().splitlines():
        m = re.match(r'== state \w+ up ([0-9.]+)', line)
        if m:
            states.append(float(m[1]))
            continue
        m = re.search(r'"BigSurfPowerPackage" = "[^"]*rapl_unit_raw=([0-9a-f]+)[^"]*energy_raw=(\d+)', line)
        if m:
            packages.append((int(m[1], 16), int(m[2])))
    if len(packages) != 2 or len(states) != 2 or states[1] <= states[0]:
        return None
    joules = ((packages[1][1] - packages[0][1]) & 0xffffffff) / (1 << ((packages[0][0] >> 8) & 0x1f))
    seconds = states[1] - states[0]
    return joules / seconds, seconds, joules


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('run', type=Path)
    ap.add_argument('--label')
    a = ap.parse_args()
    d, label = a.run, a.label or a.run.name
    print('%s ktrace: off' % label)
    if not any('"workload_start"' in line for line in (d / 'workload.jsonl').read_text().splitlines()):
        print('%s workload did not start' % label)
        print('%s F3 limits: NOT MET (workload did not start)' % label)
        print('%s S4a readings: NOT MET (workload did not start)' % label)
        return
    slow = json.loads((d / ('slow-%s.json' % label)).read_text())
    for phase, limit in ONTIME.items():
        row = slow['phases'][phase]
        frames, on = row['frames'], row['on_time']
        if not frames:
            print('%s %-15s frames: not measured (no frames)' % (label, phase))
            continue
        pct = 100 * on / frames
        print('%s %-15s ontime %5.1f%% (%d/%d) | frames>=%d%% %s' % (
            label, phase, pct, on, frames, limit, 'PASS' if pct >= limit else 'FAIL'))
        if phase == 'space_switch':
            print('%s space_switch 2.0 target 94 %% (reading): %s' % (label, 'reached' if pct >= 94 else 'not reached'))
    print('%s not measured (ktrace: off): WindowServer main thread ID, on-core ms, CPU/frame, onP share, '
          'most-used CPU/share, thread-weighted MHz, chosen-core placement' % label)
    print('%s scheduler rings: %s' % (label, 'collected (rings*.csv); no ktrace-derived main-thread ID for placement'
                                      if any(d.glob('rings*.csv')) else 'not recorded (no rings*.csv)'))
    try:
        power = watts(d / 'cpuclk/power.txt')
    except OSError:
        power = None
    print('%s workload-window package power %s (epp0: 26.9 W)' % (
        label, '%.1f W over %.0f s (%.0f J)' % power if power else 'not computable'))
    try:
        so = re.search(r'self-off=(\d+)', (d / 'sched-status-end.txt').read_text())
    except OSError:
        so = None
    print('%s self-off %s' % (label, so[1] if so else 'not read (no sched-status-end.txt value)'))
    print('%s F3 limits: NOT MEASURED (CPU/frame, onP and MHz require scheduler ktrace)' % label)
    print('%s S4a readings: NOT MEASURED (onP and MHz require scheduler ktrace)' % label)


if __name__ == '__main__':
    main()
