#!/usr/bin/env python3
"""Host-only #705 boot/login gap inventory; no Surface commands.

Run with python3 -I. --summary is measured-boot/summary.json; --ktrace is
its early/early.ktrace (or the system decoder's text); --recorder is
 early/bigsurf-stall.tgz or an unpacked bigsurf-stall directory. Never
concatenate traces from different boots. --workload supplies timebase from
workload.jsonl for a workload-only smoke; --flips adds its BSXF flip dump.

--launches reads the operator's JSONL: app, bundle, boottime_sec,
boottime_usec, launch_wall, launch_uptime, pid, first_window_wall,
poll_interval_s, timeout_s, window_seen. New rows add launch_mach_s
(CLOCK_UPTIME_RAW) and the successful SurfaceGUI query's window_tick_before
and window_tick_after (mach_absolute_time). The sibling launch-context.json
supplies the boot UUID and SurfaceGUI timebase. Legacy launch_uptime is wall
minus boottime. Legacy wall projections remain conditional. Window list
queries observe visibility and supply an upper bound on its onset.

Optional --identities JSON is ONLY for externally observed thread lifetimes:
{"boot_uuid":"...", "threads":[{"pid":214,"tid":952,
 "start_tick":123,"end_tick":456,"role":"WindowServer main",
 "evidence":"path/to/sample + observed lifetime bounds"}]}
TIDs are decimal integers; role='app main' identifies an application's main
thread similarly. A sample alone does not establish lifetime bounds.
Without this evidence WindowServer selection reuses frame-budget's most
on-core heuristic; app selection uses lowest observed TID (first-thread
inference). Both are per PID/observed lifetime and explicitly labeled, not
identity proof. All candidate waits are retained. Explicit main identities
override heuristics within their lifetime bounds. App first-frame identity
is never inferred from PID or the next global flip.

Example R18 invocation (from the repository, substitute the collected run):
  python3 -I tools/boot-gap-report.py --summary RUN/summary.json
    --ktrace RUN/early/early.ktrace --recorder RUN/early/bigsurf-stall.tgz
    --launches RUN/launches.jsonl --out RUN/boot-gap-report.json
Default interval is boot..300s and strict threshold is >500ms. BSXF flip
samples timestamp commit entry. --launch-capture reads same-boot BSXF and
BigSurfPipe K9 latches, with exact pipe event count and drop checks.
JSON --out contains every measured > --threshold-ms interval and explicit
coverage/identity limitations; stdout is bounded. Source stages refer to
frame-budget.py STAGES (#118); flip spacing/launch visibility are boot/login
phase observations, not exact causal attributions. Ring gaps are measured
only between consecutive successful sequences IN ONE dump, never across
recorder restarts, capture boundaries, overwritten samples or different boots.
The scheduler decoder streams the complete trace, preserving state across
file chunks; backward timestamps/loss/lifecycle invalidate pending state.
"""
import argparse
from collections import defaultdict
import importlib.util
import json
import math
from pathlib import Path
import re
import plistlib
import struct
import tarfile
import tempfile

_spec = importlib.util.spec_from_file_location('frame_budget', Path(__file__).with_name('frame-budget.py'))
fb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fb)


def load(path):
    return json.loads(Path(path).read_text())


def trace_metadata(path):
    """Only ktrace v3's bounded file-header metadata, not its event chunks.

    Header chunk 0x55aa0300/v1 has numer, denom, continuous/absolute start
    tick, wall sec/usec, timezone and flags. Its nested machine-info chunk
    0x8c00 is a plist. Other chunks (including event chunks) stay with the
    existing system decoder. Unknown formats remain explicitly unverified.
    """
    with open(path, 'rb') as f:
        prefix = f.read(16)
        if len(prefix) != 16:
            return {}
        tag, version, size = struct.unpack('<IIQ', prefix)
        if tag != 0x55aa0300 or version != 1:
            return {}
        if not 40 <= size <= 16 * 1024 * 1024:
            raise ValueError('invalid/oversized ktrace metadata header')
        data = f.read(size)
    if len(data) != size:
        raise ValueError('truncated ktrace metadata header')
    numer, denom, tick, wall, usec, timezone, _dst, flags = struct.unpack_from('<IIQQIiII', data)
    # The wall field is UNIX epoch seconds. The timezone is separate metadata.
    # R21's raw wall-minus-mach agrees with the post-step recorder and the
    # launch writer; subtracting 480 minutes introduces a second clock step.
    result = dict(numer=numer, denom=denom, start_tick=tick,
                  wall_s=wall + usec / 1e6, timezone_minutes=timezone, flags=flags)
    offset = 40
    while offset + 16 <= len(data):
        tag, _subtag, size = struct.unpack_from('<IIQ', data, offset)
        end = offset + 16 + size
        if end > len(data):
            raise ValueError('metadata subchunk exceeds ktrace header')
        if tag == 0x8c00:
            info = plistlib.loads(data[offset + 16:end])
            result['boot_uuid'] = info.get('boot_uuid')
        offset = (end + 7) & ~7
    return result


def recorder_inputs(path, boot):
    """Read matching capture samples and flip dumps without extracting an archive."""
    if not path:
        return [], [], {}
    path = Path(path)

    def read(names, read_bytes):
        logs = [line for base in ('stall.log.1', 'stall.log') for name in names
                if Path(name).name == base for line in read_bytes(name).decode(errors='replace').splitlines()]
        runs = fb.read_stall_log(logs)
        caps = {v.get('capture') for r in runs if str(r['boot']).lower() == boot.lower()
                for v in r['triggers'].values()}
        dumps, samples = [], {}
        for name in names:
            file = Path(name)
            if file.parent.name not in caps:
                continue
            if file.name == 'flips.bin':
                dumps.append((str(file), read_bytes(name)))
            elif file.name == 'ws.sample':
                samples[file.parent.name] = read_bytes(name).decode(errors='replace')
        return runs, dumps, samples

    if path.is_dir():
        names = [str(f) for f in path.glob('stall.log*') if f.is_file()]
        names.extend(str(f) for f in path.glob('cap-*/*')
                     if f.name in ('flips.bin', 'ws.sample') and f.is_file())
        return read(sorted(names), lambda name: Path(name).read_bytes())
    with tarfile.open(path, 'r:*') as ar:
        members = {m.name: m for m in ar.getmembers() if m.isfile()}
        return read(list(members), lambda name: ar.extractfile(members[name]).read())


