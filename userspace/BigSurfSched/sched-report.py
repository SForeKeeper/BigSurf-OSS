#!/usr/bin/env python3
"""Reduce an S6 recording or compare the baseline and trial reports for one app.

The existing scheduler reducer supplies the ktrace decoder, priority model,
availability-aware residency and power calculations. This entry point adds the
rule and process identity, override evidence and exact hook-counter deltas.
"""
import argparse
from collections import Counter, defaultdict
import csv
import importlib.util
import json
from pathlib import Path
import re
import tempfile

spec = importlib.util.spec_from_file_location('sched_metrics', Path(__file__).resolve().parents[2] / 'tools/sched-report.py')
metrics = importlib.util.module_from_spec(spec)
spec.loader.exec_module(metrics)


def read_json(path):
    return json.loads(path.read_text())


def read_places(path, phase):
    """Separate actual H1 decisions from H2/H3 records in the same sampled ring."""
    places = defaultdict(list)
    kinds = defaultdict(Counter)
    leave_us = []
    h1_ticks, lost = [], {}
    with path.open() as f:
        def records():
            for line in f:
                if line.startswith('#'):
                    m = re.fullmatch(r'# cpu=(\d+) lost=(\d+)\s*', line)
                    if m:
                        lost[int(m[1])] = int(m[2])
                else:
                    yield line
        for r in csv.DictReader(records()):
            tid = int(r['tid'])
            cls = metrics.ring_class(r['class'])
            kinds[r['kind'], cls]['records'] += 1
            if r['kind'] == 'leave':
                leave_us.append(int(r['time_us']))
            if r['kind'] == ('place' if phase == 'enforce' else 'shadow'):
                h1_ticks.append(int(r['ticks']))
            if r['kind'] == 'place':
                # TraceOverride is bit zero in Trace.hpp. b_cpu is H1's return value.
                places[tid].append((int(r['time_us']), int(r['b_cpu']),
                                    bool(int(r['flags'], 0) & 1), r['class']))
    if set(lost) != set(range(metrics.CPUS)):
        raise ValueError('rings.csv lacks the final loss count for every CPU')
    ring = {'kinds': kinds, 'leave_us': leave_us,
            'records': sum(k['records'] for k in kinds.values())}
    return ring, places, sorted(h1_ticks), lost


class NativeClasses(metrics.Classes):
    """The native QoS cohort is independent of the trial's sampled H1 class.
    Fixed-priority ABOVEUI needs the boot option and a perfcontrol observation.
    """
    def __init__(self, decoded, above_ui):
        super().__init__(decoded, None)
        self.above_ui = above_ui

    def at(self, tid, pri, base=-1):
        cls, source = super().at(tid, pri, base)
        if base == -1 and self.d.base_pri.get(tid):
            base = self.d.base_pri[tid].most_common(1)[0][0]
        if (self.above_ui and 63 < base < metrics.REALTIME_PRI and pri < metrics.REALTIME_PRI
                and source not in ('idle', 'kernel_task') and self.d.votes.get(tid)
                and self.d.votes[tid].most_common(1)[0][0] == 8):
            return 'interactive', 'native ABOVEUI'
        return cls, source


def counter_fields(line):
    return {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}


def hook_cost(before, after, h1_ticks, phase):
    other_calls = 'shadow_calls' if phase == 'enforce' else 'enforce_calls'
    def counters(path):
        lines = path.read_text().splitlines()
        totals = next((x for x in lines if x.startswith(f'window_totals phase={phase} ')), '')
        clock = next((x for x in lines if x.startswith('clock_ticks=')), '')
        result = counter_fields(totals + ' ' + clock)
        hook = next((x for x in lines if x.startswith('hook: ')), '')
        result[other_calls] = counter_fields(hook)[other_calls]
        return result
    a, b = counters(before), counters(after)
    delta = {k: b[k] - a[k] for k in b.keys() & a.keys()}
    required = {'clock_ns', 'clock_ticks', 'h1_n', 'h2_n', 'h1_ticks', 'h2_ticks', 'place_ticks'}
    if not required <= delta.keys() or min(delta.values()) < 0 or min(delta['clock_ns'], delta['clock_ticks']) == 0:
        raise ValueError('missing or reset hook timing counters')
    scale = delta['clock_ns'] / delta['clock_ticks']
    def mean(cost, count):
        return delta[cost] * scale / delta[count] if delta[count] else None
    return {'phase': phase, 'other_phase_calls': delta[other_calls], 'h1_decisions': delta['h1_n'], 'h2_decisions': delta['h2_n'],
            'h1_mean_ns': mean('h1_ticks', 'h1_n'), 'h2_mean_ns': mean('h2_ticks', 'h2_n'),
            'stock_mean_ns' if phase == 'shadow' else 'handover_mean_ns': mean('place_ticks', 'h1_n'),
            'h1_samples': len(h1_ticks),
            'h1_p99_ns': metrics.pct(h1_ticks, 99) * scale if h1_ticks else None}


