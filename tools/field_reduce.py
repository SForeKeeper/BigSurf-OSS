"""Reductions of a field run (#871; Field F5a #884) and long-running F6/F10 telemetry (#877, #887):
- field run packet reductions (flips, pre-window, samples, Metal stats, stalls, checks, atos frames, redaction);
- telemetry export reducers: daily .jsonl/.jsonl.gz rotation reading, segmentation across power/display/mode/app/gap/
  hibernation boundaries, per-segment RAPL/battery/thermal/stall/late aggregates, and hibernation/shutdown stops.
tools/field.py packet/export and tools/field-report.py consume these; timing reducers come from tools/frame-budget.py.
"""
import hashlib
import importlib.util
import json
import math
import os
import re
import subprocess
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

_fb = None


def frame_budget():
    """tools/frame-budget.py as a module (its file name has a hyphen)."""
    global _fb
    if _fb is None:
        spec = importlib.util.spec_from_file_location('bigsurf_frame_budget', ROOT / 'tools/frame-budget.py')
        _fb = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_fb)
    return _fb


# ---------------------------------------------------------------- signatures

def fnv1a(text):
    h = 2166136261
    for b in text.encode():
        h = ((h ^ b) * 16777619) & 0xffffffff
    return h


def sig6(signature):
    """The 6 hex digits a run directory's name carries (userspace/BigSurfField/Run.hpp sig6)."""
    return ('%08x' % fnv1a(signature))[:6]


SIG_VOLATILE = (
    (re.compile(r'0x[0-9a-fA-F]+'), '0x'),                                   # addresses, handles
    (re.compile(r'\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b'), '<uuid>'),
    (re.compile(r'\[\d+\]'), ''),                                             # name[pid]
    (re.compile(r'\b(pid|tid|seq|boot)=\S+'), r'\1='),
    (re.compile(r'\+\s*\d+\b'), ''),                                          # frame offsets
    (re.compile(r'\b\d{4,}\b'), '#'),                                         # counts, ticks, sizes
)


def signature(kind, *parts):
    """A stable signature: the same problem in another process, boot or build gives the same text."""
    out = []
    for p in parts:
        p = str(p)
        for rx, rep in SIG_VOLATILE:
            p = rx.sub(rep, p)
        out.append(' '.join(p.split()))
    return ':'.join([kind] + out)


# ---------------------------------------------------------------- readings

def read_text(run, rel, limit=1 << 20):
    p = Path(run) / rel
    try:
        with open(p, 'rb') as f:
            return f.read(limit).decode(errors='replace')
    except OSError:
        return None


def read_json(run, rel):
    t = read_text(run, rel)
    if t is None:
        return None
    try:
        return json.loads(t)
    except ValueError:
        return None


def incident(run):
    """incident.json with note.json (the note and category added after the mark) over it."""
    inc = read_json(run, 'incident.json') or {}
    note = read_json(run, 'note.json')
    if note:
        if note.get('category'):
            inc['category'] = note['category']
            inc['signature'] = 'owner:' + note['category']
        if note.get('note'):
            inc['note'] = note['note']
    return inc


def flip_timing(run, inc, before_s=10.0, after_s=2.0):
    """The kernel flip ring at the mark: how far back it reaches, interval percentiles in the seconds before and
    after the mark, and the phase split of the slow commits (frame-budget.py flip_phases)."""
    path = Path(run) / 'snap/flips.bin'
    if not path.is_file():
        return None
    fb = frame_budget()
    try:
        samples, recorded = fb.read_flip_dump(str(path))
    except ValueError as e:
        return {'error': str(e)}
    tb = inc.get('timebase') or {'numer': 1, 'denom': 1}
    ns = lambda t: t * tb['numer'] / tb['denom']
    mark = ns(inc.get('tick', 0))
    out = {'samples': len(samples), 'recorded': recorded}
    if not samples:
        return out
    out['span_before_mark_s'] = round((mark - ns(samples[0][0])) / 1e9, 3)
    windows = [('before', mark - before_s * 1e9, mark), ('after', mark, mark + after_s * 1e9)]
    for name, a, b in windows:
        ts = [ns(s[0]) for s in samples if a <= ns(s[0]) <= b]
        iv = [(y - x) / 1e6 for x, y in zip(ts, ts[1:])]
        out[f'interval_ms_{name}'] = fb.stats(iv)
    out['phases'] = fb.flip_phases(samples, recorded, windows, ns)
    return out


def jsonl(text):
    """The JSON objects of a JSON-lines text; a torn last line (an unclean shutdown mid-write) is skipped."""
    out = []
    for line in (text or '').splitlines():
        try:
            v = json.loads(line)
        except ValueError:
            continue
        if isinstance(v, dict):
            out.append(v)
    return out


def _mean(values):
    v = [x for x in values if x is not None]
    return sum(v) / len(v) if v else None


def _column(rows, key, i):
    return [r[key][i] if isinstance(r.get(key), list) and i < len(r[key]) else None for r in rows]


