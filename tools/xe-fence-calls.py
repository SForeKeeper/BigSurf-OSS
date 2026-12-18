#!/usr/bin/env python3
"""Join #880 Metal calls to completed ordinary TTM kernel-fence waits on the recorded boot."""
import argparse
import json
import re
from pathlib import Path


def snapshot(path, boot, pid):
    lines = path.read_text().splitlines()
    if len(lines) < 4 or lines[1] != boot or lines[3] != str(pid):
        raise ValueError(f'{path.name}: boot or WindowServer PID mismatch')
    hdr = next((re.fullmatch(r'fence-history sample=(\d+) written=(\d+) dropped=(\d+)', l)
                for l in lines if l.startswith('fence-history')), None)
    if not hdr:
        raise ValueError(f'{path.name}: missing or busy kernel fence history')
    sample, written, dropped = map(int, hdr.groups())
    events = []
    for line in lines:
        if line.startswith('fence-span '):
            serial, proc, tid, begin, end = map(int, re.fullmatch(
                r'fence-span serial=(\d+) pid=(\d+) tid=(\d+) begin=(\d+) end=(\d+)', line).groups())
            if begin >= end or end > sample:
                raise ValueError(f'{path.name}: invalid fence interval')
            events.append(dict(serial=serial, pid=proc, tid=tid, begin=begin, end=end))
    origins = {}
    for line in lines:
        if line.startswith('fence-origin '):
            fields = dict((k, int(v)) for k, v in re.findall(r'([\w-]+)=(-?\d+)', line))
            serial = fields.pop('serial')
            if serial in origins:
                raise ValueError(f'{path.name}: duplicate fence origin')
            origins[serial] = fields
    if origins and set(origins) != {e['serial'] for e in events}:
        raise ValueError(f'{path.name}: unmatched fence origin')
    for event in events:
        if event['serial'] in origins:
            event['origin'] = origins[event['serial']]
    if [e['serial'] for e in events] != list(range(max(1, written - 15), written + 1)):
        raise ValueError(f'{path.name}: incomplete retained fence history')
    return sample, written, dropped, events


def qualify(run):
    boot, pid_s, _, _ = (run / 'metal-scene-arm.txt').read_text().split()
    pid = int(pid_s)
    before, written_before, dropped_before, _ = snapshot(run / 'ordinary-round-start-counters.txt', boot, pid)
    after, written_after, dropped_after, events = snapshot(run / 'ordinary-post-counters.txt', boot, pid)
    if before >= after or written_after < written_before or dropped_after < dropped_before:
        raise ValueError('nonmonotonic kernel fence snapshots')
    complete = written_after - written_before <= 16 and dropped_before == dropped_after
    calls = []
    for line in (run / 'metal-scene-fresh.log').read_text().splitlines():
        m = re.fullmatch(rf'pid {pid} NVMTL: #880 slowest encode call=(pass-begin|draw) created=(\d+) tid=(\d+) begin=(\d+) end=(\d+)', line)
        if not m:
            continue
        created, tid, begin, end = map(int, m.groups()[1:])
        if not (0 < tid and 0 < created <= begin < end):
            raise ValueError('invalid Metal caller interval')
        if not before <= begin < end <= after:
            continue
        overlap = [e for e in events if e['begin'] < end and begin < e['end']]
        caller = [e for e in overlap if (e['pid'], e['tid']) == (pid, tid)]
        inside = [e for e in caller if begin <= e['begin'] and e['end'] <= end]
        if inside:
            result = 'same-caller-contained'
        elif caller:
            result = 'partial-same-caller'
        elif complete:
            result = 'no-same-caller-fence-at-least-1ms'
        else:
            result = 'incomplete-history'
        calls.append(dict(kind=m[1], created=created, pid=pid, tid=tid, begin=begin, end=end,
                          result=result, contained=[e['serial'] for e in inside], overlapping_fences=overlap))
    return dict(boot=boot, pid=pid, kernel_samples=[before, after], complete_history=complete, calls=calls)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    try:
        print(json.dumps(qualify(parser.parse_args().run), indent=2))
    except (OSError, ValueError) as exc:
        parser.exit(2, f'{exc}\n')
