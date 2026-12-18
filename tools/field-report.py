#!/usr/bin/env python3
"""Summary tables of a telemetry export (Field F6/F10, #877, #887; docs/field-reports.md "Long-running observation":
share summaries, not raw history). Reads export.json from `bigsurf.py field export --since 30d` and prints four
Markdown tables for the deciding issue's Findings, each row carrying the hours of use behind it:

  Table 1   battery life per usage class (on battery, display on/off, activity, brightness, refresh, app class,
            with pkg/core/gt/psys RAPL power from #907)
  Table 2   idle drain (display on and idle, display off, hibernated, across shutdown)
  Table 3   policy A/B over days (energy per active hour, stall and late counts, thermal cap trips per arm)
  Table 4   thermal headroom below the 95 C cap (per power source and display state)

  python3 -I tools/field-report.py EXPORT_DIR_OR_JSON [--idle-c0 PCT] [--cap-c C]

Reads nothing from refs/.
"""
import argparse
import json
import sys
import time
from pathlib import Path

IDLE_C0_PCT = 5.0   # a display-on segment whose mean C0 residency is below this counts as idle


def _wavg(rows, key, weight='dur_s'):
    v = [(r[key], r.get(weight) or r.get('dur_s')) for r in rows if r.get(key) is not None and (r.get(weight) or r.get('dur_s'))]
    w = sum(x for _, x in v)
    return sum(a * x for a, x in v) / w if w else None


def _rapl_mw(segs, dom):
    """Mean power in mW (numerically equal to mWh/h) for a RAPL domain across `segs`, integrating exact energy/time
    deltas when present and falling back to duration-weighted `<dom>_mw`."""
    e_key, s_key, mw_key = f'{dom}_mwh', f'{dom}_s', f'{dom}_mw'
    energy, secs = 0.0, 0.0
    for s in segs:
        if s.get(e_key) is not None and s.get(s_key):
            energy += s[e_key]
            secs += s[s_key]
        elif s.get(mw_key) is not None and s.get('dur_s'):
            energy += s[mw_key] * (s['dur_s'] / 3600)
            secs += s['dur_s']
    return energy / (secs / 3600) if secs else None