def launch_mach_interval(row, context, numer, denom):
    """A same-boot launch and the window-list query that first saw its window."""
    clock = context.get('helper_status', {})
    start = row.get('launch_mach_s')
    before, after = row.get('window_tick_before'), row.get('window_tick_after')
    if not (context and (clock.get('numer'), clock.get('denom')) == (numer, denom)
            and type(start) in (float, int) and math.isfinite(start)
            and type(before) is int and type(after) is int):
        return None
    lo, hi = (t * numer / denom / 1e9 for t in (before, after))
    if 0 <= start <= lo <= hi:
        return start, lo, hi
    return None


def _parse_args():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--summary', required=True)
    p.add_argument('--ktrace', required=True)
    p.add_argument('--ktrace-window2', type=Path,
                   help='measured-boot early/window2.ktrace (the trace armed at the first owner launch); read after '
                        '--ktrace, with the state between the two windows invalidated and the gap reported')
    p.add_argument('--recorder')
    p.add_argument('--flips', action='append', default=[])
    p.add_argument('--launch-capture', type=Path,
                   help='measured-boot first-launch early directory with same-boot pipe and BSXF captures')
    p.add_argument('--workload', help='timebase fallback for non-boot smoke evidence')
    p.add_argument('--launches')
    p.add_argument('--launch-context', help='defaults to launch-context.json beside --launches; contains boot UUID and host/Surface offset uncertainty')
    p.add_argument('--system', help='collected system.txt; preserved as provenance, not a wall/mach clock bridge')
    p.add_argument('--identities')
    p.add_argument('--start-s', type=float, default=0)
    p.add_argument('--end-s', type=float,
                   help='end of the requested interval; default: the launch writer\'s observation end (login '
                        'uptime plus --launch-window from launch-context.json), else 300')
    p.add_argument('--threshold-ms', type=float, default=500)
    p.add_argument('--out', required=True)
    a = p.parse_args()
    if a.end_s is None:
        a.end_s = 300.0
        if a.launches:
            context_file = Path(a.launch_context) if a.launch_context else Path(a.launches).with_name('launch-context.json')
            try:
                context = json.loads(context_file.read_text())
                if context.get('launch_window_s'):
                    a.end_s = max(a.end_s, float(context['initial_uptime']) + float(context['launch_window_s']))
            except (OSError, ValueError, KeyError):
                pass
    if not 0 <= a.start_s < a.end_s or a.threshold_ms <= 0:
        p.error('require 0 <= start < end and positive threshold')
    summary = load(a.summary)
    boots = [b['boot_uuid'] for b in summary.get('boots', []) if b.get('boot_uuid')]
    if not boots:
        p.error('summary has no measured boot UUID')
    boot = boots[-1]
    return p, a, boot


def _launch_capture(p, a, boot, issues):
    pipe_usable = False
    capture_flips = capture_heads = None
    if a.launch_capture:
        capture = a.launch_capture
        receipt = capture / 'launch-capture-boot.txt'
        captured = receipt.read_text().splitlines() if receipt.is_file() else []
        if [v.strip().lower() for v in captured] != [boot.lower()] * 2:
            p.error('first-launch capture boot UUID is missing or differs from measured boot')
        if (capture / 'launch-flips.bin').is_file():
            capture_flips = capture / 'launch-flips.bin'
        if (capture / 'launch-flip-heads.bin').is_file():
            capture_heads = (capture / 'launch-flip-heads.bin').read_bytes()
            if len(capture_heads) != 64:
                issues.append('First-launch flip-head sample has unexpected size.')
                capture_heads = None
        status = capture / 'launch-pipe.status'
        pipe_usable = (status.is_file() and status.read_text().strip() == 'log_rc=0'
                       and (capture / 'launch-pipe.log').is_file())
        if not pipe_usable:
            issues.append('First-launch BigSurfPipe log collection did not finish successfully.')
    return pipe_usable, capture_flips, capture_heads


def _trace_clock(p, a, boot, selected):
    metadata = trace_metadata(a.ktrace)
    if a.ktrace_window2:
        w2 = trace_metadata(a.ktrace_window2)
        if w2.get('boot_uuid') and w2['boot_uuid'].lower() != boot.lower():
            p.error('window 2 trace boot UUID differs from measured-boot summary')
    if metadata.get('boot_uuid') and metadata['boot_uuid'].lower() != boot.lower():
        p.error('raw trace boot UUID differs from measured-boot summary')
    timebases = {(r['start']['numer'], r['start']['denom']) for r in selected}
    if metadata:
        timebases.add((metadata['numer'], metadata['denom']))
    if a.workload:
        with open(a.workload) as f:
            lines = f.readlines()
        if not any('configuration' in line and 'numer' in line and 'denom' in line for line in lines):
            p.error('workload has no explicit timebase configuration')
        tb, _, _ = fb.read_workload(lines)
        timebases.add(tuple(tb))
    if len(timebases) != 1:
        p.error('need one consistent timebase from trace metadata, matching recorder or --workload')
    numer, denom = next(iter(timebases))
    if numer <= 0 or denom <= 0:
        p.error('invalid timebase')
    return metadata, numer, denom


