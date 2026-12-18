#!/usr/bin/env python3
"""workload-run.py: the #118 fixed workload's measured run (#757), the tracked replacement of the per-run copies.

  run --out DIR --label L --n N [options]
        The --workload-cmd of `tools/surface.py measured-boot ... --quit-user-apps` (needs MEASURED_UP_START). Copies
        tools/workload-run/ and this run's params.sh to /tmp/workload-run on the Surface, starts protocol.sh as root
        (`launch.sh` through root-script, detached), polls its state, relays its status lines to --status-file,
        fetches /Users/Shared/workload-run and splits it into DIR/L (workload.jsonl, rings-L.csv, a1mid/, cpuclk/,
        gtfreq/, trace.ktrace, ...), cleans plugin.log, writes compile/settings/icon summaries, and generates the
        reports: DIR/schedon-end.txt, DIR/L.post.txt (cpu-clock.py, gt-freq.py, frame-budget.py measure --slow),
        DIR/L.f3read.txt.
        L.post.txt ends with `== felt lag`: schedon-end.txt's line and `frame-budget.py felt-lag` (frames per
        second inside each animation, BigSurfSched's route state, the F3 onP>=95 verdict).
        Exit: protocol.sh's code (1 boot-args, 2 route, 4 locked, 5 late, 6 HWP, 8 F3 stop, 9 token), 10 no result.
  boot-args PROFILE --from FILE [--n N --trace-for L]  print a profile over saved actual boot arguments
  schedule --n N [options]   print the up times protocol.sh would use
  split RAW RUNDIR --label L [--report]  split a fetched /Users/Shared/workload-run copy RAW into RUNDIR
  report RUNDIR [--label L --out DIR]   clean logs and build the post/f3read/budget/cpu-clock reports offline

Times (up seconds, offsets from N = bigsurf-present-trace-after, L = --trace-for): TextEdit N+--textedit (-45), the
Spaces keys 5 s later, window list and log stream N-20, WindowServer CPU N-1 for L+2 samples, System Settings
N+--settings (0.5; its samplers 0.1 and 1.5 s before, ThemeWidgetControlViewService 6.5 s after), rings N+10 for L s,
workload W = N+--workload (18; pass-timer toucher W-1, ktrace W-3 for 60 s, reports W and W+52, vblanks W+58, CPU
clock polls and GT 0 frequency polls (--gtfreq-interval) W+--poll-start..W+--poll-end), end N+L+15. measured-boot's
start must be <= N - --latest-start (145) and the run's start <= N - --latest-run (50); the desktop settles until
unlock + --settle (90; unlock = MEASURED_UP_START - 30).
"""
import argparse
import collections
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import runpy
import secrets
import shlex
import shutil
import statistics
import struct
import subprocess
import sys
import tarfile
import time

ROOT = Path(__file__).resolve().parents[1]
SURFACE_DIR = ROOT / 'tools' / 'workload-run'
REMOTE = '/tmp/workload-run'
OUTPUT = '/Users/Shared/workload-run'
# The fixed workload joins the per-command and presentation traces, GPU statistics, and per-CPU clock samples.
GPU_STATS = 'bigsurf-gpu-stats=1'
DEFAULT_TOKENS = ['bigsurf-present-trace=1', GPU_STATS, '-bsp-telemetry']
UAPI = ['opens-live', 'opens-total', 'opens-refused', 'inflight', 'ioctls', 'ioctl-refused', 'ioctl-etime',
        'ioctl-restart', 'umaps-live', 'umap-bytes-live', 'umaps-total', 'umap-refused-bar2', 'umap-refused-foreign',
        'xe-files-live', 'bo-live', 'bo-bytes-live', 'vm-live', 'execq-live', 'syncobj-live', 'jobs-submitted',
        'jobs-done', 'job-timeouts', 'wedged', 'gt-resets']
F3_PHASES = ('drag', 'sweep', 'mission_control', 'space_switch')
ONTIME = {'drag': 97, 'sweep': 97, 'mission_control': 95, 'space_switch': 90}   # 1.x limits (#697, #369)
TARGET_2_0 = {'space_switch': 94}   # 2.0 target: printed as a reading, not a limit
CPUF = {'drag': 3.2, 'mission_control': 2.8, 'space_switch': 4.0}   # 85 % of epp0
CLEAN_NEED = {
    'BigSurfTrace tick': ('event', 'command', 'part', 'dropped'),
    'BigSurfGpu ': ('period_ns', 'valid_bits', 'uncertainty_ns'),
    'BigSurfEncode ': ('draws', 'reuse', 'park_inel_bytes', 'pid'),
    'BigSurfCompile ': ('layer', 'hit', 'ns', 'tick', 'pid'),
    'BigSurfInit ': ('pid', 'name', 'first_pipeline_ns', 'xlate_main'),
    'BigSurfPass ': ('pid', 'cb', 'tick', 'gpu_us'),
    'BigSurfPso ': ('vs', 'fs', 'fname', 'fbytes', 'pid'),
}


class ScheduleError(ValueError):
    pass


def schedule(n, trace_for=90, textedit=-45, settings=0.5, workload=18, latest_start=145, latest_run=50,
             ktrace_offset=None, ktrace_for=60, cpuclk=True, poll_start=-6, poll_end=67, poll_interval=0.25,
             no_ktrace=False):
    """The absolute up times of one run. Defaults give R11's times for trace window N."""
    if trace_for <= 0:
        raise ScheduleError('--trace-for must be positive')
    if ktrace_for <= 0:
        raise ScheduleError('--ktrace-for must be positive')
    if poll_interval <= 0:
        raise ScheduleError('--poll-interval must be positive')
    if ktrace_offset is not None and no_ktrace:
        raise ScheduleError('--ktrace-offset requires scheduler ktrace')
    w = n + workload
    s = n + settings
    t = {'T_LATEST_START': n - latest_start, 'T_LATEST_RUN': n - latest_run, 'T_CAFF_END': n + trace_for + 50,
         'T_TEXTEDIT': n + textedit, 'T_SPACE': n + textedit + 5, 'T_WINDOWS': n - 20,
         'T_WSCPU': n - 1, 'WSCPU_COUNT': trace_for + 2,
         'T_SAMPLES': s - 1.5, 'T_ICPU': s - 1, 'T_ICONS_SAMPLE': s - 0.1, 'T_SETTINGS': s, 'T_THEME': s + 6.5,
         'T_RINGS': n + 10, 'RINGS_FOR': trace_for,
         'T_POLL_START': w + poll_start, 'T_KTRACE': w - 3, 'KTRACE_FOR': ktrace_for, 'T_TOUCHER': w - 1,
         'T_WORKLOAD': w, 'T_READ_FIRST': w, 'T_READ_END': w + 52, 'T_VBLANK': w + 58,
         'T_POLL_END': w + poll_end, 'T_STOP': n + trace_for + 15}
    if ktrace_offset is not None:
        t['T_KTRACE'] = w + ktrace_offset
        if not n <= t['T_KTRACE'] <= n + trace_for - t['KTRACE_FOR']:
            raise ScheduleError('the shifted scheduler capture must fit inside the boot trace window')
    elif not no_ktrace and t['T_KTRACE'] + t['KTRACE_FOR'] > t['T_STOP']:
        raise ScheduleError('the scheduler ktrace (to up %s) ends after the trace window run ends (up %s)'
                            % (fmt(t['T_KTRACE'] + t['KTRACE_FOR']), fmt(t['T_STOP'])))
    # The steps run one after another in run007.sh: an offset that puts one before the step it follows would make
    # run007.sh run it late (until_up returns at once), silently shifting the readings.
    order = ['T_LATEST_RUN', 'T_TEXTEDIT', 'T_SPACE', 'T_WINDOWS', 'T_SAMPLES', 'T_ICPU', 'T_SETTINGS']
    for a, b in zip(order, order[1:]):
        if not t[a] < t[b]:
            raise ScheduleError('%s (up %s) is not before %s (up %s)' % (a, fmt(t[a]), b, fmt(t[b])))
    if t['T_SPACE'] + 4.5 > t['T_WINDOWS']:
        raise ScheduleError('the Spaces keys (4.5 s from up %s) run past the window list at up %s'
                            % (fmt(t['T_SPACE']), fmt(t['T_WINDOWS'])))
    if t['T_SETTINGS'] + 17 > t['T_WORKLOAD']:
        raise ScheduleError('System Settings (up %s to about %s) runs past the workload at up %s'
                            % (fmt(t['T_SETTINGS']), fmt(t['T_SETTINGS'] + 17), fmt(t['T_WORKLOAD'])))
    if cpuclk:
        if t['T_POLL_START'] < t['T_LATEST_RUN']:
            raise ScheduleError('CPU clock polls (from up %s) start before the run gate (up %s)'
                                % (fmt(t['T_POLL_START']), fmt(t['T_LATEST_RUN'])))
        if not t['T_POLL_START'] < t['T_POLL_END']:
            raise ScheduleError('CPU clock poll end (up %s) must follow poll start (up %s)'
                                % (fmt(t['T_POLL_END']), fmt(t['T_POLL_START'])))
        if t['T_POLL_END'] > t['T_STOP']:
            raise ScheduleError('the CPU clock polls (to up %s) end after the trace window run ends (up %s)'
                                % (fmt(t['T_POLL_END']), fmt(t['T_STOP'])))
    return t