def process_paths(path):
    result = {}
    for line in path.read_text().splitlines():
        fields = line.strip().split(None, 1)
        if len(fields) == 2 and fields[0].isdigit() and fields[1].startswith('/'):
            result[int(fields[0])] = fields[1]
    return result


def app_readings(session, decoded, classes, switches, places):
    """Account each switch/priority interval once on its actual CPU. Helpers of a
    known executable roll up to its outer app. Keep short-lived processes under
    their recorded ktrace name when neither endpoint identifies their image.
    """
    readings = defaultdict(Counter)
    current = {}
    def charge(cpu, end):
        if cpu in current:
            start, tid, cls = current[cpu]
            if cls != 'idle':
                kind = metrics.cluster(cpu)
                counts = readings[tid]
                ns = max(0, end - start)
                counts[kind + '_ns'] += ns
                if (cls, kind) in (('interactive', 'E'), ('background', 'P')):
                    counts[cls + '_on_' + kind + '_ns'] += ns
    switches.seek(0)
    while data := switches.read(metrics.REC.size):
        t, cpu, tid, pri, base = metrics.REC.unpack(data)
        cpu &= ~metrics.REPRI
        if cpu in current:
            t = max(t, current[cpu][0])
        charge(cpu, t)
        current[cpu] = (t, tid, classes.at(tid, pri, base)[0])
    for cpu in current:
        charge(cpu, decoded.last)
    for tid, t0, t1, _ in decoded.wake:
        readings[tid]['longest_wait_ns'] = max(readings[tid]['longest_wait_ns'], t1 - t0)
    before, after = (process_paths(session / f'processes-{x}.txt') for x in ('before', 'after'))
    apps, threads = defaultdict(Counter), []
    for tid, counts in readings.items():
        name, pid = decoded.owner.get(tid, ('?', -1))
        path = before.get(pid) or after.get(pid)
        if path and ((pid in after and after[pid] != path) or not Path(path).name.startswith(name)):
            path = None
        app = app_key(path) if path else name
        counts['moves'] = decoded.moves[tid]
        for _, cpu, overridden, cls in places.get(tid & 0xffffffff, ()):
            if overridden and 0 <= cpu < metrics.CPUS:
                counts['override_' + metrics.cluster(cpu)] += 1
                counts['override_' + cls] += 1
        total = apps[app]
        for k, v in counts.items():
            if k == 'longest_wait_ns':
                total[k] = max(total[k], v)
            else:
                total[k] += v
        threads.append(dict(counts, tid=tid, process=name, pid=pid, app=app))
    def rank(rows):
        return {k: sorted((r for r in rows if r.get(k)), key=lambda r: -r[k])[:10]
                for k in ('interactive_on_E_ns', 'background_on_P_ns', 'moves', 'longest_wait_ns')}
    return apps, {'threads': rank(threads), 'apps': rank([dict(v, app=k) for k, v in apps.items()])}


def battery_readings(path):
    """SAMPowerSource publishes zero telemetry when SampleValid is false.
    Only a complete, valid update supplies both the source and discharge reading.
    """
    sources, watts = set(), []
    valid = invalid = 0
    for block in re.split(r'^\d+\s*$', path.read_text(), flags=re.M)[1:]:
        fields = dict(re.findall(r'"(SampleValid|ExternalConnected|Voltage|Amperage)" = (\S+)', block))
        if (fields.get('SampleValid') != 'Yes' or fields.get('ExternalConnected') not in ('Yes', 'No')
                or 'Voltage' not in fields or 'Amperage' not in fields):
            invalid += 1
            continue
        valid += 1
        on_ac = fields['ExternalConnected'] == 'Yes'
        sources.add(on_ac)
        if not on_ac:
            ma = int(fields['Amperage'])
            if ma >= 1 << 63:
                ma -= 1 << 64
            watts.append(int(fields['Voltage']) * -ma / 1e6)
    source = 'AC' if sources == {True} else 'battery' if sources == {False} else 'unknown or mixed'
    result = {'measured': bool(watts), 'samples': len(watts), 'valid': valid, 'invalid': invalid}
    if watts:
        result['watts'] = sum(watts) / len(watts)
    return source, result