def _thread_identities(p, a, boot, metadata, issues):
    identities = load(a.identities) if a.identities else {'threads': []}
    if identities.get('threads') and str(identities.get('boot_uuid', '')).lower() != boot.lower():
        p.error('thread identities boot UUID mismatch')
    for i in identities['threads']:
        if not i.get('evidence') or not i['start_tick'] < i['end_tick']:
            p.error('thread identity needs evidence and nonempty lifetime')
    if not metadata.get('boot_uuid'):
        issues.append('Trace format/text has no verified embedded boot UUID; association is capture provenance only. Do not supply a trace from another capture.')
    if a.flips:
        issues.append('Loose --flips boot association is capture provenance, not embedded UUID; use only dumps from this measured boot.')
    if not identities['threads']:
        issues.append('No explicit main-thread lifetimes: automatic main selections are labeled heuristics, not observed main identity; all candidate waits are retained.')
    return identities


class _Inventory:
    """One measured boot. All sources contribute gaps in absolute uptime seconds."""

    def __init__(self, a, boot, numer, denom, issues, metadata):
        self.args = a
        self.boot = boot
        self.numer = numer
        self.denom = denom
        self.issues = issues
        self.coverage = {'trace_metadata': metadata}
        self.gaps = []
        self.login = None

    def seconds(self, tick):
        return tick * self.numer / self.denom / 1e9

    def recorder_seconds(self, tick):
        return self.seconds(tick) if isinstance(tick, int) else None

    def add(self, kind, lo, hi, source, stage=None, **extra):
        a, login = self.args, self.login
        if hi < lo or hi <= a.start_s or lo >= a.end_s:
            return
        # Keep complete observed intervals and mark clipping; never pretend a
        # capture edge is a runnable event, a flip, or an application launch.
        duration_ms = (hi - lo) * 1000
        if duration_ms <= a.threshold_ms:
            return
        inside = (min(hi, a.end_s) - max(lo, a.start_s)) * 1000
        self.gaps.append(dict(kind=kind, start_s=lo, end_s=hi, duration_ms=duration_ms,
                         overlap_ms=inside, clipped=lo < a.start_s or hi > a.end_s,
                         phase=('before observed console login' if login is not None and hi <= login else
                                'login/desktop' if login is not None and lo >= login else
                                'boot/login (phase boundary unobserved or crossed)'),
                         stage=stage, source=source, **extra))


def _clock_and_login(inv, selected):
    a, coverage, seconds = inv.args, inv.coverage, inv.seconds
    metadata = coverage['trace_metadata']
    # The trace header and recorder each supply contemporaneous wall/mach
    # pairs. Differences expose clock steps; kern.boottime is not such a pair.
    anchors = []
    if metadata:
        anchors.append(dict(wall_s=metadata['wall_s'], tick=metadata['start_tick'], source='trace header'))
    for r in selected:
        anchors.append(dict(wall_s=r['wall0'], tick=r['start']['now'], source='recorder start'))
        anchors.extend(dict(wall_s=f['wall'], tick=f['now'], source='recorder flips')
                       for f in r['flips'] if isinstance(f.get('now'), int))
    for anchor in anchors:
        anchor['wall_minus_mach_s'] = anchor['wall_s'] - seconds(anchor['tick'])
    offsets = [v['wall_minus_mach_s'] for v in anchors]
    coverage['clock_anchors'] = anchors
    coverage['observed_clock_offset_span_s'] = max(offsets) - min(offsets) if offsets else None
    if offsets and max(offsets) - min(offsets) > 0.25:
        inv.issues.append('Clock step/mapping mismatch observed: wall-minus-mach offsets differ by more than 0.25s. Use native monotonic launch times for trace correlation.')
    system = Path(a.system) if a.system else Path(a.summary).parent / 'early' / 'system.txt'
    system_boot = None
    if system.exists():
        m = re.search(r'kern.boottime:.*?sec\s*=\s*(\d+),\s*usec\s*=\s*(\d+)', system.read_text(errors='replace'))
        if m:
            system_boot = tuple(map(int, m.groups()))
        coverage['system_source'] = str(system)

    transitions = [(seconds(t), uid) for r in selected for t, uid in r['logins']]
    coverage['console_transitions'] = [dict(uptime_s=t, uid=uid) for t, uid in sorted(transitions)]
    # System service UIDs, including _windowserver (88), precede the user.
    logins = [t for t, uid in transitions if uid >= 500]
    inv.login = min(logins) if logins else None
    return offsets, system_boot


def _label_main_threads(inv, thread_stats, identities):
    """Group candidates by process lifetime, then apply explicit observations to individual waits."""
    seconds = inv.seconds
    groups = defaultdict(dict)
    for key, st in thread_stats.items():
        groups[key[:2]][key[2:]] = st
    selections = []
    selected_threads = {}
    for group, threads in groups.items():
        ws = {k: st['oncore_ticks'] for k, st in threads.items()
              if st['process'] == 'WindowServer' and st['oncore_ticks'] > 0}
        if not ws and any(st['process'] == 'WindowServer' for st in threads.values()):
            selections.append(dict(pid=group[0], process_lifetime=group[1],
                method='unavailable: no completed WindowServer on-core interval', candidates=list(threads.values())))
            continue
        if ws:
            chosen = fb.most_oncore_thread(ws)
            method = 'most on-core WindowServer thread (frame-budget heuristic)'
        else:
            chosen = min(threads)
            method = 'lowest observed TID (first-thread inference)'
        selected_threads[group] = (chosen, method)
        selections.append(dict(**threads[chosen], method=method, explicit_identity=False,
                               candidates=list(threads.values())))
    for g in inv.gaps:
        if 'tid' not in g:
            continue
        role = 'WindowServer main' if g.get('process') == 'WindowServer' else 'app main'
        explicit = [i for i in identities['threads'] if i['pid'] == g['pid'] and i['role'] == role
                    and seconds(i['start_tick']) <= g['start_s'] and g['end_s'] <= seconds(i['end_tick'])]
        if explicit:
            g['main_thread'] = any(i['tid'] == g['tid'] for i in explicit)
            g['main_selection_method'] = 'explicit identity/lifetime observation'
        else:
            heuristic = selected_threads.get((g['pid'], g['process_lifetime']))
            g['main_thread'] = bool(heuristic and heuristic[0] == (g['tid'], g['thread_lifetime']))
            g['main_selection_method'] = heuristic[1] if heuristic else 'unavailable'
    inv.coverage['main_thread_selection'] = selections
    inv.issues.append('Automatic main selection is a heuristic, not explicit identity: WindowServer uses frame-budget most-on-core time; apps use lowest observed TID (first-thread inference). Selection is per PID/observed lifecycle generation, split at decoded exec/reuse/loss boundaries. Partial captures may miss the actual first/main thread; absent lifecycle records leave reuse unobserved. All candidate waits remain in gaps; explicit lifetime observations override inference.')