def window_refusal(n, latest_start, start_up, park=False):
    """Why a measured-boot start at up START_UP misses the trace window of a boot with
    bigsurf-present-trace-after=N, None when it fits. The start may be no later than N - LATEST_START (protocol.sh
    applies the same limit to WR_MB as T_LATEST_START); PARK (--park-textedit) needs time before that limit for the
    scene setup. cmd_run and tools/surface.py measured-boot (through preflight) both ask here."""
    limit = n - latest_start
    if start_up > limit or (park and start_up >= limit):
        return ('up %d is %s the latest start, up %d (bigsurf-present-trace-after=%d minus --latest-start %d)'
                % (start_up, 'not before' if park else 'after', limit, n, latest_start))
    return None


def fmt(x):
    return ('%.3f' % x).rstrip('0').rstrip('.') if isinstance(x, float) else str(x)


def schedule_args(a):
    offset = getattr(a, 'ktrace_offset', None)
    no_ktrace = getattr(a, 'no_ktrace', False)
    if offset is not None and no_ktrace:
        raise ScheduleError('--ktrace-offset requires scheduler ktrace')
    return schedule(
        a.n, a.trace_for, a.textedit, a.settings, a.workload, a.latest_start, a.latest_run,
        ktrace_offset=offset,
        ktrace_for=getattr(a, 'ktrace_for', 60),
        cpuclk=getattr(a, 'cpuclk', True),
        poll_start=getattr(a, 'poll_start', -6),
        poll_end=getattr(a, 'poll_end', 67),
        poll_interval=getattr(a, 'poll_interval', 0.25),
        no_ktrace=no_ktrace,
    )


def fixed_tokens(n, seconds):
    """One definition feeds the next-boot profile, preflight, and protocol.sh's actual running-boot check."""
    return [*DEFAULT_TOKENS, f'bigsurf-present-trace-after={n}', f'bigsurf-present-trace-for={seconds}']


def profile_boot_args(source, profile, n=360, seconds=90):
    """Transform a saved NVRAM value. Everyday clears only diagnostic keys. Opt-ins replace only their own keys."""
    source = source.strip().removeprefix('boot-args\t')
    if not source or '\n' in source or source.startswith('kern.bootargs:'):
        raise ValueError('expected one nonempty boot-args value from nvram boot-args or sysctl -n kern.bootargs')
    if profile == 'fixed':
        if not 0 <= n <= 86400 or not 1 <= seconds <= 900:
            raise ValueError('trace start must be 0..86400 and duration 1..900 seconds')
        required = fixed_tokens(n, seconds)
    else:
        required = [GPU_STATS] if profile == 'stats' else []
    keys = {t.partition('=')[0] for t in required} if required else load_surface().DIAGNOSTIC_KEYS
    return ' '.join([t for t in source.split() if t.partition('=')[0] not in keys] + required)


def params_text(a, mb, run_id=None):
    t = schedule_args(a)
    cpuclk = getattr(a, 'cpuclk', True)
    poll_interval = getattr(a, 'poll_interval', 0.25)
    v = {'WR_LABEL': a.label, 'WR_N': a.n, 'WR_TRACE_FOR': a.trace_for, 'WR_MB': mb, 'WR_USER': a.user,
         'WR_SCHED': 1 if a.sched else 0, 'WR_PASS_AWAY': ' '.join(str(i) for i in a.pass_away),
         'WR_TOP': 1 if a.top else 0, 'WR_TOKENS': ' '.join(fixed_tokens(a.n, a.trace_for) + (a.token or [])),
         'WR_ROUTE': a.route, 'WR_SETTLE': a.settle, 'WR_CPUCLK': 1 if cpuclk else 0,
         'WR_POLL_INTERVAL': poll_interval, 'WR_GTFREQ_INTERVAL': getattr(a, 'gtfreq_interval', 0.002)}
    if run_id is not None:
        v['WR_RUN_ID'] = run_id
    v.update(t)
    no_ktrace = getattr(a, 'no_ktrace', False)
    if no_ktrace:
        v['WR_KTRACE'] = 0
    if getattr(a, 'power_boost', False):
        v['WR_POWER_BOOST'] = 1
    return ('# ktrace: off\n' if no_ktrace else '') + ''.join(
        '%s=%s\n' % (k, shlex.quote(fmt(x))) for k, x in v.items())


def pass_away(text):
    if text in ('', 'none'):
        return []
    out = sorted({int(x) for x in text.split(',')})
    if any(i < 1 or i > 5 for i in out):
        raise argparse.ArgumentTypeError('away switches are 1-5')
    return out


# ---- split: the fetched Surface tree -> R11's run-dir layout -------------------------------------------------

def workload_jsonl(reply_path):
    """One json.dumps line per marker of the helper's workload reply (workload.jsonl)."""
    d = json.loads(Path(reply_path).read_text())
    return ''.join(json.dumps(m) + '\n' for m in d.get('markers') or [])


def uapi_text(blob):
    """Decode of debug.bigsurfxe_uapi_stats (UapiStats.hpp order, after an 8-byte header)."""
    if len(blob) >= 8 + 8 * len(UAPI):
        v = dict(zip(UAPI, struct.unpack_from('<' + 'Q' * len(UAPI), blob, 8)))
        return ' '.join('%s=%s' % (k, v.get(k)) for k in ('jobs-submitted', 'jobs-done', 'job-timeouts', 'wedged',
                                                           'gt-resets')) + '\n'
    return 'uapi stats %d B\n' % len(blob)


def windows_line(tag, path):
    """Window list summary written into boot-pre.txt (cut to 600 chars)."""
    try:
        d = json.loads(Path(path).read_text())
        rows = [(w['owner'], w.get('name'), w.get('layer'), w.get('frame')) for w in d['windows']
                if 0 <= w.get('layer', 0) < 24 and w['owner'] not in ('Dock', 'Window Server')]
        text = str(rows)
    except (OSError, ValueError, KeyError, TypeError):
        text = ''
    return ('%s %s' % (tag, text))[:600]


def split(raw, run, label):
    raw, run = Path(raw), Path(run)
    run.mkdir(parents=True, exist_ok=True)
    moved = []
    for sub in ('pre', 'cap'):
        src = raw / sub
        if not src.is_dir():
            continue
        for p in sorted(src.iterdir()):
            name = 'rings-%s.csv' % label if (sub, p.name) == ('cap', 'rings.csv') else p.name
            dst = run / name
            if p.is_dir():
                shutil.copytree(p, dst, dirs_exist_ok=True)
            else:
                shutil.copy2(p, dst)
            moved.append(name)
    for name in ('a1mid', 'cpuclk', 'gtfreq'):
        if (raw / name).is_dir():
            shutil.copytree(raw / name, run / name, dirs_exist_ok=True)
            moved.append(name + '/')
    for name in ('trace.ktrace', 'run007.out', 'a1mid.out', 'cpuclk.out', 'gtfreq.out'):
        if (raw / name).exists():
            shutil.copy2(raw / name, run / name)
            moved.append(name)
    if (run / 'workload-reply.json').exists():
        try:
            (run / 'workload.jsonl').write_text(workload_jsonl(run / 'workload-reply.json'))
        except ValueError:
            (run / 'workload.jsonl').write_text('')
    logs = sorted((run / 'agent-logs').glob('nvmtl-*.log'))
    if logs:
        (run / 'plugin-icons.log').write_bytes(b''.join(p.read_bytes() for p in logs))
    for tag in ('before', 'end'):
        b = run / ('xe-%s.bin' % tag)
        if b.exists():
            (run / ('xe-%s.txt' % tag)).write_text(uapi_text(b.read_bytes()))
    bp = run / 'boot-pre.txt'
    if bp.exists():
        lines = []
        for line in bp.read_text(errors='replace').splitlines():
            parts = line.split(' ')
            if len(parts) == 2 and parts[0] in ('windows-at-unlock', 'windows-before-run') and parts[1].startswith('@'):
                line = windows_line(parts[0], run / parts[1][1:])
            lines.append(line)
        bp.write_text('\n'.join(lines) + '\n')
    return moved