def bl_bucket(bl):
    if bl is None:
        return 'unknown'
    lo = min(75, int(bl // 25) * 25)
    return f'{lo}-{lo + 25} %'


def usage_state(seg, idle_c0=IDLE_C0_PCT):
    """(display, activity, brightness bucket, refresh, app) of a segment."""
    if seg.get('disp') == 0:
        return ('off', '-', '-', '-', '-')
    c0 = seg.get('c0_pct')
    activity = 'unknown' if c0 is None else 'idle' if c0 < idle_c0 else 'active'
    hz = '-' if seg.get('hz') is None else f'{seg["hz"]:g} Hz'
    return ('on', activity, seg.get('bl_bucket') or bl_bucket(seg.get('bl')), hz, seg.get('app') or 'absent')


def drain_rows(segments, idle_c0=IDLE_C0_PCT):
    """Table 1: on-battery segments grouped by usage class: hours, charge drain mW, V x I mW, RAPL domain mW
    (pkg/core/gt/psys), full-battery life hours, and V x I vs charge error."""
    groups = {}
    for s in segments:
        if s.get('ac') != 0 or not s.get('dur_s'):
            continue
        groups.setdefault(usage_state(s, idle_c0), []).append(s)
    rows = []
    for key, segs in sorted(groups.items()):
        hours = sum(s['dur_s'] for s in segs) / 3600
        timed_segs = [s for s in segs if s.get('mwh_drop') is not None]
        drop = sum(s['mwh_drop'] for s in timed_segs)
        timed = sum(s.get('mwh_s') or s['dur_s'] for s in timed_segs) / 3600
        drain = drop / timed if timed else None
        vi_pairs = [s for s in timed_segs if s.get('vi_mwh') is not None]
        vi = sum(s['vi_mwh'] for s in vi_pairs)
        full = [s['full_mwh'] for s in segs if s.get('full_mwh')]
        rows.append({
            'state': key, 'segments': len(segs), 'hours': hours, 'drain_mw': drain,
            'vi_mw': _wavg(segs, 'vi_mw', 'vi_s'),
            'pkg_mw': _rapl_mw(segs, 'pkg'), 'core_mw': _rapl_mw(segs, 'core'),
            'gt_mw': _rapl_mw(segs, 'gt'), 'psys_mw': _rapl_mw(segs, 'psys'),
            'full_hours': full[-1] / drain if full and drain and drain > 0 else None,
            'vi_vs_charge_pct': (vi - drop) / drop * 100 if drop > 0 and vi_pairs else None,
        })
    return rows


def idle_rows(segments, stops, hibernations=None, idle_c0=IDLE_C0_PCT):
    """Table 2: on-battery idle drain across four rows: display on and idle, display off, hibernated, and across
    shutdown. Hibernation stops may arrive via `hibernations` or `stops` with `kind == 'hibernated'`."""
    def seg_row(name, segs):
        sized = [s for s in segs if s.get('dur_s')]
        hours = sum(s['dur_s'] for s in sized) / 3600
        timed = [s for s in sized if s.get('mwh_drop') is not None]
        timed_h = sum(s.get('mwh_s') or s['dur_s'] for s in timed) / 3600
        drop = sum(s['mwh_drop'] for s in timed)
        soc_segs = [s for s in sized if s.get('soc0') is not None and s.get('soc1') is not None]
        soc_h = sum(s['dur_s'] for s in soc_segs) / 3600
        soc = sum(s['soc0'] - s['soc1'] for s in soc_segs)
        return {'state': name, 'segments': len(sized), 'hours': hours,
                'drain_mw': drop / timed_h if timed_h else None,
                'soc_per_h': soc / soc_h if soc_h else None}

    def stop_row(name, entries):
        valid = [x for x in entries if (x.get('off_s') or 0) > 0 and x.get('ac0') != 1 and x.get('ac1') != 1]
        hours = sum(x['off_s'] for x in valid) / 3600
        timed = [x for x in valid if x.get('mwh0') is not None and x.get('mwh1') is not None]
        timed_h = sum(x['off_s'] for x in timed) / 3600
        drop = sum(x['mwh0'] - x['mwh1'] for x in timed)
        soc_stops = [x for x in valid if x.get('soc0') is not None and x.get('soc1') is not None]
        soc_h = sum(x['off_s'] for x in soc_stops) / 3600
        soc = sum(x['soc0'] - x['soc1'] for x in soc_stops)
        return {'state': name, 'segments': len(valid), 'hours': hours,
                'drain_mw': drop / timed_h if timed_h else None,
                'soc_per_h': soc / soc_h if soc_h else None}

    battery = [s for s in segments if s.get('ac') == 0]
    hib_stops, shut_stops, seen = [], [], set()
    for x in list(hibernations or []) + list(stops or []):
        key = (x['from_t'], x['to_t'], x.get('kind')) if x.get('from_t') is not None and x.get('to_t') is not None else id(x)
        if key in seen:
            continue
        seen.add(key)
        if x.get('kind') == 'hibernated' or x.get('hibernated'):
            hib_stops.append(x)
        elif not x.get('restart'):
            shut_stops.append(x)
    return [
        seg_row('display on and idle', [s for s in battery if usage_state(s, idle_c0)[:2] == ('on', 'idle')]),
        seg_row('display off', [s for s in battery if s.get('disp') == 0]),
        stop_row('hibernated', hib_stops),
        stop_row('across shutdown', shut_stops),
    ]


def _seg_arm(seg, all_segs):
    """Arm label of a segment, matching field_reduce.resolve_arms when pre-aggregated segments omit `arm`."""
    if seg.get('arm'):
        return seg['arm']
    scheds = {s.get('sched_mode') for s in all_segs if s.get('sched_mode')}
    pmodes = {s.get('power_mode') for s in all_segs if s.get('power_mode')}
    sm, pm = seg.get('sched_mode'), seg.get('power_mode')
    if sm and pm:
        if len(scheds) > 1 and len(pmodes) <= 1:
            return sm
        if len(pmodes) > 1 and len(scheds) <= 1:
            return pm
        return sm if sm == pm else f'{sm}/{pm}'
    return sm or pm or 'unknown'


def _seg_days(seg):
    if seg.get('days'):
        return seg['days']
    out = set()
    for k in ('start_t', 'end_t'):
        if seg.get(k) is not None:
            out.add(time.strftime('%Y-%m-%d', time.localtime(seg[k])))
    return out


def arm_rows(segments, idle_c0=IDLE_C0_PCT):
    """Table 3: policy A/B comparison over days: distinct days, total hours, active hours, energy per active hour
    (on-battery charge drain plus pkg/core/gt/psys RAPL energy across AC and battery), stall and late counts, and
    thermal cap trips per arm."""
    groups = {}
    for s in segments:
        groups.setdefault(_seg_arm(s, segments), []).append(s)
    rows = []
    for arm, segs in sorted(groups.items()):
        days = set()
        for s in segs:
            days.update(_seg_days(s))
        hours = sum(s.get('dur_s') or 0 for s in segs) / 3600
        has_c0 = any(s.get('c0_pct') is not None for s in segs)
        active = [s for s in segs if s.get('disp') != 0 and s.get('dur_s')
                  and ((s.get('c0_pct') is not None and s['c0_pct'] >= idle_c0) if has_c0 else True)]
        active_hours = sum(s['dur_s'] for s in active) / 3600
        bat_act = [s for s in active if s.get('ac') == 0 and s.get('mwh_drop') is not None]
        bat_h = sum(s.get('mwh_s') or s['dur_s'] for s in bat_act) / 3600
        drain_act = sum(s['mwh_drop'] for s in bat_act) / bat_h if bat_h else None
        stalls = [s['stalls'] for s in segs if s.get('stalls') is not None]
        lates = [s['lates'] for s in segs if s.get('lates') is not None]
        trips = [s['trips'] for s in segs if s.get('trips') is not None]
        rows.append({
            'arm': arm, 'days': len(days), 'segments': len(segs), 'hours': hours, 'active_hours': active_hours,
            'drain_mwh_per_h': drain_act,
            'pkg_mwh_per_h': _rapl_mw(active, 'pkg'), 'core_mwh_per_h': _rapl_mw(active, 'core'),
            'gt_mwh_per_h': _rapl_mw(active, 'gt'), 'psys_mwh_per_h': _rapl_mw(active, 'psys'),
            'stalls': sum(stalls) if stalls else None,
            'lates': sum(lates) if lates else None,
            'trips': sum(trips) if trips else None,
        })
    return rows


def _pooled_p95(segs):
    """Exact pooled p95 temperature from per-segment `pkg_c_hist`, falling back to duration-weighted `pkg_c_p95`."""
    hist = {}
    for s in segs:
        for k, n in (s.get('pkg_c_hist') or {}).items():
            v = float(k)
            hist[v] = hist.get(v, 0) + int(n)
    if hist:
        total = sum(hist.values())
        target = min(total - 1, int(0.95 * total))
        acc = 0
        for v in sorted(hist):
            acc += hist[v]
            if acc > target:
                return v
    w = _wavg(segs, 'pkg_c_p95')
    if w is not None:
        return w
    p95 = [s['pkg_c_p95'] for s in segs if s.get('pkg_c_p95') is not None]
    return max(p95) if p95 else None


def thermal_rows(segments, cap_c=95):
    """Table 4: per power source and display state: hours, hottest package and core readings, pooled p95 package
    temp, minimum and p95 headroom below the cap, time within 5 C of the cap, and cap trips."""
    groups = {}
    for s in segments:
        key = ('AC' if s.get('ac') == 1 else 'battery' if s.get('ac') == 0 else 'unknown',
               'on' if s.get('disp') != 0 else 'off')
        groups.setdefault(key, []).append(s)
    rows = []
    for key, segs in sorted(groups.items()):
        pkg = [s['pkg_c_max'] for s in segs if s.get('pkg_c_max') is not None]
        core = [s['core_c_max'] for s in segs if s.get('core_c_max') is not None]
        pkg_p95 = _pooled_p95(segs)
        hottest = max(pkg + core) if pkg or core else None
        trips = [s['trips'] for s in segs if s.get('trips') is not None]
        rows.append({
            'state': key, 'hours': sum(s.get('dur_s') or 0 for s in segs) / 3600,
            'pkg_c_max': max(pkg) if pkg else None, 'pkg_c_p95': pkg_p95,
            'core_c_max': max(core) if core else None,
            'headroom_c': cap_c - hottest if hottest is not None else None,
            'headroom_p95_c': cap_c - pkg_p95 if pkg_p95 is not None else None,
            'near_cap_min': sum(s.get('near_cap_s') or 0 for s in segs) / 60,
            'trips': sum(trips) if trips else None,
        })
    return rows


def _f(v, fmt='{:.0f}'):
    return '-' if v is None else fmt.format(v)


def render(data, idle_c0=IDLE_C0_PCT, cap_c=None):
    segs = data.get('segments', [])
    cap = data.get('cap_c', 95) if cap_c is None else cap_c
    since = data.get('since_days', '?')
    since_s = f'{since:g}' if isinstance(since, (int, float)) else str(since)
    hibs, shuts = data.get('hibernations', []), data.get('shutdowns', [])
    out = [
        f'Telemetry export: {since_s} days, {data.get("samples", 0)} samples, {len(segs)} segments, '
        f'{len(data.get("gaps", []))} gaps over two periods, {len(hibs)} hibernations, {len(shuts)} recorder stops; '
        f'not yet recorded: {", ".join(data.get("absent", [])) or "none"}; recorder CPU at most '
        f'{_f(data.get("rusage_max_pct"), "{:.3f}")} % of one core.', '',
        '**Table 1: Battery life per usage class** (on battery)', '',
        '| display | activity | brightness | refresh | app | hours | drain mW | V x I mW | pkg mW | core mW | gt mW | psys mW | full battery h | V x I vs charge |',
        '|---|---|---|---|---|---|---|---|---|---|---|---|---|---|',
    ]
    for r in drain_rows(segs, idle_c0):
        out.append(
            '| ' + ' | '.join(r['state']) + f' | {r["hours"]:.2f} | {_f(r["drain_mw"])} | {_f(r["vi_mw"])} | '
            f'{_f(r["pkg_mw"])} | {_f(r["core_mw"])} | {_f(r["gt_mw"])} | {_f(r["psys_mw"])} | '
            f'{_f(r["full_hours"], "{:.1f}")} | {_f(r["vi_vs_charge_pct"], "{:+.1f} %")} |'
        )
    out += [
        '', '**Table 2: Idle drain** (on battery)', '',
        '| state | segments | hours | drain mW | charge %/h |',
        '|---|---|---|---|---|',
    ]
    for r in idle_rows(segs, shuts, hibs, idle_c0):
        out.append(
            f'| {r["state"]} | {r["segments"]} | {r["hours"]:.2f} | {_f(r["drain_mw"])} | '
            f'{_f(r["soc_per_h"], "{:.2f}")} |'
        )
    out += [
        '', '**Table 3: Policy A/B over days**', '',
        '| arm | days | hours | active h | drain mWh/h | pkg mWh/h | core mWh/h | gt mWh/h | psys mWh/h | stalls | lates | cap trips |',
        '|---|---|---|---|---|---|---|---|---|---|---|---|',
    ]
    for r in arm_rows(segs, idle_c0):
        out.append(
            f'| {r["arm"]} | {r["days"]} | {r["hours"]:.2f} | {r["active_hours"]:.2f} | '
            f'{_f(r["drain_mwh_per_h"])} | {_f(r["pkg_mwh_per_h"])} | {_f(r["core_mwh_per_h"])} | '
            f'{_f(r["gt_mwh_per_h"])} | {_f(r["psys_mwh_per_h"])} | '
            f'{_f(r["stalls"])} | {_f(r["lates"])} | {_f(r["trips"])} |'
        )
    out += [
        '', f'**Table 4: Thermal headroom** (cap {cap:g} C)', '',
        '| power | display | hours | package max C | package p95 C | core max C | headroom C | p95 headroom C | min within 5 C | cap trips |',
        '|---|---|---|---|---|---|---|---|---|---|',
    ]
    for r in thermal_rows(segs, cap):
        out.append(
            f'| {r["state"][0]} | {r["state"][1]} | {r["hours"]:.2f} | {_f(r["pkg_c_max"])} | '
            f'{_f(r["pkg_c_p95"])} | {_f(r["core_c_max"])} | {_f(r["headroom_c"])} | '
            f'{_f(r["headroom_p95_c"])} | {r["near_cap_min"]:.0f} | {_f(r["trips"])} |'
        )
    return '\n'.join(out) + '\n'


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('export', type=Path, help='the export run directory or its export.json')
    ap.add_argument('--idle-c0', type=float, default=IDLE_C0_PCT, help='C0 %% below which a display-on segment is idle')
    ap.add_argument('--cap-c', type=float, default=None, help='override thermal cap in C (default: export cap_c or 95)')
    args = ap.parse_args(argv)
    path = args.export / 'export.json' if args.export.is_dir() else args.export
    try:
        data = json.loads(path.read_text())
    except (OSError, ValueError) as e:
        print(f'field-report: {path}: {e}', file=sys.stderr)
        return 1
    sys.stdout.write(render(data, args.idle_c0, args.cap_c))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