def _scheduler(inv, launch_rows, identities):
    """Stream both windows, label completed waits, then record the observed scheduler span."""
    a, seconds, add = inv.args, inv.seconds, inv.add
    issues, coverage = inv.issues, inv.coverage
    app_pids = {int(r['pid']) for r in launch_rows if r.get('pid') is not None}
    waits, owner, oncore = fb.kts.Waits(), {}, fb.kts.OnCore()
    pid_epoch, tid_epoch = defaultdict(int), defaultdict(int)
    exec_ticks = defaultdict(list)
    pid_process, thread_stats = {}, {}

    def lifetime(tid):
        return (owner[tid][1], pid_epoch[owner[tid][1]], tid, tid_epoch[tid])

    def forget_thread(tid):
        waits.pending.pop(tid, None); owner.pop(tid, None); blocked.discard(tid)
        awaiting_identity.pop(tid, None)
        tid_epoch[tid] += 1
        for cpu in [cpu for cpu, (running, _) in oncore.current.items() if running == tid]:
            del oncore.current[cpu]

    first = last = scheduler_first = scheduler_last = None
    scheduler_events = 0
    resets, unresolved, closed_count, events = 0, 0, 0, 0
    window_breaks = 0
    observed = {}
    blocked = set()
    loss = []
    awaiting_identity = {}

    def finish_wait(closed, cpu, own):
        tid, lo, hi, pri = closed
        matches = [i for i in identities['threads'] if i['tid'] == tid and i['pid'] == own[1]
                   and i['start_tick'] <= lo and hi <= i['end_tick']]
        if own[0] == 'WindowServer' or own[1] in app_pids or matches:
            add('WindowServer runnable-to-oncore' if own[0] == 'WindowServer' else 'app runnable-to-oncore',
                seconds(lo), seconds(hi), a.ktrace, '3: Run-queue wait (overlaps)',
                process=own[0], pid=own[1], tid=tid, priority=pri, cpu=cpu,
                process_lifetime=pid_epoch[own[1]], thread_lifetime=tid_epoch[tid],
                identity=matches[0] if matches else None,
                main_thread=any(i['role'] in ('WindowServer main', 'app main') for i in matches))

    def invalidate_state():
        for pid in {v[1] for v in owner.values()}:
            pid_epoch[pid] += 1
        waits.pending.clear(); owner.clear(); blocked.clear(); awaiting_identity.clear(); oncore.current.clear()

    def trace_lines():
        nonlocal resets, window_breaks
        for index, path in enumerate([a.ktrace] + ([a.ktrace_window2] if a.ktrace_window2 else [])):
            if index:
                # The trace was off between the windows: nothing open can be closed across the gap.
                invalidate_state()
                window_breaks += 1
            yield from window_lines(path)

    def window_lines(path):
        nonlocal resets
        for line in fb.ktrace_lines(path, strict=True):
            # Some loss markers are non-event decoder lines. A loss breaks
            # continuity even if timestamp parsing subsequently skips the line.
            if re.search(r'LOST_EVENTS|EVENTS_LOST|TRACE_LOST|lost\s+[1-9]\d*\s+events', line, re.I):
                invalidate_state()
                resets += 1
                loss.append(line.strip()[:240])
            yield line

    for t, name, a1, a2, _a3, _a4, cur, cpu, proc, pid in fb.kts.events(trace_lines()):
        events += 1
        if last is not None and t < last:
            invalidate_state(); resets += 1
        first = t if first is None else min(first, t)
        last = t
        if name in fb.kts.SWITCH or name in ('MACH_MKRUNNABLE', 'MACH_WAIT'):
            scheduler_events += 1
            scheduler_first = t if scheduler_first is None else min(scheduler_first, t)
            scheduler_last = t
        # DATA records carry identifiers; STRING records carry packed names.
        # THREAD_TERMINATE_PID carries a PID, unlike THREAD_TERMINATE's TID.
        if name.endswith(('DATA_NEWTHREAD', 'DATA_THREAD_TERMINATE')):
            forget_thread(int(a1, 16))
        if name.endswith('DATA_EXEC'):
            exec_pid = int(a1, 16)
            if exec_pid in app_pids:
                exec_ticks[exec_pid].append(t)
            for tid in [tid for tid, own in owner.items() if own[1] == exec_pid]:
                forget_thread(tid)
            pid_epoch[exec_pid] += 1
        if pid in pid_process and pid_process[pid] != proc:
            for tid in [tid for tid, own in owner.items() if own[1] == pid]:
                forget_thread(tid)
            pid_epoch[pid] += 1
        pid_process[pid] = proc
        # Confirm incoming process AND lifetime from its next own record,
        # rather than projecting a final TID->PID map backwards over reuse.
        ready = awaiting_identity.pop(cur, None)
        prev = owner.get(cur)
        if prev and prev != (proc, pid):
            forget_thread(cur)
        owner[cur] = (proc, pid)
        key = lifetime(cur)
        if ready:
            interval, switch_cpu, expected_owner, expected_lifetime = ready
            if expected_owner == (proc, pid) and expected_lifetime == key:
                finish_wait(interval, switch_cpu, expected_owner)
            else:
                unresolved += 1
        if proc == 'WindowServer' or pid in app_pids:
            st = thread_stats.setdefault(key, dict(process=proc, pid=pid, tid=cur,
                process_lifetime=key[1], thread_lifetime=key[3],
                first_observed_tick=t, last_observed_tick=t, oncore_ticks=0))
            st['last_observed_tick'] = t
        if proc == 'WindowServer':
            observed[str(cur)] = {'pid': pid, 'last_seen_tick': t}
        # MACH_WAIT marks a blocked outgoing thread. Preemption/quantum/yield
        # switches without a wait retain runnable state (xnu ast.h 0x01/02/10,
        # sched_prim.c thread_invoke MACH_SCHED arg1=self->reason).
        if name == 'MACH_WAIT':
            blocked.add(cur)
            waits.pending.pop(cur, None)
        closed = waits.feed(t, name, a1, a2, cur)
        if closed:
            closed_count += 1
            tid, lo, hi, pri = closed
            own = owner.get(tid)
            if seconds(hi - lo) * 1000 > a.threshold_ms:
                if own:
                    awaiting_identity[tid] = (closed, cpu, own, lifetime(tid))
                else:
                    unresolved += 1
        if name in fb.kts.SWITCH:
            iv = oncore.feed(t, name, a2, cpu)
            if iv and iv[0] == cur and key in thread_stats:
                thread_stats[key]['oncore_ticks'] += iv[3] - iv[2]
            incoming = int(a2, 16)
            if incoming != cur and cur not in blocked and int(a1, 16) & 0x13:
                waits.pending.setdefault(cur, (t, int(_a3, 16)))
            blocked.discard(cur)

    _label_main_threads(inv, thread_stats, identities)
    coverage['scheduler'] = dict(first_s=seconds(first) if first is not None else None,
                                 last_s=seconds(last) if last is not None else None,
                                 events=events, scheduler_events=scheduler_events,
                                 scheduler_first_s=seconds(scheduler_first) if scheduler_first is not None else None,
                                 scheduler_last_s=seconds(scheduler_last) if scheduler_last is not None else None,
                                 resets=resets, trace_window_breaks=window_breaks, loss_markers=loss,
                                 completed_waits=closed_count, unresolved_owner_long_waits=unresolved,
                                 unverified_after_switch=len(awaiting_identity),
                                 unclosed=waits.unclosed + len(waits.pending), windowserver_threads=observed)
    if scheduler_first is None:
        issues.append('No scheduler wake, wait or switch events decoded; check the ktrace typefilter.')
    else:
        if seconds(scheduler_first) > a.start_s:
            issues.append('Scheduler capture starts after requested boundary: earlier waits unmeasured.')
        if seconds(scheduler_last) < a.end_s:
            issues.append('Scheduler capture ends before requested boundary: later waits unmeasured.')
        if window_breaks:
            issues.append('The scheduler trace ran in two windows; waits between the end of window 1 and the start of '
                          'window 2 are unmeasured (trace_window_breaks).')
    issues.append('Only completed runnable intervals are measured; trace-edge/open/lost-state intervals are not zero latency. Preemption is included only when switch reason establishes runnable state; unobserved initial state is not reconstructed.')
    return exec_ticks