# ---- host log cleanup and report generation ----------------------------------------------------------------

def clean_plugin_log(run_dir):
    """Move plugin.log -> plugin-raw.log (once), strip interleaved nvlog lines and truncated BigSurf* records,
    and write clean.txt + cleaned plugin.log."""
    d = Path(run_dir)
    raw = d / 'plugin-raw.log'
    clean = d / 'plugin.log'
    if not raw.exists():
        if not clean.exists():
            msg = 'no plugin.log\n'
            (d / 'clean.txt').write_text(msg)
            return [msg.rstrip()]
        clean.rename(raw)
    s = raw.read_bytes().decode('utf-8', 'replace')
    # Concurrent appenders (WindowServer flush, Settings flush, client nvlog) can insert a line mid-record.
    s2 = re.sub(r'(?<!\n)pid \d+ NVMTL: [^\n]*\n', '', s)

    def whole(k, line):
        f = dict(re.findall(r' (\w+)=(\S+)', line))
        return all(x in f for x in CLEAN_NEED[k]) and re.search(r' \w+=[^\s=]+$', line) is not None

    out, bad = [], []
    for line in s2.split('\n'):
        k = next((k for k in CLEAN_NEED if line.startswith(k)), None)
        if k and not whole(k, line):
            bad.append(line)
            continue
        if k and len(re.findall(r'(?:^|\s)(BigSurf\w+) ', line)) > 1:
            bad.append(line)
            continue
        out.append(line)
    clean.write_text('\n'.join(out))
    lines = ['spliced nvlog insertions %d dropped malformed records %d' % (s.count('\n') - s2.count('\n'), len(bad))]
    lines.extend('   ' + b[:220] for b in bad)
    (d / 'clean.txt').write_text('\n'.join(lines) + '\n')
    return lines


def _compcost_lines(plugin_path):
    """Per (pid, layer, kind) BigSurfCompile latency table from cleaned plugin.log."""
    if not plugin_path.is_file():
        return []
    grouped = collections.defaultdict(list)
    for line in plugin_path.read_text(errors='replace').splitlines():
        if not line.startswith('BigSurfCompile '):
            continue
        r = dict(re.findall(r'(\w+)=(\S+)', line))
        if not {'pid', 'layer', 'hit', 'ns', 'key'} <= r.keys():
            continue
        kind = ('miss' if r['hit'] == '0' else
                'uncached' if r['hit'] == '-1' else
                'mem' if r['key'] == '0' * 16 else
                'disk' if r['hit'] == '1' else 'store')
        grouped[(r['pid'], r['layer'], kind)].append(int(r['ns']) / 1e6)
    out = []
    for k in sorted(grouped):
        v = sorted(grouped[k])
        p90_idx = int(len(v) * 0.9) - (len(v) * 0.9 == len(v))
        out.append('pid %s %-7s %-8s n=%3d min %7.2f med %7.2f p90 %7.2f max %7.2f total %8.1f ms'
                   % (k + (len(v), v[0], statistics.median(v), v[p90_idx], v[-1], sum(v))))
    return out


def _settingsrec_lines(run_dir):
    """System Settings own encode/compile/nvlog records from plugin-raw.log (else plugin.log)."""
    slog = run_dir / 'settings' / 'settings.log'
    raw = run_dir / 'plugin-raw.log' if (run_dir / 'plugin-raw.log').is_file() else run_dir / 'plugin.log'
    if not slog.is_file() or not raw.is_file():
        return []
    m = re.search(r'pid=(\d+)', slog.read_text(errors='replace'))
    if not m:
        return ['settings pid not recorded']
    pid = m.group(1)
    lines = raw.read_text(errors='replace').splitlines(keepends=True)
    enc = [dict((k, int(v)) for k, v in re.findall(r'(\w+)=(\d+)', line))
           for line in lines if line.startswith('BigSurfEncode ') and line.rstrip().endswith('pid=' + pid)]
    s = lambda k: sum(e.get(k, 0) for e in enc)
    out = [
        'settings pid %s encode records %d' % (pid, len(enc)),
        'uploads %d upload_ns %d per upload %.3f ms | tex_new %d tex_new_ns %.2f ms | imports %d import_ns %.2f ms | '
        'draws %d sets %d set_fail %d' % (
            s('uploads'), s('upload_ns'), s('upload_ns') / max(1, s('uploads')) / 1e6,
            s('tex_new'), s('tex_new_ns') / 1e6, s('imports'), s('import_ns') / 1e6,
            s('draws'), s('sets'), s('set_fail')),
    ]
    created = [e['created'] for e in enc if 'created' in e]
    if created:
        out.append('encode created ticks %.3f .. %.3f s' % (min(created) / 1e9, max(created) / 1e9))
    comp = [line.strip() for line in lines
            if line.startswith('BigSurfCompile ') and line.rstrip().endswith('pid=' + pid)]
    counts = collections.Counter(cm.groups() for cm in (re.search(r'layer=(\w+) hit=(\d)', l) for l in comp) if cm)
    out.append('compile events %s' % counts)
    for line in comp:
        if ' hit=0 ' in line:
            out.append('   ' + line[:160])
    for line in lines:
        if (line.startswith('BigSurfSettings') and 'pid=' + pid in line) or line.startswith('BigSurfSettingsTrace'):
            out.append(line.strip()[:700])
    out.append('nvlog lines of pid %d' % sum(1 for line in lines if line.startswith('pid %s ' % pid)))
    return out


def _icons_table_lines(run_dir):
    """IconServices agent BigSurfCompile summary per System Settings open."""
    def text(p):
        try:
            return p.read_text(errors='replace')
        except FileNotFoundError:
            return ''

    def cpu_s(t):
        s = 0.0
        for x in t.split(':'):
            s = s * 60 + float(x)
        return s

    icpu = {}
    for line in text(run_dir / 'icons.txt').splitlines():
        f = line.split(' ', 2)
        if len(f) < 3:
            continue
        icpu[f[1]] = {m.group(1): (cpu_s(m.group(2)), m.group(3))
                      for m in re.finditer(r'(\d+) ([\d:.]+) (\S+);', f[2])}

    def agent_delta(n):
        a, b = icpu.get('before-settings%d' % n, {}), icpu.get('after-settings%d' % n, {})
        best = None
        for pid, (t1, comm) in b.items():
            if not comm.endswith('iconservicesagent') or pid not in a:
                continue
            dt = t1 - a[pid][0]
            if best is None or dt > best[1]:
                best = (pid, dt)
        return best

    def window(n):
        s = text(run_dir / ('settings' if n == 1 else 'settings2') / 'settings.log')
        o = re.search(r'^\S+ open .*?"tick_before":(\d+)', s, re.M)
        q = re.search(r'^\S+ quit .*?"tick_before":(\d+)', s, re.M)
        return (int(o.group(1)), int(q.group(1))) if o and q else None

    out = []
    # Deduplicate exact lines when the named path and T-folder scan copied the same file.
    compiles = []
    for line in dict.fromkeys(text(run_dir / 'plugin-icons.log').splitlines()):
        m = re.search(r'BigSurfCompile (.*)$', line)
        if not m:
            continue
        r = dict(re.findall(r'(\w+)=(\S+)', m.group(1)))
        if {'layer', 'hit', 'ns', 'tick', 'pid'} <= r.keys():
            compiles.append(r)

    for n in (1, 2):
        w = window(n)
        ad = agent_delta(n)
        if not w and not ad:
            continue
        pid = ad[0] if ad else None
        recs = [r for r in compiles if (not pid or r['pid'] == pid) and w and w[0] <= int(r['tick']) < w[1]]
        out.append('%s Settings open %d: agent pid %s, ps CPU delta %s s, window %s, %d records' % (
            run_dir.name, n, pid, '%.2f' % ad[1] if ad else '-',
            '%.3f s' % ((w[1] - w[0]) / 1e9) if w else '-', len(recs)))
        grouped = collections.defaultdict(list)
        for r in recs:
            grouped[(r['layer'], int(r['hit']))].append((int(r['ns']) / 1e6, int(r.get('cpu_ns', 0)) / 1e6))
        tbl = {k: (len(v), sum(x[0] for x in v), sum(x[1] for x in v), statistics.median(x[0] for x in v))
               for k, v in grouped.items()}
        out.append('    %-8s %4s %6s %10s %10s %9s' % ('layer', 'hit', 'n', 'wall ms', 'cpu ms', 'med ms'))
        for (layer, hit), (cnt, wall, cpu, medv) in sorted(tbl.items()):
            out.append('    %-8s %4d %6d %10.1f %10.1f %9.2f' % (layer, hit, cnt, wall, cpu, medv))
        top = {l: sum(v[2] for (ll, _), v in tbl.items() if ll == l)
               for l in ('rps', 'cps', 'stitch', 'lib', 'read', 'wait', 'queue')}
        out.append('    outer layers cpu ms: %s; sum %.1f of the ps delta %s ms' % (
            ', '.join('%s %.1f' % kv for kv in top.items()), sum(top.values()), '%.0f' % (ad[1] * 1e3) if ad else '-'))
    return out