def app_key(path):
    return path.split('.app/', 1)[0] + '.app' if '.app/' in path else path


def matched_apps(session, side, rules):
    # Resolve a live rule using the full executable path from ps. Rule selectors
    # and executable paths may both contain spaces.
    paths = process_paths(session / f'processes-{side}.txt')
    matches = defaultdict(set)
    for line in (session / f'apps-{side}.txt').read_text().splitlines():
        match = re.fullmatch(r'  pid (\d+) (perf|eco) by (.*)', line)
        if match:
            pid, setting, evidence = match.groups()
            path = paths.get(int(pid))
            for rule in rules['apps']:
                if path and setting == rule['class'] and any(
                    evidence == f'{key}:{rule[key]} {path}' for key in ('path', 'bundle', 'team') if key in rule
                ):
                    matches[app_key(path)].add(setting)
                    break
    return {app: sorted(settings) for app, settings in matches.items()}


def check_duration(requested, observed):
    # The first and last scheduler events can fall just inside ktrace's timer.
    if requested <= 0 or abs(requested - observed) > min(1., requested * .02):
        raise ValueError(f'ktrace covers {observed:g}s of the requested {requested:g}s')


def reduce(session):
    meta = read_json(session / 'capture.json')
    if meta['exit']:
        raise ValueError('capture failed; inspect driver.txt and recorder diagnostics')
    rules = read_json(session / 'rules-before.json')
    if rules != read_json(session / 'rules-after.json'):
        raise ValueError('active rules changed during capture')
    def status(side):
        # The first mode= in this sysctl is the boot argument; the policy mode follows gen=.
        fields = dict(re.findall(r'\b(\w+)=([\w.-]+)', (session / f'status-{side}.txt').read_text()))
        result = {k: fields[k] for k in ('build', 'layout', 'mode', 'enable', 'policy', 'acting', 'gen', 'publications', 'rejections')}
        result['aboveui'] = fields.get('aboveui', 'off')
        result['boot'] = (session / f'boot-{side}.txt').read_text().strip()
        return result
    state = status('before')
    if state != status('after') or state['mode'] not in ('performance', 'balanced', 'saver'):
        raise ValueError('policy mode, build, layout or hook state changed or was unavailable')
    if state['enable'] not in ('enforce', 'shadow') or state['layout'] != 'B':
        raise ValueError('review recording requires layout B and an active hook on this build')
    publications, trial_files, matches = {}, {}, {}
    for side in ('before', 'after'):
        daemon = (session / f'daemon-{side}.txt').read_text()
        accepted = re.search(r'^kext policy: (.*)$', daemon, re.M)
        published = re.search(r'^published: gen=(\d+) .* overrides=(\d+) excess=(\d+)$', daemon, re.M)
        if not accepted or not published:
            raise ValueError(f'missing {side} policy publication')
        fields = dict(re.findall(r'(\w+)=([^ ]+)', accepted[1]))
        if (fields['gen'] != published[1] or any(fields[k] != state[k] for k in ('gen', 'publications', 'rejections'))
                or fields['source'] != state['policy'] or fields['last_error'] != 'none'
                or fields['overrides'] != published[2]
                or any(int(n) for n in (fields['stale'], fields['dropped'], published[3]))):
            raise ValueError(f'incomplete or inconsistent {side} policy publication')
        publications[side] = dict(fields, published_gen=published[1], excess=published[3])
        rules_line = next((line for line in daemon.splitlines() if line.startswith('rules: ')), None)
        if rules_line is None:
            raise ValueError('missing daemon rules status')
        trial = re.search(r'; trying (.+) until restart$', rules_line)
        trial_files[side] = trial[1] if trial else None
        matches[side] = matched_apps(session, side, rules)
    if trial_files['before'] != trial_files['after'] or matches['before'] != matches['after']:
        raise ValueError('trial or live app matches changed during capture')
    # Generation and publication counts describe continuity within a capture.
    # A successful rules try can advance both between baseline and trial.
    for k in ('gen', 'publications', 'rejections'):
        del state[k]
    persisted = (session / 'persisted-before.txt').read_text().split()[0]
    if persisted != (session / 'persisted-after.txt').read_text().split()[0]:
        raise ValueError('persisted rules changed during capture')
    found, _, stats_files = metrics.find_inputs(session)
    missing = [name for name in ('ktrace', 'snapshot', 'energy', 'power') if found[name] is None]
    if missing:
        raise ValueError('missing recording inputs: ' + ', '.join(missing))
    ring, places, h1_ticks, lost = read_places(session / 'rings.csv', state['enable'])
    stats = [metrics.read_stats(path) for path in stats_files]
    if len(stats) != 2 or not all(stats):
        raise ValueError('both hook snapshots are required')
    state['trace_keep'] = stats[0]['trace_keep']
    if state['trace_keep'] != stats[1]['trace_keep']:
        raise ValueError('ring sampling rate changed during capture')
    state['power'], battery = battery_readings(found['power'])
    power_metrics = metrics.m5(dict(found, power=None))
    power_metrics['battery'] = battery
    report = {'session': str(session.resolve()), 'scenario': meta['scenario'], 'seconds': meta['seconds'],
              'workload': meta['workload'], 'state': state, 'rules': rules, 'publications': publications,
              'persisted': persisted, 'trial_file': trial_files['before'], 'matches': matches['before'], 'ring_lost': sum(lost.values())}
    with tempfile.TemporaryFile() as spool:
        d = metrics.Decode(spool, metrics.read_snapshot(found['snapshot']))
        for ev in metrics.kts.events(metrics.kts.lines(found['ktrace'], strict=True)):
            if ev[1] == 'TRACE_LOST_EVENTS':
                raise ValueError('ktrace reported lost events')
            d.feed(ev)
        if not d.switches or d.last <= d.first:
            raise ValueError('ktrace contains no usable scheduler interval')
        d.finish()
        seconds = (d.last - d.first) / metrics.NS
        check_duration(meta['seconds'], seconds)
        # Compare the native QoS cohort in both windows. A trial can change H1's
        # chosen class without changing any of the underlying runnable waits.
        classes = NativeClasses(d, state['aboveui'] == 'on')
        spool.seek(0)
        _, m2, m3, _, _, _, _ = metrics.replay(spool, classes, d.last)
        apps, top = app_readings(session, d, classes, spool, places)
    def residency(counts, key):
        yes, total = counts
        return {key: yes / total if total else None, 'counted_s': total / metrics.NS}
    report.update(window_s=seconds, apps=apps, top=top, M1=metrics.m1(d, classes),
                  M2=residency(m2['interactive'], 'share_P'),
                  M3=residency([sum(m3[c][i] for c in ('utility', 'background')) for i in (0, 1)], 'share_E'),
                  M4=metrics.m4(d, classes, seconds, ring, stats), M5=power_metrics,
                  M6=hook_cost(session / 'stats-before.txt', session / 'stats-after.txt', h1_ticks, state['enable']),
                  M7={'applicable': False, 'layout': 'B', 'reason': 'separate P/E run queues'})
    other_kind = 'shadow' if state['enable'] == 'enforce' else 'place'
    report['M6']['other_phase_samples'] = sum(n['records'] for (kind, _), n in ring['kinds'].items() if kind == other_kind)
    leaves = report['M4']['forced_leaves']
    if int(seconds) and leaves.get('leaves') == 0 and report['M4']['forced_leaves_median'] is None:
        report['M4']['forced_leaves_median'] = {'per_s': 0, 'seconds': int(seconds), 'source': 'stats'}
    return report