def _recorder(inv, selected, samples):
    a, seconds, add = inv.args, inv.seconds, inv.add
    issues, coverage = inv.issues, inv.coverage
    recorder_seconds = inv.recorder_seconds
    coverage['recorder'] = []
    observed_hid = []
    for r in selected:
        readable = [seconds(f['now']) for f in r['flips'] if f.get('state') == 'available'
                    and isinstance(f.get('now'), int)]
        hid_inputs = [
            dict(lo_s=seconds(h['lo']), hi_s=seconds(h['hi']), observed_s=seconds(h['now']),
                 flip_seeded=h.get('flip_seeded') == 1)
            for h in r['hid_inputs']
            if all(type(h.get(k)) is int for k in ('lo', 'hi', 'now'))
            and 0 < h['lo'] <= h['hi'] <= h['now']
        ]
        observed_hid.extend(hid_inputs)
        observe_final = next((v for v in reversed(r['observe_tallies']) if v.get('observe_end')), {})
        coverage['recorder'].append(dict(
            run=r['start'].get('run'), started_s=seconds(r['start']['now']),
            observe_until_s=recorder_seconds(r['start'].get('observe_until')),
            observe_end=bool(observe_final),
            observe_end_s=recorder_seconds(observe_final.get('now')),
            observe_tallies=[dict(t, at_s=seconds(t['now'])) for t in r['observe_tallies']],
            hid_states=[dict(at_s=seconds(h['now']), available=h.get('available') == 1)
                        for h in r['hid'] if type(h.get('now')) is int],
            observed_hid=hid_inputs,
            first_flip_readable_s=min(readable, default=None), last_record_s=recorder_seconds(r['tick1']),
            last_tally=r['tally'], last_tally_s=recorder_seconds(r['tally'].get('now')),
            threshold_ms=r['start'].get('threshold_ms'), poll_ms=r['start'].get('poll_ms'),
            min_inputs=r['start'].get('min_inputs'), input_span_ms=r['start'].get('span_ms')))
        closed = set()
        for g in r['gaps']:
            gid = g.get('id')
            closed.add(gid)
            trig = r['triggers'].get(gid, {})
            if g.get('how') == 'forced' or trig.get('forced') == 1:
                continue
            start, end = g.get('input'), g.get('end')
            if not isinstance(start, int) or not isinstance(end, int):
                continue
            capture = trig.get('capture')
            sample = samples.get(capture)
            readout = fb.classify_sample(*fb.sample_main_path(sample),
                                         waiting=fb.sample_main_waiting(sample)) if sample else None
            stage = ('7: Flip arm (flip commit)' if g.get('end_total_us', 0) > a.threshold_ms * 1000
                     else (readout or {}).get('stage'))
            kind = ('recorder input-to-flip entry' if g.get('how') == 'flip'
                    else 'recorder gap without closing flip')
            add(kind, seconds(start), seconds(end), a.recorder, stage,
                capture=capture, sample=readout, gap=g)
        for gid, trig in r['triggers'].items():
            if gid in closed or trig.get('forced') == 1:
                continue
            start = recorder_seconds(trig.get('input'))
            if start is not None and start < a.end_s and (r['tick1'] is None or seconds(r['tick1']) > a.start_s):
                issues.append('Recorder threshold trigger has no closing gap in the log: ' +
                              str(trig.get('capture') or gid))
    if not selected:
        issues.append('No matching-boot recorder input; input-triggered stalls were not measured.')
    elif all((r['last_record_s'] or 0) < a.end_s for r in coverage['recorder']):
        issues.append('Recorder has no timestamped log readout at the requested end; late input coverage is unverified.')
    return observed_hid