def analyze_run(run_dir):
    """Clean plugin.log and write the tracked per-run summary files (window, passtime, compcost, settingsrec, icons)."""
    d = Path(run_dir)
    clean_plugin_log(d)
    pipe = d / 'pipe.log'
    if pipe.is_file():
        wlines = [l for l in pipe.read_text(errors='replace').splitlines()
                  if any(k in l for k in ('window start', 'window end', 'trace dropped'))]
        (d / 'window.txt').write_text('\n'.join(wlines) + ('\n' if wlines else ''))
    raw = d / 'plugin-raw.log' if (d / 'plugin-raw.log').is_file() else d / 'plugin.log'
    if raw.is_file():
        plines = [l for l in raw.read_text(errors='replace').splitlines() if 'passtime' in l]
        (d / 'passtime.txt').write_text('\n'.join(plines) + ('\n' if plines else ''))
    cc = _compcost_lines(d / 'plugin.log')
    if cc or (d / 'plugin.log').is_file():
        (d / 'compcost.txt').write_text('\n'.join(cc) + ('\n' if cc else ''))
    sr = _settingsrec_lines(d)
    if sr:
        (d / 'settingsrec.txt').write_text('\n'.join(sr) + '\n')
    it = _icons_table_lines(d)
    if it:
        (d / 'icons-table.txt').write_text('\n'.join(it) + '\n')
    total = sum(len(p.read_text(errors='replace').splitlines()) for p in sorted(d.glob('*.txt')))
    return ['%7d total' % total]


def pwread_lines(start_path, end_path, t0=None, t1=None):
    """Thermal and RAPL package summary across two BigSurfPower snapshots."""
    def rd(p):
        t = Path(p).read_text(errors='replace')
        th = [int(x) for x in re.findall(r'BigSurfPowerThermal\d+" = "[^"]*celsius=(\d+)', t)]
        m = re.search(r'BigSurfPowerPackage" = "([^"]*)', t)
        if not th or not m:
            raise ValueError('no BigSurfPowerThermal/Package record in %s' % p)
        f = dict(kv.split('=', 1) for kv in m.group(1).split() if '=' in kv)
        return th, f, ('prochot=1' in t)

    try:
        a = rd(start_path)
        b = rd(end_path)
    except (OSError, ValueError) as e:
        return ['pwread: %s' % e]
    trip, lines = [], []
    for n, (th, f, hot) in (('start', a), ('end', b)):
        lines.append('%s: core max %d C (cores %s) package %s C package_mw %s prochot %s' % (
            n, max(th), th, f.get('celsius', '?'), f.get('package_mw', '?'), int(hot)))
        if max(th) >= 85 or int(f.get('celsius', 0)) >= 85:
            trip.append('%s temp' % n)
        if hot:
            trip.append('%s prochot' % n)
    if t0 is not None and t1 is not None and t1 > t0:
        esu = (int(a[1]['rapl_unit_raw'], 16) >> 8) & 0x1f
        de = (int(b[1]['energy_raw']) - int(a[1]['energy_raw'])) & 0xffffffff
        dt = t1 - t0
        w = de / (1 << esu) / dt
        lines.append('average package power %.2f W over %d s (RAPL energy delta)' % (w, dt))
        if w > 20:
            trip.append('avg power')
    lines.append('TRIP ' + ', '.join(trip) if trip else 'guard pass')
    return lines


def cmpclk_lines(run_dir, label=None):
    """Compact per-phase on-time and CPU clock line from slow-<label>.md and cpu-clock-<label>.md."""
    d = Path(run_dir)
    D = label or d.name
    slow_path = d / ('slow-%s.md' % D)
    ck_path = d / ('cpu-clock-%s.md' % D)
    if not slow_path.is_file() or not ck_path.is_file():
        return []
    slow = slow_path.read_text(errors='replace')
    ck = ck_path.read_text(errors='replace')
    if '## WindowServer main thread' not in ck or '## Busy MHz' not in ck:
        return []
    mt = ck.split('## WindowServer main thread')[1]
    bz = ck.split('## Busy MHz')[1].split('##')[0]
    out = []
    for ph in ('drag', 'mission_control', 'space_switch'):
        m = re.search(r'## %s\n\n(\d+) frames: (\d+) on time' % ph, slow)
        rm = re.search(r'\| %s \|(.*)' % ph, mt)
        bm = re.search(r'\| %s \|(.*)' % ph, bz)
        if not (m and rm and bm):
            continue
        fr, on = map(int, m.groups())
        if not fr:
            continue
        r = [c.strip() for c in rm.group(1).split('|')]
        b = [c.strip() for c in bm.group(1).split('|')][:8]
        mhz = [int(x.split('/')[0]) if x != '-' and '/' in x else 0 for x in b]
        out.append('%-6s %-15s ontime %4d/%4d %5.1f%%  main %6.2f ms/frame  onP %-6s MHz all/P/E %s/%s/%s  '
                   'busyMHz CPU0-3 %s  CPU4-7 %s' % (
                       D, ph, on, fr, 100 * on / fr, float(r[0]) / fr, r[1], r[2], r[3], r[4], mhz[:4], mhz[4:]))
    return out