def pre_window(run, inc, minutes=10, bucket_s=30):
    """F1 (#872): the recorder's 1 Hz window before the mark (pre/window-1hz.jsonl) as one row per `bucket_s`:
    GT act MHz (mean, max), RC6 %, per-core load % and busy MHz (means), VM pressure level (max). Also how far the
    window reaches and its largest gap. None when the run has no window."""
    rows = [r for r in jsonl(read_text(run, 'pre/window-1hz.jsonl', 8 << 20)) if r.get('k') == 's']
    if not rows:
        return None
    t_mark = inc.get('t') or rows[-1]['t']
    rows = sorted((r for r in rows if t_mark - minutes * 60 <= r.get('t', 0) <= t_mark), key=lambda r: r['t'])
    if not rows:
        return {'error': 'no window samples in the minutes before the mark'}
    gaps = [b['t'] - a['t'] for a, b in zip(rows, rows[1:])]
    ncpu = max(len(r.get('load') or r.get('mhz') or []) for r in rows)
    out = {'bucket_s': bucket_s, 'samples': len(rows), 'span_s': round(t_mark - rows[0]['t'], 1),
           'max_gap_s': round(max(gaps), 1) if gaps else None, 'rows': []}
    buckets = {}
    for r in rows:
        buckets.setdefault(max(0, math.ceil((t_mark - r['t']) / bucket_s) - 1), []).append(r)   # (0, 30] s is row 0
    rnd = lambda v, d=1: None if v is None else round(v / d)
    for b in sorted(buckets, reverse=True):
        rs = buckets[b]
        gt = [x for x in _column(rs, 'gt', 0) if x is not None]
        out['rows'].append({
            'from_s': -(b + 1) * bucket_s, 'to_s': -b * bucket_s, 'n': len(rs),
            'gt_mhz': rnd(_mean(gt)), 'gt_max': max(gt) if gt else None,
            'rc6_pct': rnd(_mean(_column(rs, 'rc6', 0)), 10),
            'load_pct': [rnd(_mean(_column(rs, 'load', i)), 10) for i in range(ncpu)],
            'mhz': [rnd(_mean(_column(rs, 'mhz', i))) for i in range(ncpu)],
            'mp': max((r['mp'] for r in rs if r.get('mp') is not None), default=None)})
    return out


def sample_hot(run, rel, top=8):
    """A `sample` file: the main thread's heaviest path (frame-budget.py sample_main_path), its classification and
    the frames with their share of the samples."""
    text = read_text(run, rel, 8 << 20)
    if text is None:
        return None
    fb = frame_budget()
    total, path = fb.sample_main_path(text)
    row = fb.classify_sample(total, path, waiting=fb.sample_main_waiting(text))
    frames = [{'function': f, 'module': m, 'percent': round(100.0 * n / total, 1) if total else None}
              for n, f, m in path[-top:]]
    return {'samples': total, 'row': row, 'hot': frames}


def metal_lines(run, inc, window_s=10):
    """`#428 frame stats` and waits lines of the Metal plugin's log (nvmtl.log, before and after the mark)."""
    lines = []
    for rel in ('snap/nvmtl.log', 'post/nvmtl-after.log'):
        text = read_text(run, rel) or ''
        lines += [l for l in text.splitlines() if '#428 frame stats' in l]   # its waits lines included
    seen, out = set(), []
    for l in lines:
        if l not in seen:
            seen.add(l)
            out.append(l)
    return out[-12:]


def stalls(run, inc):
    """frame-budget.py everyday_stalls of the run's stall.log tail, the stalls of the mark's boot."""
    d = Path(run) / 'snap'
    if not (d / 'stall.log').is_file():
        return None
    try:
        r = frame_budget().everyday_stalls(str(d))
    except Exception as e:   # a tail cut mid-line or without its start line
        return {'error': f'{type(e).__name__}: {e}'}
    boot = (inc.get('boot') or '').upper()
    rows = [s for s in r.get('stalls', []) if str(s.get('boot', '')).replace('-', '').upper().startswith(boot)]
    return {'stalls': rows[-10:], 'forced': len(r.get('forced', []))}


# ---------------------------------------------------------------- checks

def evaluate_checks(run, rows):
    """Every check row with its value and verdict: normal, NOT NORMAL, or could not be read (file missing) /
    not found (the file has no such value)."""
    out = []
    for row in rows:
        text = read_text(run, row['file'])
        if text is None:
            value, state = None, 'could not be read'
        else:
            m = re.search(row['regex'], text, re.M)
            value = (m.group(1) if m.groups() else m.group(0)) if m else None
            if value is None:
                state = 'not found'
            else:
                state = 'normal' if re.fullmatch(row['normal'], value) else 'NOT NORMAL'
        out.append({'id': row['id'], 'what': row['what'], 'value': value, 'normal': row['normal'], 'state': state,
                    'file': row['file']})
    return out


def boot_args_diff(running, everyday):
    """Tokens added to and missing from the everyday boot-args (config/everyday-args.txt)."""
    a, b = running.split(), everyday.split()
    return {'added': [t for t in a if t not in b], 'missing': [t for t in b if t not in a], 'equal': a == b}


# ---------------------------------------------------------------- frames to source

IMAGE_LINE = re.compile(r'^\s*(0x[0-9a-f]+)\s+-\s+0x[0-9a-f]+\s+\+?(\S+).*?<([0-9A-Fa-f-]{36})>\s+(\S.*)$')
FRAME_LINE = re.compile(r'\(in (\S+)\)\s*\+\s*\d+\s*\[(0x[0-9a-f]+)\]')


def binary_images(text):
    """`sample` Binary Images: module -> (load address, UUID)."""
    out = {}
    in_images = False
    for line in text.splitlines():
        if line.startswith('Binary Images'):
            in_images = True
            continue
        if in_images:
            m = IMAGE_LINE.match(line)
            if m:
                out[m.group(2)] = (m.group(1), m.group(3).upper())
    return out