def _flips(inv, dumps, capture_flips, capture_heads):
    a, seconds, add = inv.args, inv.seconds, inv.add
    issues, coverage = inv.issues, inv.coverage
    for f in a.flips:
        dumps.append((str(f), Path(f).read_bytes()))
    if capture_flips:
        dumps.append((str(capture_flips), capture_flips.read_bytes()))
    flip_ranges, seen = [], set()
    with tempfile.TemporaryDirectory(prefix='bigsurf-boot-flips-') as tmp:
        for name, data in dumps:
            f = Path(tmp) / 'flips.bin'
            f.write_bytes(data)
            samples, recorded = fb.read_flip_dump(f)
            flip_ranges.append(dict(source=name, count=len(samples), recorded=recorded,
                                    first_s=seconds(samples[0][0]) if samples else None,
                                    last_s=seconds(samples[-1][0]) if samples else None))
            for prev, cur in zip(samples, samples[1:]):
                if (cur[1] - prev[1]) & 0xffffffff != 1 or cur[0] <= prev[0]:
                    issues.append('Flip sequence discontinuity; interval not measured: ' + name)
                    continue
                key = (prev[0], cur[0])
                if key not in seen:
                    seen.add(key)
                    add('adjacent internal-panel flip commit entries', seconds(prev[0]), seconds(cur[0]), name,
                        sequence_start=prev[1], sequence_end=cur[1],
                        causal_attribution='unassigned; idle/no redraw is possible, not necessarily a stall')
    coverage['flips'] = flip_ranges
    heads = ([dict(slot=i, committed=committed, failed=failed, last_entry_s=inv.recorder_seconds(tick))
              for i, (committed, failed, tick) in enumerate(struct.iter_unpack('<IIQ', capture_heads))]
             if capture_heads else [])
    if a.launch_capture:
        coverage['flip_heads_at_collection'] = heads
    issues.append('Flip coverage is only the listed BSXF ring ranges (internal panel), not all displays or the entire recorder lifetime. Recorder input-gap logs/heads summaries are not a complete flip timeline. No capture-edge gap is invented.')


def _pipe_latches(inv, pipe_usable, observed_hid):
    a, seconds, add = inv.args, inv.seconds, inv.add
    issues, coverage = inv.issues, inv.coverage
    latch_times = []
    if pipe_usable:
        pipe_path = a.launch_capture / 'launch-pipe.log'
        pipe_lines = pipe_path.read_text(errors='replace').splitlines()
        starts, cuts, latches, retained = [], [], set(), 0
        for line in pipe_lines:
            m = re.search(r'BigSurfPipe window start tick=(\d+)', line)
            if m:
                starts.append(int(m[1]))
                continue
            m = re.search(r'BigSurfPipe window end tick=(\d+) events=(\d+) dropped=(\d+)', line)
            if m:
                cuts.append(tuple(map(int, m.groups())))
                continue
            m = re.search(r'BigSurfPipe trace tick=(\d+) surface=\d+ seq=\d+ event=(\d+) rc=(-?\d+)', line)
            if m:
                retained += 1
                if m[2] == '9' and m[3] == '0':
                    latches.add(int(m[1]))
        dropped = sum(c[2] for c in cuts)
        reported = sum(c[1] for c in cuts)
        shared_start = max(starts, default=None)
        shared_end = min((c[0] for c in cuts), default=None)
        complete = (dropped == 0 and len(starts) == len(cuts) > 0 and reported == retained
                    and shared_start < shared_end and not any('BigSurfPipe trace dropped=' in line for line in pipe_lines))
        latch_times = sorted(seconds(t) for t in latches)
        coverage['pipe'] = dict(source=str(pipe_path), latch_samples=len(latch_times), dropped=dropped,
                                reported_events=reported, retained_events=retained, window_starts=len(starts),
                                window_ends=len(cuts), complete_count=complete,
                                intersection_s=[inv.recorder_seconds(t) for t in (shared_start, shared_end)],
                                scope='union of K9 latch ticks from all recorded pipes; individual display identity absent',
                                first_latch_s=latch_times[0] if latch_times else None,
                                last_latch_s=latch_times[-1] if latch_times else None)
        if complete:
            for lo, hi in zip(latch_times, latch_times[1:]):
                if lo < seconds(shared_start) or hi > seconds(shared_end):
                    continue
                inside = [h for h in observed_hid if h['flip_seeded'] and lo <= h['lo_s'] <= h['hi_s'] <= hi]
                add('adjacent BigSurfPipe K9 latches', lo, hi, str(pipe_path), hid_inputs=inside,
                    causal_attribution='unassigned; global latch spacing does not identify an app or a stalled stage')
        else:
            issues.append('Complete physical latch spacing needs exactly retained events and overlapping bounds for every recorded pipe.')
    else:
        issues.append('Physical flip-latch spacing unavailable. BSXF samples and heads are commit entry ticks.')
    return latch_times