def _load_sched_report():
    spec = importlib.util.spec_from_file_location('sched_report', ROOT / 'tools' / 'sched-report.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _f3_started(d):
    """None when the workload ran (workload.jsonl has workload_start), else why it did not."""
    try:
        if any('"workload_start"' in line for line in (d / 'workload.jsonl').read_text(errors='replace').splitlines()):
            return None
    except OSError:
        pass
    try:
        reply = json.loads((d / 'workload-reply.json').read_text(errors='replace'))
        return reply.get('error') or 'no workload_start marker (reply ok=%s)' % reply.get('ok')
    except (OSError, ValueError) as e:
        return 'no workload_start marker and no readable workload-reply.json (%s)' % e


def _f3_read(d, label=None):
    D = label or d.name
    slow = (d / ('slow-%s.md' % D)).read_text(errors='replace')
    main = json.loads((d / ('cpu-clock-%s.json' % D)).read_text(errors='replace'))['main_thread']
    out = {}
    for ph in F3_PHASES:
        f = re.search(r'## %s\n\n(\d+) frames: (\d+) on time[^\n]*' % ph, slow)
        fr, on = map(int, f.groups()) if f else (0, 0)
        # Idle slots served by the cursor plane are on-time responses (#763); frame-only stays for #118.
        c = re.search(r'(\d+) idle slot\(s\) served by the cursor plane', f.group(0)) if f else None
        served = int(c.group(1)) if c else 0
        if ph not in main['phases'] or not fr:
            continue
        m = main['phases'][ph]
        by = {k: float(v) for k, v in m['by_cpu_ms'].items()}
        t = sum(by.values())
        top = max(by, key=by.get) if by else '-'
        out[ph] = {
            'ontime': 100 * on / fr, 'frames': fr, 'cpu_ms': m['on_core_ms'] / fr, 'onp': m['on_p_pct'] or 0.0,
            'top_cpu': top, 'top_pct': 100 * by[top] / t if t else 0.0, 'mhz': m['mhz'] or 0,
            'cursor_served': served, 'ontime_cursor': 100 * (on + served) / (fr + served),
        }
    return D, out, int(main['tid'], 16)


def _f3_watts(d):
    """Workload-window package power from cpuclk/power.txt.
    Uses the `== state ... up` timestamps (which bracket the RAPL energy reads directly) when present, falling
    back to the first/last poll timestamps on older captures where `state before` preceded poll start."""
    pk, states, polls = [], [], []
    try:
        text = (d / 'cpuclk/power.txt').read_text(errors='replace')
    except OSError:
        return None
    for line in text.splitlines():
        m = re.match(r'== state \w+ up ([0-9.]+)', line)
        if m:
            states.append(float(m.group(1)))
            continue
        m = re.match(r'== poll \d+ up ([0-9.]+)', line)
        if m:
            polls.append(float(m.group(1)))
            continue
        m = re.search(r'"BigSurfPowerPackage" = "[^"]*rapl_unit_raw=([0-9a-f]+)[^"]*energy_raw=(\d+)', line)
        if m:
            pk.append((int(m.group(1), 16), int(m.group(2))))
    if len(pk) != 2:
        return None
    if len(states) == 2 and states[1] > states[0]:
        dt = states[1] - states[0]
    elif len(polls) >= 2 and polls[-1] > polls[0]:
        dt = polls[-1] - polls[0]
    else:
        return None
    j = ((pk[1][1] - pk[0][1]) & 0xffffffff) / (1 << ((pk[0][0] >> 8) & 0x1f))
    return j / dt, dt, j


def f3read_lines(run_dir, label=None, ref_dir=None, ref_label=None):
    """F3/S4a phase, chosen-core placement, power, and pass/fail lines for one ktrace-enabled measured boot."""
    d0 = Path(run_dir)
    D0 = label or d0.name
    why = _f3_started(d0)
    if why:
        return [
            '%s workload did not start: %s' % (D0, why),
            '%s F3 limits: NOT MET (workload did not start)' % D0,
            '%s S4a readings: NOT MET (workload did not start)' % D0,
        ]
    try:
        D, r, tid = _f3_read(d0, D0)
    except (OSError, KeyError, ValueError) as e:
        return [
            '%s f3read: missing or unreadable report (%s)' % (D0, e),
            '%s F3 limits: NOT MET (report missing)' % D0,
            '%s S4a readings: NOT MET (report missing)' % D0,
        ]
    lines = []
    ok = s4a = True

    def lim(name, good):
        nonlocal ok
        ok &= good
        return '%s %s' % (name, 'PASS' if good else 'FAIL')

    missing = [ph for ph in F3_PHASES if ph not in r]
    for ph in F3_PHASES:
        if ph not in r:
            continue
        x = r[ph]
        v = [lim('frames', x['ontime_cursor'] >= ONTIME[ph]), lim('onP>=95', x['onp'] >= 95),
             lim('MHz>=3500', x['mhz'] >= 3500)]
        s4a &= x['ontime'] >= ONTIME[ph] and x['onp'] >= 95 and x['mhz'] >= 3500
        if ph in CPUF:
            v.append(lim('cpu/frame<=%.1f' % CPUF[ph], x['cpu_ms'] <= CPUF[ph]))
        if ph in TARGET_2_0:
            v.append('2.0 target %d %% (reading): %s' % (
                TARGET_2_0[ph], 'reached' if x['ontime'] >= TARGET_2_0[ph] else 'not reached'))
        lines.append('%-6s %-15s ontime %5.1f%% (%d)  cpu/frame %5.2f ms  onP %5.1f%%  most-used CPU%s %5.1f%%  MHz %4d  '
                     'cursor-ontime %5.1f%% (+%d)  | %s' % (
                         D, ph, x['ontime'], x['frames'], x['cpu_ms'], x['onp'], x['top_cpu'], x['top_pct'], x['mhz'],
                         x['ontime_cursor'], x['cursor_served'], '  '.join(v)))
    rings = sorted(d0.glob('rings*.csv'))
    if not rings:
        cc, lost, sr = None, None, None
    else:
        sr = _load_sched_report()
        windows = sr.workload_windows_us(str(d0 / 'workload.jsonl'))
        wakes, lost_map = sr.ring_wakes([str(p) for p in rings], tid, windows[0][1] if windows else None)
        kt = d0 / 'trace.ktrace'
        ins = sr.ktrace_switch_ins(str(kt), tid, wakes[0][0]) if wakes and kt.is_file() else None
        cc, lost = sr.chosen_core(wakes, windows, ins), sum(lost_map.values())
    for ph in F3_PHASES:
        if cc is None:
            lines.append('%s %-15s chosen core: not recorded (no rings*.csv)' % (D, ph))
        else:
            lines.append('%s %-15s tid %d %s' % (D, ph, tid, sr.chosen_text(cc.get(ph))))
    if cc is not None:
        lines.append('%s ring records lost: %d' % (D, lost))
    w = _f3_watts(d0)
    lines.append('%s workload-window package power %s (epp0: 26.9 W)' % (
        D, '%.1f W over %.0f s (%.0f J)' % w if w else 'not computable'))
    if ref_dir:
        R, ref, _ = _f3_read(Path(ref_dir), ref_label)
        for ph in CPUF:
            if ph not in r or ph not in ref:
                continue
            q = r[ph]['cpu_ms'] / ref[ph]['cpu_ms']
            lines.append('%s %-15s cpu/frame %.2f vs %s %.2f ms: %+.1f %% | %s' % (
                D, ph, r[ph]['cpu_ms'], R, ref[ph]['cpu_ms'], 100 * (q - 1), lim('within 5 %', q <= 1.05)))
    if missing:
        ok = s4a = False
        lines.append('%s phases not recorded (no frames or no main-thread phase): %s' % (D, ' '.join(missing)))
    try:
        so_m = re.search(r'self-off=(\d+)', (d0 / 'sched-status-end.txt').read_text(errors='replace'))
        so = int(so_m.group(1)) if so_m else None
    except OSError:
        so = None
    s4a &= so == 0
    lines.append('%s self-off %s' % (D, 'not read (no sched-status-end.txt)' if so is None else so))
    lines.append('%s F3 limits: %s' % (D, 'ALL PASS' if ok else 'NOT MET'))
    lines.append('%s S4a readings (onP>=95, frames, MHz>=3500, self-off 0): %s' % (D, 'ALL PASS' if s4a else 'NOT MET'))
    return lines


def generate_report(run_dir, out_dir=None, label=None, no_ktrace=False, ref_dir=None, dmesg_text=None,
                    nvram_boot_args=None, run_analyze=True):
    """Host analysis and report generation over a split run directory (offline, zero Surface access)."""
    B = Path(run_dir).resolve()
    D = label or B.name
    out = Path(out_dir).resolve() if out_dir else B.parent
    out.mkdir(parents=True, exist_ok=True)
    py = [sys.executable, '-I']

    def text(p):
        try:
            return Path(p).read_text(errors='replace')
        except OSError:
            return ''

    def run_cmd(cmd, out_path=None):
        p = subprocess.run(cmd, capture_output=True, cwd=ROOT)
        if out_path:
            Path(out_path).write_bytes(p.stdout + p.stderr)
            return p.returncode, b''
        return p.returncode, p.stdout + p.stderr

    if run_analyze:
        alines = analyze_run(B)
        (out / ('%s.analyze.log' % D)).write_text('\n'.join(alines) + '\n')
    else:
        clean_plugin_log(B)

    if (B / 'sched-status-end.txt').is_file():
        s = text(B / 'sched-status-end.txt')
        ok = 'enable=enforce' in s and 'self-off=0 ' in s and 'prev=on aboveui=on link=0x0f' in s
        (out / 'schedon-end.txt').write_text('sched end ok\n' if ok else 'F3 STOP: not enforce/self-off/link at end\n')

    trace_args = [] if no_ktrace else ['--ktrace', str(B / 'trace.ktrace')]
    has_ktrace = no_ktrace or (B / 'trace.ktrace').is_file()
    lines = ['ktrace: off'] if no_ktrace else []
    cpu_json = B / ('cpu-clock-%s.json' % D)
    if (B / 'cpuclk/power.txt').is_file() and (B / 'workload.jsonl').is_file() and (
            has_ktrace or not cpu_json.is_file()):
        rc, _ = run_cmd(py + [str(ROOT / 'tools/cpu-clock.py'), str(B), '--power', str(B / 'cpuclk/power.txt')]
                        + (['--no-ktrace'] if no_ktrace else trace_args) + ['--label', D],
                        B / ('cpu-clock-%s.out' % D))
        lines.append('cpu-clock rc %d' % rc)
    elif cpu_json.is_file():
        lines.append('cpu-clock rc 0')
    else:
        lines.append('cpu-clock skipped (no cpuclk/power.txt)')

    slow_md = B / ('slow-%s.md' % D)
    if (B / 'pipe.log').is_file() and (B / 'workload.jsonl').is_file() and (has_ktrace or not slow_md.is_file()):
        rc, _ = run_cmd(py + [str(ROOT / 'tools/frame-budget.py'), 'measure', str(B), '--refresh-hz', '120',
                              '--report', str(B / 'a1mid/first.txt'), '--report', str(B / 'a1mid/end.txt')]
                        + trace_args + ['--slow', '--label', D], B / ('budget-%s.out' % D))
        lines.append('budget rc %d' % rc)
    elif slow_md.is_file():
        lines.append('budget rc 0')
    else:
        lines.append('budget skipped (no pipe.log or workload.jsonl)')

    lines += [l for l in text(B / 'cpuclk/t.txt').splitlines() if 'poll end' in l]
    if (B / 'gtfreq/samples.bin').is_file() and (B / 'workload.jsonl').is_file():
        rc, _ = run_cmd(py + [str(ROOT / 'tools/gt-freq.py'), str(B), '--label', D], B / ('gt-freq-%s.out' % D))
        lines.append('gt-freq rc %d' % rc)
    lines += ['gtfreq ' + l for l in text(B / 'gtfreq/t.txt').splitlines() if 'poll end' in l or 'gtfreq:' in l]
    lines.append('== idle (console -> before workload)')
    lines += pwread_lines(B / 'power-console.txt', B / 'power-boot.txt')
    lines.append('== after workload')
    lines += pwread_lines(B / 'power-boot.txt', B / 'power-end.txt')
    therm = lambda t: [l for l in t.splitlines() if any(k in l.lower() for k in ('prochot', 'thermal', 'throttl'))
                       and 'throttle_mask' not in l]
    lines += therm(text(B / 'dmesg-early.txt'))[:3]
    if dmesg_text:
        lines += [l for l in dmesg_text.splitlines() if any(k in l.lower() for k in (
            'prochot', 'thermal', 'throttl', 'panic', 'shootdown', 'cross-call', 'timeout'))
            and 'throttle_mask' not in l][:5]
    lines.append('== hwp')
    lines.append(text(B / 'hwp.txt').rstrip())
    lines.append('== health')
    for f in ('wspid.txt', 'xe-before.txt', 'xe-end.txt'):
        lines.append(text(B / f).rstrip())
    before = set(text(B / 'ips-before.txt').split())
    after = text(B / 'ips-after.txt').split()
    lines.append('ips new: %s ' % ' '.join(sorted(x for x in after if x not in before)))
    nv = nvram_boot_args
    if nv is None:
        nv = next((l for l in text(B / 'boot-pre.txt').splitlines() if l.startswith('boot-args\t')), '')
    running = text(B / 'bootargs-running.txt').strip().replace('kern.bootargs: ', '', 1)
    if nv and running and nv.replace('boot-args\t', '', 1) == running:
        lines.append('running = nvram')
    f3_path = out / ('%s.f3read.txt' % D)
    if no_ktrace:
        reader = SURFACE_DIR / 'f3read-no-ktrace.py'
        rc, readings = run_cmd(py + [str(reader), str(B), '--label', D])
        lines.append('f3read rc %d' % rc)
        lines.append(readings.decode(errors='replace').rstrip())
        f3_path.write_bytes(readings)
    else:
        lines += cmpclk_lines(B, D)
        f3_lines = f3read_lines(B, label=D, ref_dir=ref_dir)
        f3_path.write_text('\n'.join(f3_lines) + '\n')
    # Last, because the onP verdict it carries is f3read's, and f3read reads the slow report frame-budget wrote above.
    lines.append('== felt lag')
    lines.append(text(out / 'schedon-end.txt').rstrip())
    if (B / 'pipe.log').is_file() and (B / 'workload.jsonl').is_file():
        lines.append(run_cmd(py + [str(ROOT / 'tools/frame-budget.py'), 'felt-lag', str(B), '--label', D,
                                   '--f3read', str(f3_path)])[1].decode(errors='replace').rstrip())
    else:
        lines.append('felt-lag skipped (no pipe.log or workload.jsonl)')
    (out / ('%s.post.txt' % D)).write_text('\n'.join(lines) + '\n')
    return 0


# ---- Surface access -----------------------------------------------------------------------------------------

def load_surface():
    spec = importlib.util.spec_from_file_location('surface_tool', ROOT / 'tools' / 'surface.py')
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


_TRANSPORTS = {}


def _transport_mod():
    if 'lib' not in _TRANSPORTS:
        _TRANSPORTS['lib'] = runpy.run_path(str(ROOT / 'tools/surface_transport.py'))
    return _TRANSPORTS['lib']


def ssh(h, command, timeout=60, data=None):
    """COMMAND on host H through tools/surface_transport.py: ssh, or local on the device for the access file's
    own host."""
    lib = _transport_mod()
    return lib['transport'](lib['read_access'](), h, connect_timeout=8).run(command, data, timeout)


def pick_host(surface):
    """First reachable host: when on_device local transport is selected, only its own target; otherwise the
    configured host and the two Surface aliases (a ping or an open port 22 proves nothing here)."""
    lib = _transport_mod()
    access = lib['read_access']()
    if access and lib['kind_of'](access) == 'local':
        candidates = [surface.target()]
    else:
        candidates = list(dict.fromkeys([surface.target(), 'surface-macos-lan', 'surface-macos']))
    for h in candidates:
        try:
            if ssh(h, 'true', timeout=15).returncode == 0:
                return h
        except subprocess.TimeoutExpired:
            pass
    return None


def root_run(surface, h, script, timeout=120):
    data = (surface.access()['sudo_password'] + '\n').encode() + script
    remote = ('IFS= read -r P; S=$(mktemp /tmp/rsXXXX); cat > "$S"; '
              'printf "%s\\n" "$P" | sudo -S -p "" sh "$S"; rc=$?; rm -f "$S"; exit $rc')
    return ssh(h, remote, timeout=timeout, data=data)


class Run:
    def __init__(self, a):
        self.a = a
        self.out = Path(a.out).resolve()
        self.out.mkdir(parents=True, exist_ok=True)
        self.run = self.out / a.label
        self.log = (self.out / ('%s.fetch.log' % a.label)).open('a')
        sf = getattr(a, 'status_file', None)
        self.status = Path(sf) if sf else self.out / ('%s.status.txt' % a.label)

    def note(self, text):
        self.log.write('%s %s\n' % (time.strftime('%H:%M:%S'), text))
        self.log.flush()

    def st(self, text):
        self.status.parent.mkdir(parents=True, exist_ok=True)
        with self.status.open('a') as f:
            f.write('%s [STATUS] %s\n' % (time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), text))