def compare(a, b, app):
    for field in ('scenario', 'seconds', 'workload', 'state'):
        if a[field] != b[field]:
            raise ValueError(f'{field} differs between recordings')
    if a['ring_lost'] or b['ring_lost']:
        raise ValueError('ring records were lost in a comparison window')
    if a['state']['power'] == 'unknown or mixed':
        raise ValueError('a fixed power source is required for this comparison')
    if (a['state']['enable'], a['state']['policy'], a['state']['acting']) != ('enforce', 'daemon', 'yes'):
        raise ValueError('the review trial requires the daemon policy in enforce mode')
    for window in (a, b):
        check_duration(window['seconds'], window['window_s'])
        if window['M6']['other_phase_calls'] or window['M6']['other_phase_samples']:
            raise ValueError('both shadow and enforce ran during the comparison window')
        pubs = window['publications']
        for pub in (pubs['before'], pubs['after']):
            if (pub['gen'] != pub['published_gen'] or pub['last_error'] != 'none'
                    or any(int(pub[k]) for k in ('stale', 'dropped', 'excess'))):
                raise ValueError(f"incomplete publication in {window['session']}")
        if any(pubs['before'][k] != pubs['after'][k] for k in ('gen', 'publications', 'rejections')):
            raise ValueError('publication changed within the comparison window')
    if a['persisted'] != b['persisted'] or a['rules'] == b['rules'] or not b['trial_file']:
        raise ValueError('comparison requires changed active rules from rules try and unchanged persisted rules')
    target = b['matches'].get(app, [])
    if len(target) != 1 or a['matches'].get(app, []) == target:
        raise ValueError('trial must change the matched class for the selected app')
    cls = {'perf': 'interactive', 'eco': 'background'}[target[0]]
    if not b['apps'][app].get('override_' + cls):
        raise ValueError(f'no sampled {cls} override placement for {app}')
    if any(w['M1']['interactive']['p99_us'] is None or w['M2']['share_P'] is None
           or w['M3']['share_E'] is None for w in (a, b)):
        raise ValueError('comparison lacks a measured QoS guard')
    def values(r):
        x = r['apps'][app]
        total = x.get('P_ns', 0) + x.get('E_ns', 0)
        return {'app_E_share': x.get('E_ns', 0) / total if total else None,
                'app_moves_per_s': x.get('moves', 0) / r['window_s'],
                'app_override_P': x.get('override_P', 0), 'app_override_E': x.get('override_E', 0),
                'interactive_p99_us': r['M1']['interactive']['p99_us'],
                'interactive_share_P': r['M2']['share_P'], 'background_utility_share_E': r['M3']['share_E'],
                'moves_per_s': r['M4']['moves_per_s'], 'threads_above_limit': r['M4']['threads_above_limit'],
                'median_leaves_per_s': (r['M4']['forced_leaves_median'] or {}).get('per_s'),
                'package_W': r['M5']['package'].get('watts'),
                'battery_W': r['M5']['battery'].get('watts'), 'h1_mean_ns': r['M6']['h1_mean_ns'],
                'h1_p99_ns': r['M6']['h1_p99_ns'], 'h2_mean_ns': r['M6']['h2_mean_ns'],
                'mispull_share': r['M7'].get('share')}
    first, second = values(a), values(b)
    return {'baseline': a['session'], 'trial': b['session'], 'app': app, 'scenario': a['scenario'],
            'persisted_rules_unchanged': a['persisted'] == b['persisted'],
            'active_rules_changed': a['rules'] != b['rules'],
            'metrics': {k: {'baseline': v, 'trial': second[k],
                            'delta': second[k] - v if v is not None and second[k] is not None else None}
                        for k, v in first.items()}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cmds = parser.add_subparsers(dest='command', required=True)
    reduce_cmd = cmds.add_parser('reduce')
    reduce_cmd.add_argument('session', type=Path)
    reduce_cmd.add_argument('--out', type=Path, help='JSON file; defaults to SESSION/report.json')
    comparison = cmds.add_parser('compare')
    comparison.add_argument('baseline', type=Path, help='baseline report.json')
    comparison.add_argument('trial', type=Path, help='trial report.json')
    comparison.add_argument('--app', required=True, help='exact key under apps in both reports')
    comparison.add_argument('--out', type=Path)
    args = parser.parse_args()
    try:
        if args.command == 'reduce':
            result, output = reduce(args.session), args.out or args.session / 'report.json'
        else:
            result, output = compare(read_json(args.baseline), read_json(args.trial), args.app), args.out
        encoded = json.dumps(result, indent=2, allow_nan=False) + '\n'
        if output:
            output.write_text(encoded)
            print(output)
        else:
            print(encoded, end='')
    except (OSError, KeyError, ValueError, RuntimeError) as error:
        parser.exit(1, f'{parser.prog}: {error}\n')


if __name__ == '__main__':
    main()