def _launches(inv, p, launch_rows, system_boot, offsets, exec_ticks, observed_hid, latch_times):
    """Correlate launch observations with completed waits and global latches on the same boot."""
    a, boot, seconds = inv.args, inv.boot, inv.seconds
    issues, coverage, gaps = inv.issues, inv.coverage, inv.gaps
    metadata = coverage['trace_metadata']
    scheduler = coverage['scheduler']
    launches = []
    context = {}
    if a.launches:
        context_path = Path(a.launch_context) if a.launch_context else Path(a.launches).with_name('launch-context.json')
        if context_path.exists():
            context = load(context_path)
            if str(context.get('boot_uuid', '')).lower() != boot.lower():
                p.error('launch context boot UUID mismatch')
            coverage['launch_context'] = dict(source=str(context_path), **context)
        else:
            issues.append('Launch context missing: app boot identity and host/Surface clock-offset uncertainty unverified.')
        expected_boottime = system_boot or ((context['boottime_sec'], context['boottime_usec']) if context else None)
        for r in launch_rows:
            boottime_conflict = bool(expected_boottime and (r.get('boottime_sec'), r.get('boottime_usec')) != expected_boottime)
            result = dict(r, boottime_conflict=boottime_conflict, metric='launch to first-window visibility; NOT first frame',
                          clock='Surface launch wall; host visibility wall translated with measured Surface/host offset',
                          trace_clock_aligned=False, cold_start='unestablished: no pre-launch absence/process-start observation',
                          uncertainty=dict(poll_interval_s=r.get('poll_interval_s'),
                                           clock_offset_s=context.get('clock_offset_uncertainty_s'),
                                           gui_transport_latency='not bounded by these inputs',
                                           clock_drift_or_step='possible; one host/Surface offset measurement only'))
            lw, fw = r.get('launch_wall'), r.get('first_window_wall')
            owner_launch = r.get('launch_method') == 'observed owner launch'
            timed_row = r
            if owner_launch:
                absent, present = (r.get(k) for k in ('last_absent_query_tick_before', 'first_present_query_tick_after'))
                candidates = [t for t in exec_ticks.get(r.get('pid'), ())
                              if type(absent) is int and type(present) is int and absent <= t <= present
                              and seconds(t) <= (context.get('owner_exec_deadline_s') or 0)]
                if len(candidates) == 1:
                    timed_row = dict(r, launch_mach_s=seconds(candidates[0]))
                    result['metric'] = 'process exec to first-window query upper bound'
            native = launch_mach_interval(timed_row, context, inv.numer, inv.denom) if r.get('window_seen') else None
            if native:
                launch, query_before, query_after = native
                result.update(duration_ms=(query_after-launch)*1000,
                              window_query_s=[query_before, query_after],
                              clock='Surface absolute uptime and WindowServer window query bounds',
                              trace_clock_aligned=True, phase='app launch/login', stage=None,
                              query_upper_bound_over_threshold=(query_after-launch)*1000 > a.threshold_ms,
                              within_requested_interval=a.start_s <= launch <= query_after <= a.end_s,
                              within_scheduler_event_span=scheduler['scheduler_first_s'] is not None and
                                  scheduler['scheduler_first_s'] <= launch <= query_after <= scheduler['scheduler_last_s'],
                              app_main_waits=[g for g in gaps if g.get('pid') == r.get('pid')
                                              and g.get('main_thread') and g['end_s'] > launch
                                              and g['start_s'] < query_after])
                result['uncertainty'] = dict(poll_interval_s=r.get('poll_interval_s'),
                                             window_query_ms=(query_after-query_before)*1000)
                matches = [seconds(t) for t in exec_ticks.get(r.get('pid'), ())
                           if launch <= seconds(t) <= query_after]
                if len(matches) == 1 and (r.get('process_absent_before_open') or owner_launch):
                    result['cold_start'] = 'app absent before launch; matching PID exec observed'
                    result['exec_s'] = matches[0]
                if owner_launch:
                    result['observed_hid_between_absence_query_and_exec'] = [
                        h for h in observed_hid if seconds(absent) <= h['lo_s'] <= h['hi_s'] <= launch
                    ]
                result['observed_hid_between_request_and_query'] = [
                    h for h in observed_hid if launch <= h['lo_s'] <= h['hi_s'] <= query_after
                ]
                result['global_latches_between_request_and_query'] = sum(
                    launch <= t <= query_after for t in latch_times
                )
            elif r.get('window_seen') and lw is not None and fw is not None and fw >= lw:
                result.update(duration_ms=(fw-lw)*1000,
                              observed_over_threshold=(fw-lw)*1000 > a.threshold_ms,
                              phase='app launch/login', stage=None)
                if metadata:
                    offset = metadata['wall_s'] - seconds(metadata['start_tick'])
                    result['conditional_trace_interval_s'] = [lw-offset, fw-offset]
                    result['conditional_alignment_assumption'] = ('wall-minus-mach offset stayed constant since trace header, and host/Surface offset stayed constant since launch context; NOT independently verified')
                    result['observed_clock_mapping_conflict'] = boottime_conflict or bool(offsets and max(offsets)-min(offsets) > 0.25)
                    result['conditional_app_main_waits'] = [g for g in gaps
                        if g.get('pid') == r.get('pid') and g.get('main_thread')
                        and g['end_s'] > lw-offset and g['start_s'] < fw-offset]
                result['within_requested_interval'] = 'unverified without stable wall/mach alignment'
            else:
                result['missing'] = 'first window not observed or invalid wall interval'
            result['first_frame'] = 'unavailable: no app/window-to-frame/latch identity'
            if not native:
                result['alignment_missing'] = 'no validated native monotonic launch/window timestamps'
            if r.get('boot_uuid') and r['boot_uuid'].lower() != boot.lower():
                p.error('launch boot UUID mismatch')
            launches.append(result)
    coverage['launches'] = launches