def stage_status(path):
    r = subprocess.run([sys.executable, '-I', str(ROOT / 'tools' / 'stage-xe.py'), 'status'], capture_output=True,
                       timeout=120)
    Path(path).write_bytes(r.stdout)


def cmd_run(a):
    if not a.park_textedit:
        return run_workload(a)
    mb = os.environ.get('MEASURED_UP_START', '')
    if not mb.isdigit() or window_refusal(a.n, a.latest_start, int(mb), park=True):
        print('workload-run: no time for scene setup before the measured window', file=sys.stderr)
        return 5
    surface = load_surface()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    gui = [sys.executable, '-I', str(ROOT / 'tools/surface-gui.py')]
    try:
        with (out / 'quit-user-apps.json').open('wb') as data, (out / 'quit-user-apps.txt').open('wb') as log:
            try:
                setup = subprocess.run(gui + ['quit-user-apps', '--park-relaunched'], stdout=data, stderr=log,
                                       timeout=a.n - a.latest_start - int(mb))
            except subprocess.TimeoutExpired as error:
                print(f'workload-run: {error}', file=sys.stderr)
                return 5
        if setup.returncode:
            result = 5
        else:
            up, state = surface.console_reading()
            result = (run_workload(a, up) if state == 'unlocked' and up is not None
                      and not window_refusal(a.n, a.latest_start, up) else 5)
    finally:
        with (out / 'restore-windows.json').open('wb') as data:
            restore = subprocess.run(gui + ['restore-windows'], stdout=data, stderr=subprocess.STDOUT, timeout=130)
            restore_rc = restore.returncode
    return result or (10 if restore_rc else 0)


def upload_files():
    """The Surface side of the run: tools/workload-run's scripts, awk programs and Python pollers (gtfreq.py)."""
    return sorted(p for p in SURFACE_DIR.iterdir() if p.suffix in ('.sh', '.awk', '.py'))


def _upload_bundle(files, params_path):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w') as archive:
        for p in files:
            archive.add(p, arcname=p.name)
        archive.add(params_path, arcname='params.sh')
    return buf.getvalue()