def build_products(root=ROOT):
    """UUID -> product binary of every build under build/ that recorded product UUIDs (bigsurf-build.json)."""
    out = {}
    for rec in sorted((root / 'build').glob('*/bigsurf-build.json')):
        try:
            data = json.loads(rec.read_text())
        except (OSError, ValueError):
            continue
        for product, facts in data.get('products', {}).items():
            if facts.get('uuid'):
                path = rec.parent / product
                if product.endswith('.kext'):
                    path = path / 'Contents/MacOS' / Path(product).stem
                out[facts['uuid'].upper()] = path
    return out


def repo_relative(location, root=ROOT):
    """atos's `file.c:123` (an absolute path of the build machine) as a repository path."""
    m = re.match(r'^(.*):(\d+)$', location)
    if not m:
        return location
    path, line = m.groups()
    for top in ('kexts/', 'drivers/', 'userspace/', 'tools/'):
        at = path.find('/' + top)
        if at >= 0:
            return f'{path[at + 1:]}:{line}'
    return location


def resolve_frames(text, products, atos=None, limit=12):
    """Frames of our own images in a sample, resolved with atos against the build whose UUID matches."""
    images = binary_images(text)
    run_atos = atos or (lambda binary, load, addrs: subprocess.run(
        ['atos', '-o', str(binary), '-l', load, *addrs], capture_output=True, text=True, timeout=60).stdout.splitlines())
    wanted = {}
    for m in FRAME_LINE.finditer(text):
        module, addr = m.groups()
        if module in images and images[module][1] in products:
            wanted.setdefault(module, [])
            if addr not in wanted[module] and len(wanted[module]) < limit:
                wanted[module].append(addr)
    out, unresolved = [], sorted({m.group(1) for m in FRAME_LINE.finditer(text)
                                  if m.group(1) in images and images[m.group(1)][1] not in products
                                  and is_ours(m.group(1))})
    for module, addrs in sorted(wanted.items()):
        load, uuid = images[module]
        for addr, line in zip(addrs, run_atos(products[uuid], load, addrs)):
            loc = re.search(r'\(([^()]+:\d+)\)\s*$', line)
            out.append({'module': module, 'address': addr, 'symbol': line.split(' (in ')[0].strip(),
                        'source': repo_relative(loc.group(1)) if loc else None})
    return {'frames': out, 'no_matching_build': unresolved}


def is_ours(module):
    return module.startswith(('BigSurf', 'bigsurf', 'TypeCover', 'Voodoo', 'SAM', 'Lunar'))


# ---------------------------------------------------------------- redaction

IDENTITY_KEYS = {'IOPlatformSerialNumber', 'IOPlatformUUID', 'serial-number', 'SerialNumber', 'Serial', 'MLB',
                 'ROM', 'SystemUUID', 'system-id', 'board-serial', 'IOPlatformSerialNumberValue'}
MAC = re.compile(r'\b(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b')
HOME = re.compile(r'/Users/(?!Shared/)[^/\s"\']+')


def token(value, salt, kind):
    return f'{kind}-' + hashlib.sha256((salt + '\0' + value).encode()).hexdigest()[:8]


def redact(obj, salt, level='light'):
    """The packet as it may leave the device: at `light`, home paths become ~, the machine identity keys are
    dropped, and the own network names and MAC addresses become stable salted tokens. `off` returns obj as it is;
    `strict` also drops process names in stacks (frames keep their module). Raw files are never changed."""
    if level == 'off':
        return obj

    def walk(o, key=None):
        if isinstance(o, dict):
            return {k: walk(v, k) for k, v in o.items() if k not in IDENTITY_KEYS}
        if isinstance(o, list):
            return [walk(v, key) for v in o]
        if isinstance(o, str):
            if key and 'ssid' in key.lower() and o and not MAC.fullmatch(o):   # the own network's name
                return token(o, salt, 'net')
            s = HOME.sub('~', o)
            s = MAC.sub(lambda m: token(m.group(0).lower().replace('-', ':'), salt, 'mac'), s)
            if level == 'strict' and key == 'function':
                return '<function>'
            return s
        return o
    return walk(obj)


# ---------------------------------------------------------------- the occurrence line of a filed issue

OCCURRENCE = re.compile(r'^- Field signature: `([^`]*)`.*$', re.M)


def occurrence_line(sig, count, run):
    return f'- Field signature: `{sig}`; occurrences: {count}; newest: `surface:runs/{run}`'


def edit_occurrence(body, sig, count, run):
    """The issue body with the signature's occurrence line set to `count` and `run`; every other line stays as it
    is. A body without the line gets it at the end of ## Findings (or a new ## Findings)."""
    line = occurrence_line(sig, count, run)
    for m in OCCURRENCE.finditer(body):
        if m.group(1) == sig:
            return body[:m.start()] + line + body[m.end():]
    if '## Findings' in body:
        at = body.index('## Findings')
        nxt = re.search(r'^## ', body[at + 11:], re.M)
        end = at + 11 + nxt.start() if nxt else len(body)
        head = body[:end].rstrip('\n')
        return head + '\n' + line + '\n' + ('\n' + body[end:] if nxt else '')
    return body.rstrip('\n') + '\n\n## Findings\n\n' + line + '\n'