def _first_launch_checks(inv, capture_flips):
    coverage = inv.coverage
    scheduler = coverage['scheduler']
    heads = coverage['flip_heads_at_collection']
    launches = coverage['launches']
    observed_launches = [r for r in launches if 'exec_s' in r and r.get('within_requested_interval')
                         and r.get('within_scheduler_event_span')]
    pipe = coverage.get('pipe', {})
    coverage['first_launch_checks'] = dict(
        scheduler_covers_user_login_and_launches=(
            inv.login is not None and len(observed_launches) == 3 and scheduler['resets'] == 0
            and scheduler['scheduler_first_s'] <= inv.login <= scheduler['scheduler_last_s']),
        first_launch_bundle_ids=[r.get('bundle') for r in observed_launches],
        recorder_observed_to_window_end=any(
            r['observe_end_s'] is not None and r['observe_end_s'] >= inv.args.end_s for r in coverage['recorder']),
        recorder_input_samples_in_launches=sum(
            len(r.get('observed_hid_between_request_and_query', [])) for r in observed_launches),
        single_pipe_complete=pipe.get('complete_count', False) and pipe['window_starts'] == 1,
        retained_pipe_intersection_complete=pipe.get('complete_count', False),
        recorded_pipe_count_matches_heads=(bool(heads) and pipe.get('complete_count', False)
                                            and pipe['window_starts'] == sum(h['committed'] > 0 for h in heads)),
        internal_panel_dump_collected=capture_flips is not None,
    )


def _write_report(inv, latch_times):
    a, boot = inv.args, inv.boot
    issues, coverage, gaps = inv.issues, inv.coverage, inv.gaps
    launches = coverage['launches']
    scheduler = coverage['scheduler']
    coverage['requested_metrics'] = dict(
        windowserver_main_runnable_to_oncore='automatic most-on-core heuristic, overridden by explicit identities; see main_thread_selection and all candidate gaps',
        app_main_runnable_to_oncore='automatic lowest-observed-TID first-thread inference for launch PIDs; see main_thread_selection and launches',
        physical_flip_latch_spacing=('all recorded pipes combined within their common BigSurfPipe K9 window'
                                     if latch_times else 'unavailable; recorder timestamps are commit entry'),
        app_launch_to_first_window_frame='unavailable; visibility observations are not frame identities',
        app_launch_to_window_visibility='native monotonic query or legacy wall observations; see launches' if launches else 'unavailable')
    if not launches:
        issues.append('No launch visibility observations; app launch/first-window/first-frame intervals unavailable.')
    if any(not r['trace_clock_aligned'] for r in launches):
        issues.append('Legacy wall launch intervals can include clock steps; boottime alone cannot establish mach alignment.')
    report = dict(schema=1, boot_uuid=boot, requested_s=[a.start_s, a.end_s], threshold_ms=a.threshold_ms,
                  clock=dict(name='mach_absolute_time', numer=inv.numer, denom=inv.denom),
                  sources={k: (str(v) if isinstance(v := getattr(a, k), Path) else v) for k in ('summary', 'ktrace', 'ktrace_window2', 'recorder', 'flips', 'workload', 'launches', 'system', 'identities')},
                  launch_capture=str(a.launch_capture) if a.launch_capture else None,
                  login_s=inv.login, gaps=sorted(gaps, key=lambda g: (g['start_s'], g['kind'])),
                  coverage=coverage, limitations=issues,
                  stage_source='tools/frame-budget.py STAGES (#118); no exact causal attribution from spacing alone')
    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2) + '\n')
    print(f'boot {boot}; {len(gaps)} observed gaps >{a.threshold_ms:g} ms; {len(launches)} launch observations')
    print(f'trace {coverage["scheduler"]["first_s"]}..{coverage["scheduler"]["last_s"]} s; '
          f'{scheduler["scheduler_events"]} scheduler events; resets={scheduler["resets"]}; flip dumps={len(coverage["flips"])}')
    for g in report['gaps'][:8]:
        print(f'{g["start_s"]:.6f}..{g["end_s"]:.6f}s {g["duration_ms"]:.1f}ms {g["kind"]}; {g["stage"] or g["phase"]}')
    print(f'Full inventory and coverage limitations: {out}')
    print('Coverage is partial; read limitations before interpreting absence of gaps.')


def main():
    """Validate one boot and clock, collect gaps, then correlate launches and write the inventory."""
    p, a, boot = _parse_args()
    issues = []
    pipe_usable, capture_flips, capture_heads = _launch_capture(p, a, boot, issues)
    runs, dumps, samples = recorder_inputs(a.recorder, boot)
    recorder_runs = [r for r in runs if str(r['boot']).lower() == boot.lower()]
    if runs and not recorder_runs:
        p.error('recorder has no run matching summary boot UUID')
    metadata, numer, denom = _trace_clock(p, a, boot, recorder_runs)
    identities = _thread_identities(p, a, boot, metadata, issues)
    inv = _Inventory(a, boot, numer, denom, issues, metadata)
    offsets, system_boot = _clock_and_login(inv, recorder_runs)

    # Launch PIDs determine which app waits and exec ticks survive the streaming pass.
    launch_rows = [json.loads(line) for line in Path(a.launches).read_text().splitlines() if line.strip()] if a.launches else []
    exec_ticks = _scheduler(inv, launch_rows, identities)
    observed_hid = _recorder(inv, recorder_runs, samples)
    _flips(inv, dumps, capture_flips, capture_heads)
    latch_times = _pipe_latches(inv, pipe_usable, observed_hid)

    _launches(inv, p, launch_rows, system_boot, offsets, exec_ticks, observed_hid, latch_times)
    if a.launch_capture:
        _first_launch_checks(inv, capture_flips)
    _write_report(inv, latch_times)


if __name__ == '__main__':
    main()