def run_workload(a, start_up=None):
    mb = os.environ.get('MEASURED_UP_START')
    if not mb or not mb.isdigit():
        print('workload-run: run only as the --workload-cmd of tools/surface.py measured-boot (MEASURED_UP_START)',
              file=sys.stderr)
        return 1
    mb = int(mb) if start_up is None else start_up
    run_id = secrets.token_hex(16)
    try:
        params = params_text(a, mb, run_id)
    except ScheduleError as e:
        print('workload-run: %s' % e, file=sys.stderr)
        return 1
    surface = load_surface()
    r = Run(a)
    r.run.mkdir(parents=True, exist_ok=True)
    h = pick_host(surface)
    (r.run / 'waitup.txt').write_text('measured-boot start up %d\n' % mb + ('host %s\n' % h if h else ''))
    if not h:
        r.st('boot %s: no ssh path answers' % a.label)
        return 1
    params_path = r.out / ('%s.params.sh' % a.label)
    params_path.write_text(params)
    r.note('host %s, params %s' % (h, params_path))
    files = upload_files()
    payload = _upload_bundle(files, params_path)
    up = ssh(h, 'rm -rf %s && mkdir -p %s && tar -C %s -xf -' % (REMOTE, REMOTE, REMOTE), timeout=120, data=payload)
    if up.returncode:
        r.note('upload rc %d; protocol not started' % up.returncode)
        return 10
    lr = subprocess.run([sys.executable, '-I', str(ROOT / 'tools/surface.py'), 'root-script',
                         str(SURFACE_DIR / 'launch.sh'), '--timeout', '120'], capture_output=True, timeout=130)
    r.note('upload rc %d, launch rc %d %s' % (up.returncode, lr.returncode,
                                              (lr.stdout + lr.stderr).decode(errors='replace').strip()))
    if lr.returncode:
        r.st('boot %s: protocol launch failed (see %s)' % (a.label, r.log.name))
        return 10
    rc, started = poll(r, surface, h, mb, run_id)
    if not started:
        return 10
    h = pick_host(surface) or h
    if not fetch(r, h, run_id):
        return 10
    ran = (r.run / 'run.log').exists()
    if ran:
        host_reads(r, h)
        r.st('HANDS FREE: boot %s done' % a.label)
        alines = analyze_run(r.run)
        (r.out / ('%s.analyze.log' % a.label)).write_text('\n'.join(alines) + '\n')
        ws = ssh(h, 'echo "ws-final $(pgrep -x WindowServer | head -1) up $(( $(date +%s) - $(sysctl -n kern.boottime | '
                    'sed -E "s/^\\{ sec = ([0-9]+),.*/\\1/") ))"')
        with (r.run / 'wspid.txt').open('ab') as f:
            f.write(ws.stdout)
    if a.report:
        report(r, surface, h, analyzed=ran)
    return 10 if rc is None else rc


def poll(r, surface, h, mb, run_id):
    """Wait for protocol.sh's `done rc=N`, relaying its status lines and taking the host-side stage-xe status at
    its pre and end reads."""
    deadline = time.time() + max(0, r.a.n + r.a.trace_for + 15 - mb) + 1500
    seen, took = 0, set()
    started = False
    while time.time() < deadline:
        try:
            p = ssh(h, 'cd %s 2>/dev/null || exit 0; cat run-id 2>/dev/null; echo ---; '
                    'cat state 2>/dev/null; echo ---; cat status.txt 2>/dev/null; true' % OUTPUT, 30)
        except subprocess.TimeoutExpired:
            p = None
        if p is None or p.returncode == 255:
            h = pick_host(surface) or h
            time.sleep(10)
            continue
        observed, _, rest = p.stdout.decode(errors='replace').partition('---\n')
        if observed.strip() != run_id:
            time.sleep(5)
            continue
        started = True
        state, _, status = rest.partition('---\n')
        lines = status.splitlines()
        for line in lines[seen:]:
            r.st(line)
        seen = len(lines)
        state = state.strip()
        # pre: from the pre reads to the end reads; end: at the end reads, or at a clean done when the 5 s poll
        # missed them.
        for tag, at in (('pre', ('pre-reads', 'end-reads')), ('end', ('end-reads', 'done rc=0'))):
            if tag not in took and state in at:
                stage_status(r.run / ('%s.status.json' % tag))
                took.add(tag)
                r.note('stage-xe status %s at state %s' % (tag, state))
        if state.startswith('done rc='):
            r.note(state)
            return int(state.split('=', 1)[1]), started
        time.sleep(5)
    r.note('no done state before the deadline')
    r.st('boot %s: the protocol did not finish in time' % r.a.label)
    return None, started


def fetch(r, h, run_id):
    p = ssh(h, 'tar -C /Users/Shared -cf - workload-run', timeout=900)
    raw = r.out / ('.raw-%s' % r.a.label)
    shutil.rmtree(raw, ignore_errors=True)
    raw.mkdir(parents=True)
    try:
        with tarfile.open(fileobj=io.BytesIO(p.stdout)) as t:
            t.extractall(raw, filter='data')
    except tarfile.TarError as e:
        r.note('fetch: no tree (%s): %s' % (e, p.stderr.decode(errors='replace').strip()[:300]))
    captured = raw / 'workload-run'
    try:
        observed = (captured / 'run-id').read_text().strip()
    except OSError:
        observed = ''
    if observed != run_id:
        r.note('fetch declined evidence without this protocol invocation ID')
        if not r.a.keep_raw:
            shutil.rmtree(raw, ignore_errors=True)
        return False
    moved = split(captured, r.run, r.a.label)
    po = ssh(h, 'cat %s/protocol.out' % REMOTE)
    (r.out / ('%s.mboot.log' % r.a.label)).write_bytes(po.stdout)
    r.note('fetched %d B (tar rc %d), %d entries into %s' % (len(p.stdout), p.returncode, len(moved), r.run))
    if not r.a.keep_raw:
        shutil.rmtree(raw, ignore_errors=True)
    return True


def host_reads(r, h):
    """Post-run host reads over ssh/local: listings, shader fill log, loaded kexts, Wi-Fi, late plugin log."""
    B = r.run
    reads = {'remote-ls.txt': 'ls -lR %s/cap' % OUTPUT,
             'fill-ls.txt': 'ls -l /tmp/nvmtl.log /tmp/nvmtl-passtime-request /Library/Logs/BigSurf/; '
                            'S=/Library/GPUBundles/BigSurfShaderStore; ls -l $S; cat $S/state.json 2>/dev/null; '
                            'launchctl print system/org.bigsurf.shaderfill 2>/dev/null | grep -E "state =|runs =|last exit"',
             'loaded.txt': 'sysctl -n kern.bootsessionuuid; nvram boot-args; kmutil showloaded --list-only 2>/dev/null'
                           ' | grep -i bigsurf | awk "{print \\$6, \\$7, \\$8}"',
             'wifi.txt': 'ifconfig en1; ioreg -l -w0 | grep -oE "\\"(TxResponsesIgnored|TxResponseIgnoredLast|'
                         'RecoveryRequests|RecoveryState)\\" = [0-9a-fx]+"',
             'plugin-late.log': 'cat /tmp/nvmtl.log',
             'shaderfill.log': 'cat /Library/Logs/BigSurf/shaderfill.log'}
    for name, cmd in reads.items():
        try:
            p = ssh(h, cmd, timeout=120)
        except subprocess.TimeoutExpired:
            continue
        err = b'' if name in ('plugin-late.log', 'shaderfill.log', 'loaded.txt') else p.stderr
        (B / name).write_bytes(p.stdout + err)


def report(r, surface, h, analyzed=False):
    """Collect post-run scheduler/dmesg/NVRAM reads over ssh and generate the tracked reports."""
    B = r.run
    st = ssh(h, 'sysctl -n kern.bigsurf_sched.status')
    (B / 'sched-status-end.txt').write_bytes(st.stdout + st.stderr)
    stats = root_run(surface, h, b'/usr/local/libexec/bigsurf-sched stats\n')
    (B / 'sched-stats-end.txt').write_bytes(stats.stdout + stats.stderr)
    dm = root_run(surface, h, b'dmesg\n', timeout=120).stdout.decode(errors='replace')
    nv = ssh(h, 'nvram boot-args').stdout.decode(errors='replace').strip()
    generate_report(B, out_dir=r.out, label=r.a.label, no_ktrace=r.a.no_ktrace,
                    ref_dir=getattr(r.a, 'ref', None), dmesg_text=dm, nvram_boot_args=nv,
                    run_analyze=not analyzed)