# ---------------------------------------------------------------- telemetry (Field F6/F10, #877, #887)
# The recorder's telemetry/<day>.jsonl(.gz): sample lines (no "ev") every 30 s with the display on and 300 s with it
# off, and event lines (boot, exit, power, display, mode, thermal_trip, wake, rusage). userspace/BigSurfField/
# Telemetry.hpp writes them; 32-bit RAPL energy counters (pkg_uj, core_uj, gt_uj, psys_uj, #907) are already unwrapped
# into cumulative uJ since recorder start.

PERIOD_ON_S, PERIOD_OFF_S = 30, 300
DAY_FILE = re.compile(r'^(\d{4}-\d{2}-\d{2})\.jsonl(\.gz)?$')
RAPL_DOMAINS = (('pkg', 'pkg_uj'), ('core', 'core_uj'), ('gt', 'gt_uj'), ('psys', 'psys_uj'))


def bl_bucket(bl):
    if bl is None:
        return 'unknown'
    lo = min(75, int(bl // 25) * 25)
    return f'{lo}-{lo + 25} %'


def telemetry_files(tdir, since_day=None):
    """The day files of a telemetry directory in day order, from `since_day` (YYYY-MM-DD) on.
    When both `<day>.jsonl` and `<day>.jsonl.gz` exist (crash mid-rotation between rename and unlink in
    bigsurf-field.cpp gzip_file), keep one file per day so lines are not counted twice."""
    by_day = {}
    for p in sorted(Path(tdir).glob('*.jsonl*')):
        m = DAY_FILE.match(p.name)
        if not m:
            continue
        day, gz = m.group(1), bool(m.group(2))
        if since_day is not None and day < since_day:
            continue
        cur = by_day.get(day)
        if cur is None:
            by_day[day] = p
        elif not gz and p.stat().st_size > 0:
            by_day[day] = p
    return [by_day[d] for d in sorted(by_day)]


def read_telemetry(paths):
    """Every line of the day files in write order; skips torn JSON lines and preserves valid prefix lines before a
    truncated gzip tail."""
    import gzip
    out = []
    for p in paths:
        if str(p).endswith('.gz'):
            lines = []
            try:
                with gzip.open(p, 'rb') as f:
                    while True:
                        raw = f.readline()
                        if not raw:
                            break
                        lines.append(raw.decode(errors='replace'))
            except (OSError, EOFError, zlib.error):
                pass
            out += jsonl('\n'.join(lines))
        else:
            try:
                raw = Path(p).read_bytes()
            except OSError:
                continue
            out += jsonl(raw.decode(errors='replace'))
    return out


def period_of(line):
    return PERIOD_OFF_S if line.get('disp') == 0 else PERIOD_ON_S


def _local_day(t):
    return time.strftime('%Y-%m-%d', time.localtime(t))


def parse_arms(spec):
    """Parse an optional policy-arm mapping for A/B attribution: None, a mapping/list, a JSON file path, or inline
    DAY=ARM,... / BOOT=ARM,... pairs."""
    if spec is None:
        return None
    if isinstance(spec, (dict, list)):
        return spec
    p = Path(spec)
    if p.is_file():
        return json.loads(p.read_text())
    s = str(spec).strip()
    if s.startswith('{') or s.startswith('['):
        return json.loads(s)
    days, boots = [], {}
    for part in s.split(','):
        part = part.strip()
        if not part or '=' not in part:
            raise ValueError(f'invalid --arms entry {part!r}; expected KEY=ARM or JSON file')
        k, arm = (x.strip() for x in part.split('=', 1))
        if re.fullmatch(r'\d{4}-\d{2}-\d{2}', k):
            days.append((k, arm))
        else:
            boots[k.upper()] = arm
    return {'days': sorted(days), 'boots': boots}


def _mapped_arm(arms, t, boot, day=None):
    """Arm name from an explicit `parse_arms` rule, or None when no rule matches."""
    if not arms:
        return None
    if isinstance(arms, list):
        for w in arms:
            a, b = w.get('from_t'), w.get('to_t')
            if (a is None or t >= a) and (b is None or t < b):
                return w.get('arm')
        return None
    if isinstance(arms, dict):
        boots = arms.get('boots') or {}
        if boot and boot.upper() in boots:
            return boots[boot.upper()]
        if boot and boot.upper() in arms and isinstance(arms[boot.upper()], str):
            return arms[boot.upper()]
        for w in arms.get('windows') or []:
            a, b = w.get('from_t'), w.get('to_t')
            if (a is None or t >= a) and (b is None or t < b):
                return w.get('arm')
        days = arms.get('days') or []
        if days:
            d = day or _local_day(t)
            if isinstance(days, dict):
                if d in days:
                    return days[d]
            else:
                chosen = None
                for start_day, arm in sorted(days):
                    if d >= start_day:
                        chosen = arm
                if chosen is not None:
                    return chosen
    return None


def _sample_arm(line):
    for k in ('arm', 'policy_arm', 'policy'):
        if line.get(k):
            return str(line[k])
    return None


def _finish_stop(stop, l):
    """Complete a stop interval with the resuming sample `l`, computing duration and battery drain rate."""
    stop.update({'to_t': l['t'], 'mwh1': l.get('mwh'), 'soc1': l.get('soc'), 'ac1': l.get('ac')})
    stop['off_s'] = stop['to_t'] - stop['from_t']
    if stop['mwh0'] is not None and stop['mwh1'] is not None and stop['off_s'] > 0:
        stop['drain_mw'] = (stop['mwh0'] - stop['mwh1']) / (stop['off_s'] / 3600)
    return stop


def _analyze_telemetry(lines, since_t=None, arms=None):
    """Walk telemetry lines once, carrying boot/mode/arm state across `since_t` and splitting samples into segments,
    unexplained gaps (> 2 periods), hibernation intervals (kern.hibernatecount increment or `wake` gap within a boot),
    and boot-boundary stops (shutdown / recorder restart)."""
    segs, gaps, hibs, shuts = [], [], [], []
    boot_absents, pre_absent = [], []
    boot = explicit_arm = sched_mode = power_mode = last_trips = None
    cur = last = last_for_stop = pending_boot = None
    saw_wake = saw_ev_stall = saw_ev_late = False
    pending_stalls = pending_lates = 0

    def close():
        nonlocal cur
        if cur and cur['samples']:
            segs.append(cur)
        cur = None

    for l in lines:
        in_win = since_t is None or l.get('t', 0) >= since_t
        ev = l.get('ev')
        if ev == 'boot':
            if in_win:
                close()
                if last_for_stop is not None:
                    pending_boot = {
                        'from_t': last_for_stop['t'], 'mwh0': last_for_stop.get('mwh'),
                        'soc0': last_for_stop.get('soc'), 'ac0': last_for_stop.get('ac'),
                        'clean': l.get('prev_clean'), 'restart': bool(l.get('restart')),
                        'hibernated': bool(l.get('hibernated')), 'prev_boot': boot, 'boot': l.get('boot'),
                    }
                boot_absents.append(list(l.get('absent', [])))
            else:
                pre_absent = list(l.get('absent', []))
            boot = l.get('boot')
            explicit_arm = _sample_arm(l)
            sched_mode = power_mode = last_trips = last = None
            saw_wake = False
            pending_stalls = pending_lates = 0
            continue
        if ev == 'exit':
            if in_win:
                close()
            last = last_trips = None
            saw_wake = False
            continue
        if ev in ('power', 'display'):
            if in_win:
                close()
            continue
        if ev == 'mode':
            what = l.get('what')
            if what == 'sched':
                sched_mode = l.get('to')
            elif what == 'power':
                power_mode = l.get('to')
            if in_win and what in ('sched', 'power', 'refresh'):
                close()
            continue
        if ev in ('arm', 'policy'):
            explicit_arm = _sample_arm(l) or l.get('to')
            if in_win:
                close()
            continue
        if not in_win:
            if not ev:
                a = _sample_arm(l)
                if a is not None:
                    explicit_arm = a
                if l.get('sched_mode'):
                    sched_mode = l['sched_mode']
                if l.get('mode'):
                    power_mode = l['mode']
                if l.get('trips') is not None:
                    last_trips = l['trips']
            continue
        if ev == 'wake':
            saw_wake = True
            continue
        if ev == 'stall':
            saw_ev_stall = True
            cnt = int(l.get('count', 1))
            if cur is not None:
                cur['ev_stalls'] += cnt
            else:
                pending_stalls += cnt
            continue
        if ev == 'late':
            saw_ev_late = True
            cnt = int(l.get('count', 1))
            if cur is not None:
                cur['ev_lates'] += cnt
            else:
                pending_lates += cnt
            continue
        if ev:
            continue

        if pending_boot is not None:
            _finish_stop(pending_boot, l)
            hib_flag = pending_boot.pop('hibernated', False)
            pending_boot['kind'] = 'hibernated' if hib_flag else ('restart' if pending_boot['restart'] else 'shutdown')
            shuts.append(pending_boot)
            pending_boot = None

        a = _sample_arm(l)
        if a is not None:
            explicit_arm = a
        if l.get('sched_mode'):
            sched_mode = l['sched_mode']
        if l.get('mode'):
            power_mode = l['mode']
        mapped = _mapped_arm(arms, l['t'], boot)
        sample_arm = mapped if mapped is not None else explicit_arm

        # Detect clock jumps, S4 hibernation (mach_absolute_time pauses across S4 while wall t advances and
        # kern.hibernatecount / wake events advance), or unexplained sample gaps > 2 periods.
        if last is not None:
            dt = l['t'] - last['t']
            hib_up = l.get('hib') is not None and last.get('hib') is not None and l['hib'] > last['hib']
            wake_gap = saw_wake and dt > 2 * period_of(last)
            if dt < 0:
                close()
            elif hib_up or wake_gap:
                close()
                h = _finish_stop({
                    'kind': 'hibernated', 'boot': boot, 'from_t': last['t'],
                    'mwh0': last.get('mwh'), 'soc0': last.get('soc'), 'ac0': last.get('ac'),
                }, l)
                if l.get('hib') is not None and last.get('hib') is not None:
                    h['hib_delta'] = l['hib'] - last['hib']
                hibs.append(h)
            elif dt > 2 * period_of(last):
                gaps.append({'from_t': last['t'], 'to_t': l['t'], 'gap_s': dt, 'period_s': period_of(last)})
                close()
        saw_wake = False

        l_ac, l_disp = l.get('ac'), l.get('disp')
        l_app = l.get('app') or None
        l_hz = l.get('hz')
        l_bl_b = bl_bucket(l.get('bl')) if l.get('bl') is not None else None
        if cur is not None:
            split = (
                l_ac != cur['ac'] or l_disp != cur['disp']
                or (cur['arm'] is not None and sample_arm is not None and sample_arm != cur['arm'])
                or (cur['sched_mode'] is not None and sched_mode is not None and sched_mode != cur['sched_mode'])
                or (cur['power_mode'] is not None and power_mode is not None and power_mode != cur['power_mode'])
                or (l_disp != 0 and cur['app'] is not None and l_app is not None and l_app != cur['app'])
                or (l_disp != 0 and cur['hz'] is not None and l_hz is not None and abs(l_hz - cur['hz']) >= 1)
                or (l_disp != 0 and cur['bl_bucket'] is not None and l_bl_b is not None and l_bl_b != cur['bl_bucket'])
            )
            if split:
                close()

        if cur is None:
            entry_trips = 0
            if last_trips is not None and l.get('trips') is not None and l['trips'] > last_trips:
                entry_trips = l['trips'] - last_trips
            cur = {
                'boot': boot, 'ac': l_ac, 'disp': l_disp,
                'arm': sample_arm, 'sched_mode': sched_mode, 'power_mode': power_mode,
                'app': l_app, 'hz': l_hz, 'bl_bucket': l_bl_b,
                'ev_stalls': pending_stalls, 'ev_lates': pending_lates,
                'entry_trips': entry_trips,
                'samples': [],
            }
            pending_stalls = pending_lates = 0
        else:
            for k, v in (('arm', sample_arm), ('sched_mode', sched_mode), ('power_mode', power_mode),
                         ('app', l_app), ('hz', l_hz), ('bl_bucket', l_bl_b)):
                if cur[k] is None and v is not None:
                    cur[k] = v

        cur['samples'].append(l)
        if l.get('trips') is not None:
            last_trips = l['trips']
        last = last_for_stop = l

    close()
    absent_src = boot_absents[-1] if boot_absents else pre_absent
    return {
        'segments': segs, 'gaps': gaps, 'hibernations': hibs, 'shutdowns': shuts,
        'absent_src': absent_src, 'saw_ev_stall': saw_ev_stall, 'saw_ev_late': saw_ev_late,
    }


def segments(lines):
    """Split the samples into segments of one power source, display state, mode/arm and active usage class within one
    recorder run. Returns (segments, gaps)."""
    res = _analyze_telemetry(lines)
    return res['segments'], res['gaps']


def _first_last(samples, key):
    v = [(s['t'], s[key]) for s in samples if s.get(key) is not None]
    return (v[0], v[-1]) if v else (None, None)


def _cpu_mean(samples, key):
    per = [_mean(s[key]) for s in samples if isinstance(s.get(key), list)]
    return _mean(per)


def _p95(values):
    v = sorted(x for x in values if x is not None)
    return v[min(len(v) - 1, int(0.95 * len(v)))] if v else None


def _sum_counter_or_period(samples, period_keys, total_keys=()):
    """Sum per-period event counts or positive deltas of cumulative counters; None when absent from all samples."""
    total, saw = 0, False
    for x in samples:
        for k in period_keys:
            if x.get(k) is not None:
                total += int(x[k])
                saw = True
                break
    for tk in total_keys:
        vals = [int(x[tk]) for x in samples if x.get(tk) is not None]
        if vals:
            saw = True
            total += sum(b - a for a, b in zip(vals, vals[1:]) if b >= a)
    return total if saw else None


def aggregate(seg, cap_c=95):
    """One segment's aggregates: duration, charge and energy drop, V x I power/integral, RAPL domain power/energy
    (pkg/core/gt/psys, #907), CPU/GT means, temperatures and histogram against the cap, cap trips, stalls/lates,
    brightness, refresh, app class and policy arm."""
    s = seg['samples']
    t0, t1 = s[0]['t'], s[-1]['t']
    dur = t1 - t0
    out = {'boot': seg['boot'], 'ac': seg['ac'], 'disp': seg['disp'], 'start_t': t0, 'end_t': t1, 'dur_s': dur,
           'n': len(s), 'days': sorted({_local_day(x['t']) for x in s})}
    (a, b) = _first_last(s, 'mwh')
    if a and b and b[0] > a[0]:
        out['mwh_drop'] = a[1] - b[1]
        out['mwh_s'] = b[0] - a[0]
        out['drain_mw'] = (a[1] - b[1]) / ((b[0] - a[0]) / 3600)
    (a, b) = _first_last(s, 'soc')
    if a and b:
        out['soc0'], out['soc1'] = a[1], b[1]
    full = [x['full_mwh'] for x in s if x.get('full_mwh')]
    if full:
        out['full_mwh'] = full[-1]
    # V x I: positive while discharging; integrated over the sample intervals
    vi = [(x['t'], -x['mv'] * x['ma'] / 1000) for x in s if x.get('mv') is not None and x.get('ma') is not None]
    if vi:
        out['vi_mw'] = _mean([v for _, v in vi])
        out['vi_mwh'] = sum((t2 - t1_) / 3600 * (v1 + v2) / 2 for (t1_, v1), (t2, v2) in zip(vi, vi[1:]))
        if len(vi) >= 2 and vi[-1][0] > vi[0][0]:
            out['vi_s'] = vi[-1][0] - vi[0][0]
        if out.get('mwh_drop'):
            out['vi_vs_charge_pct'] = (out['vi_mwh'] - out['mwh_drop']) / out['mwh_drop'] * 100
    # Cumulative RAPL energy counters (#907: pkg_uj, core_uj, gt_uj, psys_uj) over intervals they rose in
    # (a drop indicates a recorder restart; 1 mWh = 3.6e6 uJ, 1 mW = 1e3 uJ/s).
    for dom, key in RAPL_DOMAINS:
        uj = [(x['t'], x[key]) for x in s if x.get(key) is not None]
        rises = [(t2 - t1_, e2 - e1) for (t1_, e1), (t2, e2) in zip(uj, uj[1:]) if e2 >= e1 and t2 > t1_]
        if rises:
            total_uj = sum(e for _, e in rises)
            total_dt = sum(dt for dt, _ in rises)
            out[f'{dom}_uj'] = total_uj
            out[f'{dom}_mwh'] = total_uj / 3.6e6
            out[f'{dom}_mw'] = total_uj / 1e3 / total_dt
            out[f'{dom}_s'] = total_dt
    if out.get('pkg_mw') is None:
        pkg_mw_samples = _mean([x.get('pkg_mw') for x in s])
        if pkg_mw_samples is not None:
            out['pkg_mw'] = pkg_mw_samples
    c0 = _cpu_mean(s, 'c0')
    out['c0_pct'] = None if c0 is None else c0 / 10
    out['mhz'] = _cpu_mean(s, 'mhz')
    out['gt_mhz'] = _mean([x.get('gt_mhz') for x in s])
    rc6 = _mean([x.get('gt_rc6') for x in s])
    out['gt_rc6_pct'] = None if rc6 is None else rc6 / 10
    pkgc6 = _mean([x.get('pkgc6') for x in s])
    if pkgc6 is not None:
        out['pkgc6_pct'] = pkgc6 / 10
    pkgc10 = _mean([x.get('pkgc10') for x in s])
    if pkgc10 is not None:
        out['pkgc10_pct'] = pkgc10 / 10
    pkg = [x.get('pkg_c') for x in s]
    out['pkg_c_max'] = max((v for v in pkg if v is not None), default=None)
    out['pkg_c_p95'] = _p95(pkg)
    hist = {}
    for v in pkg:
        if v is not None:
            k = f'{v:g}'
            hist[k] = hist.get(k, 0) + 1
    if hist:
        out['pkg_c_hist'] = hist
    out['core_c_max'] = max((x['core_c'] for x in s if x.get('core_c') is not None), default=None)
    sam_c = [x['sam_c'] for x in s if x.get('sam_c') is not None]
    if sam_c:
        out['sam_c_max'] = max(sam_c)
    near = sum(period_of(x) for x in s if max(x.get('pkg_c') or 0, x.get('core_c') or 0) >= cap_c - 5)
    out['near_cap_s'] = near
    trips = [x['trips'] for x in s if x.get('trips') is not None]
    entry_trips = seg.get('entry_trips', 0)
    if trips:
        out['trips'] = sum(b - a for a, b in zip(trips, trips[1:]) if b >= a) + entry_trips
    elif entry_trips:
        out['trips'] = entry_trips
    else:
        out['trips'] = None
    stalls = _sum_counter_or_period(s, ('stalls', 'stall', 'stall_count'), ('stalls_total',))
    ev_stalls = seg.get('ev_stalls', 0)
    out['stalls'] = (stalls or 0) + ev_stalls if (stalls is not None or ev_stalls) else None
    frame_lates = _sum_counter_or_period(s, ('late', 'lates', 'late_frames', 'flip_late'),
                                         ('late_total', 'lates_total'))
    hid_lates = 0
    saw_hid = False
    for k in ('hid_late', 'hid_call_late', 'sam_rx_late', 'sam_ack_late'):
        v = _sum_counter_or_period(s, (k,))
        if v is not None:
            hid_lates += v
            saw_hid = True
    if saw_hid:
        out['hid_lates'] = hid_lates
    ev_lates = seg.get('ev_lates', 0)
    if frame_lates is not None or saw_hid or ev_lates:
        out['lates'] = (frame_lates or 0) + hid_lates + ev_lates
    else:
        out['lates'] = None
    out['bl'] = _mean([x.get('bl') for x in s])
    hz = [x['hz'] for x in s if x.get('hz') is not None]
    out['hz'] = max(set(hz), key=hz.count) if hz else seg.get('hz')
    apps = [x['app'] for x in s if x.get('app')]
    out['app'] = max(set(apps), key=apps.count) if apps else seg.get('app')
    if seg.get('arm') is not None:
        out['arm'] = seg['arm']
    scheds = [x['sched_mode'] for x in s if x.get('sched_mode')]
    out['sched_mode'] = max(set(scheds), key=scheds.count) if scheds else seg.get('sched_mode')
    pmodes = [x['mode'] for x in s if x.get('mode')]
    out['power_mode'] = max(set(pmodes), key=pmodes.count) if pmodes else seg.get('power_mode')
    return out


def shutdowns(lines):
    """Charge across each boot-boundary stop of the recorder (shutdown, restart, unclean end): the last sample before
    a boot line and the first sample after it."""
    return _analyze_telemetry(lines)['shutdowns']


def hibernations(lines):
    """Charge across each S4 hibernation gap within a boot (kern.hibernatecount increment or `wake` gap)."""
    return _analyze_telemetry(lines)['hibernations']


def resolve_arms(agg_segs):
    """Assign each aggregated segment's policy arm when no explicit `arm` was recorded: compare `sched_mode` when
    power mode is constant/absent, `mode` when scheduler mode is constant/absent, or `<sched>/<power>` when both vary."""
    scheds = {s.get('sched_mode') for s in agg_segs if s.get('sched_mode')}
    pmodes = {s.get('power_mode') for s in agg_segs if s.get('power_mode')}
    for s in agg_segs:
        if s.get('arm'):
            continue
        sm, pm = s.get('sched_mode'), s.get('power_mode')
        if sm and pm:
            if len(scheds) > 1 and len(pmodes) <= 1:
                s['arm'] = sm
            elif len(pmodes) > 1 and len(scheds) <= 1:
                s['arm'] = pm
            else:
                s['arm'] = sm if sm == pm else f'{sm}/{pm}'
        elif sm:
            s['arm'] = sm
        elif pm:
            s['arm'] = pm
        else:
            s['arm'] = 'unknown'


def stall_log_events(stall_dir, since_t=None):
    """Real everyday stalls (#502) from `stall.log` / `stall.log.1`, each paired with its wall-clock timestamp `t` and
    8-char uppercase `boot` ID, filtered to `t >= since_t`."""
    d = Path(stall_dir)
    if not (d / 'stall.log').is_file() and not (d / 'stall.log.1').is_file():
        return []
    fb = frame_budget()
    try:
        res = fb.everyday_stalls(str(d))
    except Exception:
        return []
    wall_by_row = {}
    lines = []
    for name in ('stall.log.1', 'stall.log'):
        p = d / name
        if p.is_file():
            try:
                lines += p.read_text(errors='replace').splitlines()
            except OSError:
                continue
    boot, run_id = None, None
    for line in lines:
        m = fb.STALL_LINE.match(line.strip())
        if not m:
            continue
        wall, kind, kv = float(m.group(1)), m.group(2), fb._kv(m.group(3))
        if kind == 'start':
            boot, run_id = kv.get('boot'), kv.get('run')
        elif kind == 'gap' and boot is not None:
            row = f'{run_id}-{kv.get("id")}' if run_id is not None else f'?-{kv.get("id")}'
            wall_by_row[(boot, row)] = wall
    out = []
    for s in res.get('stalls', []):
        b = str(s.get('boot') or '')
        t = wall_by_row.get((b, s.get('row')))
        if t is None:
            continue
        if since_t is not None and t < since_t:
            continue
        out.append({'boot': b.replace('-', '').upper()[:8], 't': t, 'gap_ms': s.get('gap_ms')})
    return out


def _attach_stall_log(agg_segs, stall_events):
    """Attribute `stall_log_events` to matching segments by boot8 and timestamp without double-counting telemetry
    that already records stalls inline."""
    if not stall_events:
        return
    for s in agg_segs:
        if s.get('stalls') is None:
            s['stalls'] = 0
    for ev in stall_events:
        b, t = ev['boot'], ev['t']
        cand = [s for s in agg_segs if not s.get('boot') or s['boot'].upper() == b]
        if not cand:
            cand = agg_segs
        if not cand:
            continue
        inside = [s for s in cand if s['start_t'] <= t <= s['end_t']]
        if inside:
            target = inside[0]
        else:
            target = min(cand, key=lambda s: min(abs(t - s['start_t']), abs(t - s['end_t'])))
        target['stalls'] = (target.get('stalls') or 0) + 1


def export(lines, since_t=None, cap_c=95, arms=None, stall_dir=None):
    """Per-segment aggregates of the telemetry lines from `since_t` on (bigsurf.py field export)."""
    parsed_arms = parse_arms(arms)
    info = _analyze_telemetry(lines, since_t=since_t, arms=parsed_arms)
    segs, gaps = info['segments'], info['gaps']
    agg_segs = [aggregate(s, cap_c) for s in segs]
    resolve_arms(agg_segs)

    has_tele_stalls = info['saw_ev_stall'] or any(s.get('stalls') is not None for s in agg_segs)
    if not has_tele_stalls and stall_dir is not None:
        st_evs = stall_log_events(stall_dir, since_t=since_t)
        if st_evs or (Path(stall_dir) / 'stall.log').is_file() or (Path(stall_dir) / 'stall.log.1').is_file():
            _attach_stall_log(agg_segs, st_evs)
    elif has_tele_stalls:
        for s in agg_segs:
            if s.get('stalls') is None:
                s['stalls'] = 0

    if info['saw_ev_late'] or any(s.get('lates') is not None for s in agg_segs):
        for s in agg_segs:
            if s.get('lates') is None:
                s['lates'] = 0

    # Drop items from `absent` once samples in the window actually carry them.
    seen_fields = set()
    for s in agg_segs:
        if s.get('app'):
            seen_fields.add('app')
        for dom in ('core', 'gt', 'psys'):
            if s.get(f'{dom}_uj') is not None:
                seen_fields.add(f'{dom}_uj')
    absent = sorted(a for a in set(info['absent_src']) if a not in seen_fields)

    win_lines = [l for l in lines if since_t is None or l.get('t', 0) >= since_t]
    events = {}
    for l in win_lines:
        if l.get('ev'):
            events[l['ev']] = events.get(l['ev'], 0) + 1
    rusage = [l for l in win_lines if l.get('ev') == 'rusage']
    return {
        'v': 1, 'since_t': since_t, 'samples': sum(len(s['samples']) for s in segs),
        'segments': agg_segs, 'gaps': gaps,
        'hibernations': info['hibernations'], 'shutdowns': info['shutdowns'],
        'events': events, 'absent': absent, 'cap_c': cap_c,
        'rusage_max_pct': max((r.get('pct_core', 0) for r in rusage), default=None),
    }