def add_schedule_args(p):
    p.add_argument('--n', '--trace-after', dest='n', type=int, required=True,
                   help='bigsurf-present-trace-after of the boot')
    p.add_argument('--trace-for', type=int, default=90, help='bigsurf-present-trace-for of the boot (default 90)')
    p.add_argument('--textedit', type=float, default=-45, help='TextEdit open, offset from N (default -45)')
    p.add_argument('--settings', type=float, default=0.5, help='System Settings open, offset from N (default 0.5)')
    p.add_argument('--workload', type=float, default=18, help='workload launch, offset from N (default 18)')
    p.add_argument('--ktrace-offset', type=int, help='start the scheduler capture at workload launch plus '
                   'this many seconds (default -3); only shifts scheduler coverage')
    p.add_argument('--ktrace-for', type=int, default=60, help='scheduler ktrace duration in seconds (default 60)')
    p.add_argument('--cpuclk', dest='cpuclk', action='store_true', default=True,
                   help='collect BigSurfPower CPU clock samples around the workload (default)')
    p.add_argument('--no-cpuclk', dest='cpuclk', action='store_false',
                   help='skip CPU-clock sampling around the workload')
    p.add_argument('--poll-start', type=float, default=-6,
                   help='CPU clock sampling start offset from workload launch, s (default -6)')
    p.add_argument('--poll-end', type=float, default=67,
                   help='CPU clock sampling end offset from workload launch, s (default 67)')
    p.add_argument('--poll-interval', type=float, default=0.25,
                   help='CPU clock sampling interval, s (default 0.25)')
    p.add_argument('--gtfreq-interval', type=float, default=0.002,
                   help='GT 0 frequency poll interval over the CPU clock window, s (default 0.002; 0: off)')
    p.add_argument('--latest-start', type=int, default=145, help='measured-boot start no later than N minus this')
    p.add_argument('--latest-run', type=int, default=50, help='run start no later than N minus this')


UNEXPANDED = '\0'   # preflight: marks an argument the shell would expand ($run, `cmd`), whose value is not known


def preflight(argv, boot_args, at_uptime, quit_apps=None):
    """For tools/surface.py measured-boot, before it reboots: the reasons the arguments ARGV (the words after
    workload-run.py in the --workload-cmd, or in the script it runs) cannot give a result in a boot with BOOT_ARGS
    whose workload gate is --at-uptime AT_UPTIME; [] when nothing is known against them. The start is never earlier
    than the gate, so a gate past the window is a certain exit 5 after the reboot (run 1121c: --at-uptime 420 with
    bigsurf-present-trace-after=360). QUIT_APPS is measured-boot's --quit-user-apps keep list, None without the
    option. An argument holding UNEXPANDED is not judged."""
    known = lambda v: UNEXPANDED not in str(v)
    errors = io.StringIO()
    try:
        with contextlib.redirect_stderr(errors):
            a = parser().parse_args(argv)
    except SystemExit:
        if not all(known(v) for v in argv):
            return []
        return ['workload-run.py refuses these arguments: %s' % (errors.getvalue().strip().splitlines() or ['?'])[-1]]
    if a.command != 'run':
        return []
    reasons = []
    try:
        schedule_args(a)
    except ScheduleError as e:
        reasons.append(str(e))
    have = boot_args.split()
    after = [t.split('=', 1)[1] for t in have if t.startswith('bigsurf-present-trace-after=')]
    if after != [str(a.n)]:
        reasons.append('workload-run has --n %d and the boot-args %s' % (
            a.n, 'bigsurf-present-trace-after=%s' % after[-1] if after else 'no bigsurf-present-trace-after'))
    missing = [t for t in fixed_tokens(a.n, a.trace_for) + (a.token or [])
               if known(t) and [h for h in have if h.partition('=')[0] == t.partition('=')[0]] != [t]]
    if missing:
        reasons.append('the boot-args lack %s, which workload-run requires of the boot' % ' '.join(missing))
    late = window_refusal(a.n, a.latest_start, at_uptime, a.park_textedit)
    if late:
        reasons.append('--at-uptime %d: %s' % (at_uptime, late))
    if a.park_textedit and quit_apps is not None and not any(
            k.strip() in ('TextEdit', 'com.apple.TextEdit') for keep in quit_apps for k in keep.split(',')):
        reasons.append('--quit-user-apps quits TextEdit before workload-run --park-textedit can park its windows '
                       '(drop --quit-user-apps: --park-textedit prepares the scene itself)')
    return reasons


def parser():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='command', required=True)
    r = sub.add_parser('run')
    add_schedule_args(r)
    r.add_argument('--out', required=True, help='boot directory; the run dir is OUT/LABEL')
    r.add_argument('--label', default='w1', help='run dir name and report label')
    sched = r.add_mutually_exclusive_group()
    sched.add_argument('--sched', dest='sched', action='store_true', default=False,
                       help='F3/S4a collection: shadow 60 s, enforce, rings')
    sched.add_argument('--no-sched', dest='sched', action='store_false',
                       help='skip BigSurfSched enforce transition and ring collection (default)')
    kt = r.add_mutually_exclusive_group()
    kt.add_argument('--ktrace', dest='no_ktrace', action='store_false', default=False,
                    help='collect scheduler ktrace (default)')
    kt.add_argument('--no-ktrace', dest='no_ktrace', action='store_true',
                    help='skip scheduler ktrace; retain display, GPU plugin and optional --sched ring collection')
    r.add_argument('--power-boost', action='store_true', help='read boost and package telemetry around the workload')
    r.add_argument('--park-textedit', action='store_true', help='prepare the desktop and restore TextEdit windows after the run')
    r.add_argument('--pass-away', type=pass_away, default=[], help='away switches for the pass-timer toucher, e.g. 1,4')
    r.add_argument('--top', action='store_true', help='top snapshots (4 x 15 s by CPU) from the workload launch')
    r.add_argument('--token', action='append', help='a boot-args token the running boot must carry (repeatable; '
                   'the fixed profile always requires presentation trace, its window, GPU stats and CPU telemetry)')
    r.add_argument('--route', default='nir', help="WindowServer start line's route= (default nir; '' skips)")
    r.add_argument('--settle', type=int, default=90, help='desktop settle after the unlock, s (default 90)')
    r.add_argument('--user', default='owner')
    r.add_argument('--status-file', help='live status log path (default OUT/LABEL.status.txt)')
    r.add_argument('--ref', help='optional reference run dir for F3 cpu/frame comparison')
    r.add_argument('--no-report', dest='report', action='store_false')
    r.add_argument('--keep-raw', action='store_true', help='keep the fetched tree in OUT/.raw-LABEL')
    b = sub.add_parser('boot-args', help='print complete boot arguments for a profile without touching the device')
    b.add_argument('profile', choices=('everyday', 'stats', 'fixed'))
    b.add_argument('--from', dest='source', type=Path, required=True, help='saved current NVRAM or raw boot-args value')
    b.add_argument('--n', '--trace-after', dest='n', type=int, default=360,
                   help='fixed presentation window start in uptime seconds')
    b.add_argument('--trace-for', type=int, default=90, help='fixed presentation window length in seconds')
    s = sub.add_parser('schedule')
    add_schedule_args(s)
    sp = sub.add_parser('split')
    sp.add_argument('raw'); sp.add_argument('rundir'); sp.add_argument('--label', required=True)
    sp.add_argument('--out', help='report output directory when --report is passed (default RUNDIR parent)')
    sp.add_argument('--report', action='store_true', help='generate the offline reports after splitting')
    sp.add_argument('--no-ktrace', action='store_true', help='skip ktrace-dependent report steps')
    sp.add_argument('--ref', help='optional reference run dir for F3 cpu/frame comparison')
    rp = sub.add_parser('report', help='clean logs and build the offline reports on an existing run directory')
    rp.add_argument('rundir')
    rp.add_argument('--label', help='report label (default RUNDIR name)')
    rp.add_argument('--out', help='report output directory (default RUNDIR parent)')
    rp.add_argument('--no-ktrace', action='store_true', help='skip ktrace-dependent report steps')
    rp.add_argument('--ref', help='optional reference run dir for F3 cpu/frame comparison')
    return ap


def main(argv=None):
    a = parser().parse_args(argv)
    if a.command == 'boot-args':
        try:
            print(profile_boot_args(a.source.read_text(), a.profile, a.n, a.trace_for))
        except (OSError, ValueError) as error:
            print(f'workload-run: {error}', file=sys.stderr)
            return 2
        return 0
    if a.command == 'schedule':
        try:
            t = schedule_args(a)
        except ScheduleError as e:
            print('workload-run: %s' % e, file=sys.stderr)
            return 1
        for k, v in t.items():
            print('%-15s %s' % (k, fmt(v)))
        return 0
    if a.command == 'split':
        for m in split(a.raw, a.rundir, a.label):
            print(m)
        if a.report:
            return generate_report(a.rundir, out_dir=a.out, label=a.label, no_ktrace=a.no_ktrace, ref_dir=a.ref)
        return 0
    if a.command == 'report':
        return generate_report(a.rundir, out_dir=a.out, label=a.label, no_ktrace=a.no_ktrace, ref_dir=a.ref)
    return cmd_run(a)


if __name__ == '__main__':
    sys.exit(main())
