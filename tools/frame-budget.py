#!/usr/bin/env python3
"""Frame latency budget of a #100 trace run (#118): every stage from the input event to the latch, per phase.

  frame-budget.py measure <run dir> [--label L] [--workload F] [--pipe-log F] [--plugin-log F] [--loaded F]
                  [--report F ...] [--ktrace F] [--kit TEXT] [--out DIR]
      Reconstructs the frames of one run and writes <out>/budget-<label>.json and .md (default out: the run dir).
      --slow also writes slow-<label>.json and .md: every frame's start vblank, latch and periods, the missed
      slots (idle vblanks and slow frames), each slow frame's excess per segment over the phase's on-time frames,
      ranked causes, the WindowServer/front-app/--sched-proc threads' run (P/E cores, --e-cores) and run-queue time
      inside the frames from the ktrace, and timelines of representative slow frames.
      --flips F (default <run>/a1mid/flips-end.bin): per-flip samples, row 7's parts as median / p99 / max (#357).
      --video LOG: the video row (#428) from the bsvdec_vt session lines, and a 'video' phase when the play is
      placed on the trace clock by --video-clock (default <run>/pipe-stream.log).
      Every measure lists the stalls of --stall-ms (500) or more (#502), and the felt-lag section: the table of
      `felt-lag` below and the route line from --sched-status.
  frame-budget.py felt-lag <run dir> [--label L] [--workload F] [--pipe-log F] [--sched-status F] [--f3read F]
      Whether the run's animations looked smooth, from the K9 latches: for Stage Manager away and back, Mission
      Control open and the space switch away, the start gap (the longest latch interval in the 250 ms after the
      input) and the frames per second of the animation's first 8 frames, its middle and its last 12 frames, over
      the workload's iterations. The spacing row cannot show this: its median stays one refresh period while
      WindowServer skips slots, and its window also holds the idle time between the animations. Pass: 114 fps or
      more in every segment and a mean start gap of 35 ms or less. Then BigSurfSched's route state from --sched-status
      (default <run>/sched-status-end.txt, `sysctl -n kern.bigsurf_sched.status` after the workload; pass:
      route=installed enable=enforce) and the `onP>=95` verdicts of the run's f3read report (--f3read, default
      <run>/../<label>.f3read.txt, which workload-run.py writes after `measure`), and one line for all of them.
  frame-budget.py idle-window --start DIR --end DIR [--plugin-log LOG]
      #754 post-D4a idle reading, host-only. Each directory contains raw hwp.txt (sysctl -n
      kern.bigsurf_power.hwp_readback), boost.txt (sysctl -n kern.bigsurf_power.status), accel.txt
      (ioreg -lw0 -r -k BigSurfAccelFrameMarks), and hwp.meta/boost.meta/accel.meta. Each metadata
      file has boot_id=<kern.bootsessionuuid> and uptime_s=<integer canonical console_reading uptime>,
      captured immediately before its own raw read. Uses each source's actual endpoint interval; no nominal
      duration fallback. The operator supplies any plugin log from this same boot (Intel mach ticks in ns).
      Prints the reading to stdout; reset/wrapped/inconsistent counters or mismatched boots are rejected.
  frame-budget.py table <label>=<budget.json> ...
      Prints #118's table with one column per path from budgets written by `measure`.
      --everyday STALLS_JSON adds #502's everyday-use stall row.
  frame-budget.py video <log> [--proc NAME] [--clock F] [--plugin-log F]
      The video row of one play from its log alone. --plugin-log: WindowServer's BigSurfTrace lines of the same boot
      (P13 surface reads; mach ticks, ns on the Surface's Intel timebase) add V2 and 'N of M pictures read' from the
      sessions' picture rings (a picture no command buffer read before its surface came back is a dropped frame).
  frame-budget.py vrr <run dir> --range MIN:MAX [--what-if] [--pipe-log F] [--workload F] [--tol-ms T]
                  [--push-lines N --line-us U] [--out F]
      #840 VRR8, a run on a variable-refresh head (#839): per display pipe, every latch interval against
      [1/MAX, 1/MIN] (short: faster than MAX; in range; held: longer than 1/MIN, repeat frames between) and every
      frame on time or late without a fixed grid: on time when it latched within --tol-ms (0.5) of the earliest latch
      VRR allows, max(flip request + push, frame start + 1/MAX), the frame start being the previous latch or the last
      repeat frame the panel began 1/MIN after it. --what-if: on a fixed-grid trace, the latch each frame would have
      got under VRR with the same requests, and the gain (fixed latch - VRR latch) of all frames and of the late
      ones (requested after the slot that followed the previous latch). The push takes --push-lines lines of
      --line-us (default 80 x 4.1667: the panel's guardband at 120 Hz). Prints the summary; --out writes the JSON.
  frame-budget.py stalls <dir> [--stall-ms 500] [--min-inputs 2] [--span-ms 100] [--label L] [--out DIR]
      #502's row from a bigsurf-stall directory (tools/stall-recorder: stall.log, stall.log.1, cap-*/): every input
      that waited the threshold or more for the next flip (internal panel, or any display with heads), outside display wake, display bring-up
      before the panel's first frame and single inputs that need no redraw; each attributed to a row from the closing
      flip's commit time (7) or the capture's WindowServer main-thread sample (the deepest frame holding half its
      samples). A recorder that reads every display's flips (`flips ... source=heads`, #705) closes a gap at a flip on
      any display, so a gap with an external display lit is measured like any other and the gap line names the slot
      that closed it. In a log without heads, a gap with an external display lit counts only when its capture shows
      WindowServer held in one call (no display could update); otherwise it is listed as 'internal panel idle,
      external active: not measurable'.
      Each row is named <run>-<id> (recorder 002: <start>-<id>); its capture is cap-<row>/ (ws.sample, xe-log.txt,
      flips.bin), listed by the row whether it counts or not. Forced gaps (the operator's SIGUSR1 check of the capture
      path) are listed by row apart from the stalls; capture directories no row names are listed. Writes
      stalls-<label>.json and .md.

Inputs, all on the mach_absolute_time clock of one boot (converted to ns with the workload's numer/denom):
  workload.jsonl  BigSurfGUI workload (tools/surface-gui): phase markers, drag input_ticks; the markers of
                  mission_control_open/close, space_switch_away/back and stage_manager_away/back are taken as
                  inputs (the event is posted right after the marker); stage_manager_skipped/_failed give the
                  stage_manager phase's workload note.
  pipe.log        BigSurfAccel `BigSurfPipe trace` (kexts/BigSurfAccel/src/Presentation.cpp tracePipe):
                  K1 performTransaction, K5 write-fence lookup (rc 0 none, 1 signalled, 2 armed), K6 armed fence seen
                  signalled, K7 copy start, K2 copy done, K8 flip request (rc), K9 latch (tick = the vblank of the
                  latch), K10 latched without a measured tick, K3 transaction complete, K4 legacy copySwap.
  plugin.log      BigSurfMTLDriver `BigSurfTrace` (P7 commit, P1 part sealed with a surface, P6 write registered at
                  commit, P8 Vulkan submit attempt, P10 write fence registered after vkQueueSubmit, P5
                  commitAndWaitUntilSubmitted returned, P9 fence wait done, P3/P2/P4 publication, P13 first read of
                  an IOSurface in the command buffer), `BigSurfEncode`
                  (created = command buffer creation tick, cb_wall_ns = creation to commit), `BigSurfGpu` (GPU
                  start/end in GPU ticks with a calibration pair). WindowServer's command ids are below 2^32.
  report dumps    ioreg text or plist with the BigSurfXeDisplay dictionary: flip-<part>-us sums, -max-us, flip-count.
  ktrace          `ktrace dump` of the scheduler subclass (S0x0140): a .ktrace file (decoded here with the system's
                  `ktrace trace -t -R`) or that command's text output. Rows 3, 1 and 2; 1 and 2 follow the wake
                  chain poster (--poster) -> WindowServer -> handler -> WindowServer by MACH_MKRUNNABLE's thread.
                  The device part of input delivery (HID event -> posted event) has no probe: the workload's input
                  is synthetic.
  flips dump      `sysctl -b debug.bigsurfxe_display_flips` after the workload (BigSurfXe slot 0, newest 8192).
  cursor times    `sysctl -b debug.bigsurfxe_cursor_times` after the workload (BigSurfXe slot 0, newest 1024):
                  a pointer move the cursor plane served is an on-time response (#763), not an idle slot.
  sampled surfaces  BigSurfEncode's `samp=` field (#763), when the plugin carries it: per phase, the IOSurfaces each
                  primary composite read, grouped by ID and size with a composite count, the formats and names.
  video log       `log show` text with the `bsvdec_vt: decoder N ...` lines of a QuickTime play; with the trace
                  boot argument each session ends with `picture ring` lines (entry and emit ticks, IOSurface ID of
                  each picture) that V2 and V3 pair with the plugin's P13 reads.

Frames: a frame is one display transaction (kernel seq with K1). The command buffers that fed it are WindowServer's
committed (P7) after the previous transaction's K1 and at or before its own (the trace's first transaction has no
window start: its buffers are counted, not matched); its composite is the last of them that
wrote the transaction's surface (P10, else P1). Its origin is the earliest input not taken by an earlier frame and
older than the frame's first command buffer, else the latest latch at or before that command buffer. Frames that cannot
be matched are counted by reason in the output; nothing is interpolated.
"""
import argparse
import bisect
import collections
import hashlib
import importlib.util
import itertools
import json
import math
import os
import plistlib
import re
import struct
import sys

_spec = importlib.util.spec_from_file_location('ktrace_sched', os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                                            'ktrace_sched.py'))
kts = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(kts)

NS = 1e6  # ns per ms

# The chain, in order; each is an interval of the frame's own records. 'sum' stages tile origin -> latch with the
# unattributed remainder; the others overlap them or follow the latch.
STAGES = [
    # id, label, from -> to, source, in sum
    ('1', 'Input delivery', 'input posted (workload tick) -> the WindowServer thread the poster woke is on core',
     '`ktrace` S0x0140 MACH_MKRUNNABLE waker', False),
    ('2', 'App drawing', 'WindowServer on core with the event -> it wakes the handler (front app; Dock in Mission'
     ' Control and space switch) -> the handler wakes WindowServer (its commit)', '`ktrace` S0x0140 MACH_MKRUNNABLE waker',
     False),
    ('3', 'Run-queue wait (overlaps)', 'MACH_MKRUNNABLE -> MACH_SCHED/STKHANDOFF to the thread, WindowServer + front app,'
     ' summed over the frame', '`ktrace` S0x0140', False),
    ('4a', 'Frame buffers before the composite', 'first command buffer created -> composite created',
     '`BigSurfEncode` created', True),
    ('4b', 'Composite encode, CPU', 'composite created -> commit (P7)', '`BigSurfEncode` created; `BigSurfTrace` 7', True),
    ('4c', 'Commit -> submit', 'P7 -> Vulkan submit attempt (P8, writing part)', '`BigSurfTrace` 7, 8', True),
    ('5a', 'Submit', 'P8 -> write fence registered (P10)', '`BigSurfTrace` 8, 10', True),
    ('5b', 'Scheduled -> transaction', 'P10 -> performTransaction (K1)', '`BigSurfTrace` 10; `BigSurfPipe trace` 1', True),
    ('6', 'Write fence wait', 'K1 -> fence ready (K6 when the lookup armed, else K5)', '`BigSurfPipe trace` 1, 5, 6', True),
    ('6g', 'GPU execution (overlaps 5b-6)', 'GPU start -> GPU end of the composite, union of its parts', '`BigSurfGpu`', False),
    ('7', 'Flip arm', 'fence ready -> flip armed (K8 rc 0)', '`BigSurfPipe trace` 5/6, 8', True),
    ('8', 'Vblank wait', 'K8 -> latch (K9 vblank tick)', '`BigSurfPipe trace` 8, 9', True),
    ('9', 'Completion (after the latch)', 'K9 tick -> transaction complete (K3)', '`BigSurfPipe trace` 9, 3', False),
    ('10', 'Panel', 'scanout -> light', '-', False),
]
SUM_IDS = [s[0] for s in STAGES if s[4]]
PHASES = ['overall', 'drag', 'sweep', 'mission_control', 'space_switch', 'stage_manager']
# phases outside the fixed workload, present only when their window is known: 'video' = a decoder session's first
# picture -> its end line (--video with a log clock), on the mach clock
EXTRA_PHASES = ['video']
INPUT_MARKERS = ('mission_control_open', 'mission_control_close', 'space_switch_away', 'space_switch_back',
                 'stage_manager_away', 'stage_manager_back')
# #866: a workload that skipped or ended its Stage Manager phase says why (SurfaceGUI.swift workloadPhases)
PHASE_NOTES = {'stage_manager_skipped': ('stage_manager', 'skipped'), 'stage_manager_failed': ('stage_manager', 'failed')}
# BigSurfEncode counters the slow-frame report sums over a frame's buffers (NVMTLDevice.m bs_trace_encode)
ENC_FIELDS = ('draws', 'draw_ns', 'passes', 'uploads', 'upload_ns', 'tex_new', 'tex_new_ns', 'tex_new_bytes', 'imports', 'import_ns',
              'blit_up', 'blit_up_bytes', 'cb_wall_ns')
# P = CPUs 0-3, E = CPUs 4-7 on the Surface's hybrid CPU (--e-cores overrides)
E_CORES = frozenset(range(4, 8))
NUM = re.compile(r'(\w+)=(-?[\d.]+(?:e-?\d+)?)')
FLIP_ARM_MARKS = ('end_wait_start', 'end_wait_end', 'gate_enter', 'gate_acquired')
FLIP_ARM_PARTS = (
    ('after_k6', 'K6 trace to callback removal'),
    ('end_wait', 'fence callback removal and release'),
    ('present', 'present and request preparation through gate entry'),
    ('gate_wait', 'framebuffer gate entry to acquisition'),
    ('gated_flip', 'gate acquisition through K8'),
)


# ---------------------------------------------------------------- statistics

def stats(values):
    """median, p99 (nearest rank), max of a list of ms values; None when empty."""
    if not values:
        return None
    v = sorted(values)
    n = len(v)
    med = v[n // 2] if n % 2 else (v[n // 2 - 1] + v[n // 2]) / 2
    p99 = v[max(0, math.ceil(0.99 * n) - 1)]
    return {'n': n, 'median': med, 'p99': p99, 'max': v[-1]}


# ---------------------------------------------------------------- readers (streaming)

def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def workload_notes(lines):
    """{phase: 'skipped: <reason>' | 'failed: <reason>'} from the workload's PHASE_NOTES events (#866)."""
    out = {}
    for line in lines:
        line = line.strip()
        if not line.startswith('{'):
            continue
        try:
            m = json.loads(line)
        except ValueError:
            continue
        if m.get('event') in PHASE_NOTES:
            phase, kind = PHASE_NOTES[m['event']]
            out[phase] = '%s: %s' % (kind, m.get('reason', '?'))
    return out


def read_workload(lines):
    """-> (timebase (numer, denom), markers [(event, tick)], inputs [(tick, kind)])"""
    numer = denom = 1
    markers, inputs = [], []
    for line in lines:
        line = line.strip()
        if not line.startswith('{'):
            continue
        try:
            m = json.loads(line)
        except ValueError:
            continue
        ev = m.get('event')
        if ev == 'configuration':
            numer, denom = int(m.get('numer', 1)), int(m.get('denom', 1))
        if 'mach_absolute_time' in m:
            markers.append((ev, int(m['mach_absolute_time'])))
            if ev in INPUT_MARKERS:
                inputs.append((int(m['mach_absolute_time']), ev))
        if ev == 'drag_observed':
            inputs.extend((int(t), 'drag') for t in m.get('input_ticks', []))
    return (numer, denom), markers, inputs


def read_pipe(lines):
    """BigSurfPipe trace -> {key: {'s': surface, events...}}, dropped count, window (start, end) ticks.

    The dropped count is the larger of the 'trace dropped=' milestones (powers of two) and the sum over the pipes of
    the exact 'dropped=' their 'window end' lines give (#343).

    Each display pipe numbers its own transactions (Presentation.cpp: ++fState->sequence) and the line does not name
    the pipe, so two displays reuse a seq. The key is the seq for its first K1; a later K1 with the same seq is the
    other pipe's transaction and gets seq + n * 2^32. Other events go to the newest transaction of their seq that has
    their surface (surface 0: the newest)."""
    tx = collections.defaultdict(lambda: {'k8': []})
    keys = collections.defaultdict(list)
    dropped = end_dropped = 0
    window = [None, None]
    for line in lines:
        i = line.find('BigSurfPipe ')
        if i < 0:
            continue
        rest = line[i + 12:]
        if rest.startswith('trace dropped='):
            dropped = max(dropped, int(rest.split('=', 1)[1].split()[0]))
            continue
        if rest.startswith('window start tick='):
            window[0] = int(rest[18:].split()[0]); continue
        if rest.startswith('window end tick='):
            window[1] = int(rest[16:].split()[0])
            end_dropped += int(dict(NUM.findall(rest)).get('dropped', 0)); continue
        if not rest.startswith('trace tick='):
            continue
        f = {k: int(v) for k, v in NUM.findall(rest)}
        if not {'tick', 'surface', 'seq', 'event', 'rc'} <= f.keys():
            continue
        seq, s, e, r = f['seq'], f['surface'], f['event'], f['rc']
        ks = keys[seq]
        if not ks:
            ks.append(seq)
        elif e == 1 and 'k1' in tx[ks[-1]]:
            ks.append(seq + (len(ks) << 32))
        key = ks[-1]
        if e != 1 and s:
            key = next((k for k in reversed(ks) if tx[k].get('s') == s), key)
        t = tx[key]
        if e == 1:
            t['k1'] = f['tick']; t['s'] = f['surface']
        elif e == 5:
            t.setdefault('k5', (f['tick'], r))
        elif e == 6:
            t.setdefault('k6', f['tick'])
        elif e == 7:
            t.setdefault('k7', f['tick'])
        elif e == 2:
            t.setdefault('k2', (f['tick'], r))
        elif e == 8:
            t['k8'].append((f['tick'], r))
            if not r and all(mark in f for mark in FLIP_ARM_MARKS):
                t.setdefault('flip_arm_marks', {})[f['tick']] = tuple(f[mark] for mark in FLIP_ARM_MARKS)
        elif e == 9:
            t.setdefault('k9', f['tick'])
        elif e == 10:
            t['undated_latch'] = True
        elif e == 3:
            t.setdefault('k3', f['tick'])
    return dict(tx), max(dropped, end_dropped), tuple(window)


SURFACE_SIZE = re.compile(r'pid (\d+) NVMTL: (?:item 7|#\d+): surface (\d+) (?:(\d+)x(\d+) pitch|plane 0 of \d+ (\d+)x(\d+))')


def read_head(tx, plugin_path, ws_pid, latches_ns, refresh_hz, display_path):
    """The measured head for the report header (#118: runs on different displays are not comparable): the surfaces
    the transactions scanned out (K1) with their sizes from WindowServer's surface import lines in the plugin log, the
    flip period measured from the latches, and the display's mode from a `system_profiler SPDisplaysDataType` text."""
    scan = collections.Counter(t['s'] for t in tx.values() if 'k1' in t)
    sizes = {}
    if plugin_path and ws_pid is not None:
        with open_lines(plugin_path) as f:
            for line in f:
                if 'surface ' not in line or 'NVMTL: ' not in line:
                    continue
                m = SURFACE_SIZE.search(line)
                if m and int(m.group(1)) == ws_pid and int(m.group(2)) in scan:
                    w, h = (m.group(3), m.group(4)) if m.group(3) else (m.group(5), m.group(6))
                    sizes.setdefault(int(m.group(2)), '%sx%s' % (w, h))
    period = vblank_grid(latches_ns, 1e9 / refresh_hz)[0] if len(latches_ns) > 1 else None
    display, dpath = [], None
    if display_path and os.path.exists(display_path):
        dpath = os.path.abspath(display_path)
        name = None
        for line in open(display_path, errors='replace'):
            t = line.strip()
            if t.endswith(':') and not t.startswith(('Displays', 'Graphics')) and line.startswith(' ' * 8):
                name = t[:-1]
            elif t.startswith(('Resolution:', 'UI Looks like:', 'Main Display:', 'Connection Type:')):
                display.append(('%s: ' % name if name else '') + t)
    return {'scanout': [[sid, n, sizes.get(sid)] for sid, n in scan.most_common()],
            'period_ms': period / 1e6 if period else None, 'latches': len(latches_ns), 'refresh_hz_option': refresh_hz,
            'display': display, 'display_path': dpath}


def read_scene(lines):
    """The workload's scene markers (surface-gui, #118): {space: {'windows', 'owners', 'other_layers', 'frontmost'?}},
    and under 'owner' the workload's own application (its configuration marker)."""
    scene = {}
    for line in lines:
        if '"scene"' not in line and '"configuration"' not in line:
            continue
        try:
            m = json.loads(line)
        except ValueError:
            continue
        if m.get('event') == 'scene':
            scene[m.get('space', '?')] = {k: m[k] for k in ('windows', 'owners', 'other_layers', 'frontmost') if k in m}
        elif m.get('event') == 'configuration' and m.get('owner'):
            scene['owner'] = m['owner']
    return scene


def empty_desktop(scene):
    """The #118 comparable scene (surface-gui quit-user-apps before the workload): the home space shows windows of the
    workload's own application only and the space the switch visits shows no application window."""
    owner, home, away = scene.get('owner'), scene.get('home'), scene.get('away')
    if not owner or home is None or away is None:
        return False
    return set(home.get('owners', {})) <= {owner} and not away.get('windows') and not away.get('owners')


def scene_text(scene):
    spaces = {k: v for k, v in scene.items() if k != 'owner'}
    if not spaces:
        return 'Scene: not recorded (surface-gui before the #118 scene markers).'
    parts = []
    for space, s in sorted(spaces.items(), key=lambda kv: kv[0] != 'home'):
        owners = ', '.join('%s %d' % (o, n) for o, n in sorted(s.get('owners', {}).items()))
        parts.append('%s %s windows (%s), %s other' % (space, s.get('windows', '?'), owners or 'none', s.get('other_layers', '?')))
    front = scene.get('home', {}).get('frontmost')
    return 'Scene: %s (%s%s).' % ('empty desktop' if empty_desktop(scene) else 'not comparable',
                                  '; '.join(parts), '; frontmost %s' % front if front else '')


def head_line(h):
    if not h:
        return 'Measured head: not recorded.'
    scan = ', '.join('surface %d %s (%d)' % (sid, size or 'size not in the plugin log', n) for sid, n, size in h['scanout'])
    per = ('%.3f ms (%.2f Hz) median latch interval over %d latches' % (h['period_ms'], 1e3 / h['period_ms'], h['latches'])
           if h['period_ms'] else 'not measured (fewer than 2 latches)')
    disp = '; '.join(h['display']) if h['display'] else 'no display reading (--display: system_profiler SPDisplaysDataType text)'
    return 'Measured head: scanout %s; flip period %s (--refresh-hz %g); display %s.%s' % (
        scan or 'none', per, h['refresh_hz_option'], disp, ' ' + scene_text(h['scene']) if 'scene' in h else '')


def workloads_in_trace(windows, kwin, ns):
    """(inside, total) of the workloads ('overall' windows) that lie within the kernel trace window (#343). A window
    edge the trace did not print (no 'window start' / 'window end' line) does not limit it."""
    lo = ns(kwin[0]) if kwin[0] is not None else float('-inf')
    hi = ns(kwin[1]) if kwin[1] is not None else float('inf')
    overall = [(a, b) for p, a, b in windows if p == 'overall']
    return sum(1 for a, b in overall if lo <= a and b <= hi), len(overall)


def _cmd():
    return {'p8': {}, 'p9': {}, 'p10': {}, 'p1': [], 'p13': [], 'gpu': {}}


def gpu_host_ns(r, tick):
    """GPU tick -> host CLOCK_UPTIME_RAW ns from the record's calibration pair (valid_bits wrap)."""
    bits = int(r['valid_bits'])
    d = int(tick) - int(r['clock_tick'])
    if bits < 64:
        m = 1 << bits
        d %= m
        if d >= m // 2:
            d -= m
    return int(r['clock_ns']) + d * float(r['period_ns'])


def parse_samp(line):
    """#763: a BigSurfEncode record's `samp=` field -> [(IOSurface ID, width, height, fcc4, name)], or [].
    The field is `-` or comma-separated `id@WxH:fcc4:name` entries (trailing `,+more` when the buffer sampled more
    surfaces than the record holds). A name may contain spaces or colons, so the field is bounded by the record's
    following ` pid=` (its only successor) rather than by a token regex."""
    i = line.find(' samp=')
    if i < 0:
        return []
    rest = line[i + 6:].split(' pid=', 1)[0].strip()
    if not rest or rest == '-':
        return []
    out = []
    for part in rest.split(','):
        part = part.strip()
        if not part or part == '+more':
            continue
        try:
            head, fcc, name = part.split(':', 2)
            sid, size = head.split('@', 1)
            w, h = size.split('x', 1)
            out.append((int(sid), int(w), int(h), fcc, name))
        except ValueError:
            continue   # an entry this record's plugin wrote differently: keep the ones that parse
    return out


def sampled_surfaces(frames, cmds, windows):
    """#763: per phase, the IOSurfaces each primary composite sampled, grouped by (ID, width, height): how many
    composites named each surface, the pixel formats and IOSurface names seen. Only records that carry `samp=` count,
    so a run whose plugin predates the field reports nothing."""
    out = {}
    for phase in phase_list(windows):
        wins = [(a, b) for p, a, b in windows if p == phase]
        groups, comps, over = {}, 0, 0
        for f in frames:
            if 'k1' not in f or not any(a <= f['k1'] <= b for a, b in wins):
                continue
            c = cmds.get(f.get('composite'))
            if not c or 'samp' not in c:
                continue
            comps += 1
            if c.get('samp_over'):
                over += 1
            for sid, w, h, fcc, name in c['samp']:
                g = groups.setdefault((sid, w, h), {'composites': 0, 'formats': set(), 'names': set()})
                g['composites'] += 1
                g['formats'].add(fcc)
                if name and name != '-':
                    g['names'].add(name)
        if comps:
            out[phase] = {'composites': comps, 'with_overflow': over,
                          'surfaces': [dict(id=sid, w=w, h=h, composites=v['composites'],
                                            formats=sorted(v['formats']), names=sorted(v['names']))
                                       for (sid, w, h), v in sorted(groups.items())]}
    return out


def read_plugin(lines):
    """WindowServer's records -> {command: {...}} with ticks as recorded (GPU already in host ns), dropped count."""
    cmds = collections.defaultdict(_cmd)
    dropped = 0
    ws_pid = None
    for line in lines:
        if line.startswith('BigSurfTrace '):
            if line.startswith('BigSurfTrace dropped='):
                dropped = int(line.split('=', 1)[1].split()[0]); continue
            f = {k: int(v) for k, v in NUM.findall(line)
                 if k in ('tick', 'surface', 'event', 'rc', 'command', 'part', 'seed')}
            if len(f.keys() - {'seed'}) < 6 or not 0 < f['command'] < 1 << 32:
                continue
            c, e, part = cmds[f['command']], f['event'], f['part']
            if e == 7:
                c.setdefault('p7', f['tick'])
            elif e == 8:
                c['p8'].setdefault(part, f['tick'])
            elif e == 9:
                c['p9'].setdefault(part, (f['tick'], f['rc']))
            elif e == 10:
                c['p10'].setdefault(part, []).append((f['tick'], f['surface'], f['rc']))
            elif e == 1:
                c['p1'].append((f['tick'], f['surface']))
            elif e == 13:
                c['p13'].append((f['tick'], f['surface'], f.get('seed', -1)))
        elif line.startswith('BigSurfEncode '):
            f = dict(NUM.findall(line))
            try:
                command = int(f['command'])
            except (KeyError, ValueError):
                continue
            if not 0 < command < 1 << 32:
                continue
            c = cmds[command]
            c['created'] = int(f['created'])
            c['enc'] = {k: int(float(f[k])) for k in ENC_FIELDS if k in f}
            if ' samp=' in line:
                c['samp'] = parse_samp(line)          # #763: the IOSurfaces this buffer read
                if 'samp_over' in f:
                    c['samp_over'] = int(f['samp_over'])
            if 'cb_wall_ns' in f:
                c['wall_ns'] = int(f['cb_wall_ns'])
            if 'pid' in f:
                ws_pid = int(f['pid'])
            samples = re.search(r'\bsamp=([^\s]+)', line)
            if samples:
                c['sampled_surfaces'] = []
                for sample in samples.group(1).split(','):
                    sid, at, label = sample.partition('@')
                    if at and sid.isdigit():
                        c['sampled_surfaces'].append((int(sid), label))
        elif line.startswith('BigSurfGpu '):
            f = dict(NUM.findall(line))
            try:
                command, part = int(f['command']), int(f['part'])
            except (KeyError, ValueError):
                continue
            if not 0 < command < 1 << 32:
                continue
            if int(f.get('valid', 0)) and {'start', 'end', 'clock_tick', 'clock_ns', 'period_ns', 'valid_bits'} <= f.keys():
                cmds[command]['gpu'][part] = (gpu_host_ns(f, f['start']), gpu_host_ns(f, f['end']))
            else:
                cmds[command]['gpu'].setdefault(part, None)
    return dict(cmds), dropped, ws_pid


def read_report(path):
    """BigSurfXeDisplay flip counters from an ioreg text or plist dump -> {'count': n, 'sum': {part: us}, 'max': {}}"""
    with open(path, 'rb') as f:
        data = f.read()
    d = None
    try:
        p = plistlib.loads(data)
        stack = [p]
        while stack and d is None:
            x = stack.pop()
            if isinstance(x, dict):
                if 'BigSurfXeDisplay' in x and isinstance(x['BigSurfXeDisplay'], dict):
                    d = x['BigSurfXeDisplay']
                else:
                    stack.extend(x.values())
            elif isinstance(x, list):
                stack.extend(x)
    except Exception:
        pass
    if d is None:
        text = data.decode('utf-8', 'replace')
        d = {k: int(v) for k, v in re.findall(r'"(flip-[\w-]+)"=(\d+)', text)}
    out = {'count': d.get('flip-count'), 'failed': d.get('flip-failed'), 'sum': {}, 'max': {}}
    for k, v in d.items():
        m = re.fullmatch(r'flip-([\w-]+?)(-max)?-us', str(k))
        if m and isinstance(v, int):
            out['max' if m.group(2) else 'sum'][m.group(1)] = v
    return out


class Wakes:
    """MACH_MKRUNNABLE records whose event thread (the waker: xnu thread_unblock runs in the context of the thread
    that wakes, e.g. the sender of a mach message) belongs to one of the named processes, each with the time the
    woken thread next went on core on any CPU. rows: [tick, waker process, woken tid, on-core tick or None]."""

    def __init__(self, names):
        self.names, self.rows, self.open = set(names), [], collections.defaultdict(list)

    def feed(self, t, name, a1, a2, proc):
        if name == 'MACH_MKRUNNABLE':
            if proc in self.names:
                tid = int(a1, 16)
                self.open[tid].append(len(self.rows))
                self.rows.append([t, proc, tid, None])
        elif name in kts.SWITCH:
            for i in self.open.pop(int(a2, 16), ()):
                self.rows[i][3] = t


def read_ktrace(lines, wakes=None):
    """`ktrace trace -t` text -> (waits [(tid, runnable_tick, oncore_tick)], tid -> (name, pid), (first, last) tick,
    unclosed). The waits are ktrace_sched.Waits: from MACH_MKRUNNABLE to the switch to the thread; a runnable
    thread seen running without a switch record is counted in unclosed and its wait is not measured. A Wakes
    given is fed every event."""
    w, waits, owner = kts.Waits(), [], {}
    first = last = None
    for t, name, a1, a2, _a3, _a4, cur, _cpu, proc, pid in kts.events(lines):
        if first is None:
            first = t
        last = t
        owner[cur] = (proc, pid)
        if wakes is not None:
            wakes.feed(t, name, a1, a2, proc)
        closed = w.feed(t, name, a1, a2, cur)
        if closed:
            waits.append(closed[:3])
    return waits, owner, (first, last), w.unclosed


def read_sched(lines, names, wakes=None):
    """`ktrace trace -t` text -> (waits [(tid, runnable_tick, oncore_tick, cpu it ran on)], on-core intervals
    {tid: [(start, end, cpu)]} of the threads of the named processes, tid -> (name, pid), (first, last) tick,
    unclosed). The waits are read_ktrace's; an interval is kept when its thread belongs to a named process."""
    w, on, waits, runs, owner = kts.Waits(), kts.OnCore(), [], collections.defaultdict(list), {}
    first = last = None
    for t, name, a1, a2, _a3, _a4, cur, cpu, proc, pid in kts.events(lines):
        if first is None:
            first = t
        last = t
        owner[cur] = (proc, pid)
        if wakes is not None:
            wakes.feed(t, name, a1, a2, proc)
        closed = w.feed(t, name, a1, a2, cur)
        if closed:
            waits.append(closed[:3] + (cpu,))
        iv = on.feed(t, name, a2, cpu)
        if iv and owner.get(iv[0], ('',))[0] in names:
            runs[iv[0]].append((iv[2], iv[3], iv[1]))
    return waits, dict(runs), owner, (first, last), w.unclosed


def read_compiles(lines, pid):
    """BigSurfCompile records of one process -> [(tick at the record, ns, layer, hit)]."""
    out = []
    for line in lines:
        if not line.startswith('BigSurfCompile '):
            continue
        f = dict(re.findall(r'(\w+)=(\S+)', line))
        try:
            if pid is None or int(f['pid']) == pid:
                out.append((int(f['tick']), int(f['ns']), f.get('layer', '?'), int(f.get('hit', 0))))
        except (KeyError, ValueError):
            continue
    return out


def open_lines(path):
    return open(path, 'r', errors='replace')


ktrace_lines = kts.lines


# ---------------------------------------------------------------- reconstruction

def phase_windows(markers, ns):
    """[(phase, start_ns, end_ns)]; overall = workload_start -> workload_end. Mission Control, space switch and
    Stage Manager windows run from the opening marker to 1.2 s after the closing one (its animation)."""
    out = []
    open_at = {}
    pairs = {'drag_end': ('drag_start', 'drag', 0), 'pointer_sweep_end': ('pointer_sweep_start', 'sweep', 0),
             'mission_control_close': ('mission_control_open', 'mission_control', 1200 * NS),
             'space_switch_back': ('space_switch_away', 'space_switch', 1200 * NS),
             'stage_manager_back': ('stage_manager_away', 'stage_manager', 1200 * NS),
             'workload_end': ('workload_start', 'overall', 0)}
    for ev, t in markers:
        if ev in pairs:
            start, phase, tail = pairs[ev]
            if start in open_at:
                out.append((phase, open_at.pop(start), ns(t) + tail))
        else:
            open_at[ev] = ns(t)
    return out


def phases_of(t, windows):
    ph = [p for p, a, b in windows if a <= t <= b]
    return ph


def reconstruct(tx, cmds, inputs, ns, period):
    """-> (frames, counts). Every transaction with K1 yields a frame record; one that cannot be matched carries
    'unmatched' (its reason) and no stages."""
    counts = collections.Counter()
    order = sorted((t['k1'], seq) for seq, t in tx.items() if 'k1' in t)
    counts['transactions'] = len(order)
    counts['transaction records without K1'] = sum(1 for t in tx.values() if 'k1' not in t)
    # commands to transaction windows by commit tick
    commits = []
    for cid, c in cmds.items():
        commit = c.get('p7')
        if commit is None:
            counts['command buffers without a commit record'] += 1
            continue
        commits.append((commit, cid))
    commits.sort()
    latches = sorted(t['k9'] for t in tx.values() if 'k9' in t)
    ins = sorted(inputs)
    frames = []
    ci = 0
    prev_k1 = None
    ii = 0
    for k1, seq in order:
        t = tx[seq]
        fed = []
        while ci < len(commits) and commits[ci][0] <= k1:
            if prev_k1 is not None and commits[ci][0] > prev_k1:
                fed.append(commits[ci][1])
            elif prev_k1 is None:
                counts['command buffers before the first transaction'] += 1
            ci += 1
        prev_k1 = k1
        f = {'seq': seq, 'k1': ns(k1), 'commands': len(fed), 'stages': {}, 'missing': {}}
        frames.append(f)
        if 'k9' in t:
            f['latch'] = ns(t['k9'])
        created = [cmds[x]['created'] for x in fed if 'created' in cmds[x]]
        first_cmd = min(created) if fed and len(created) == len(fed) else None
        # inputs older than the frame's first command buffer belong to it, matched or not, so an unmatched frame
        # never hands its inputs to the next one
        taken = []
        if first_cmd is not None:
            while ii < len(ins) and ins[ii][0] < first_cmd:
                taken.append(ins[ii]); ii += 1
        f['inputs'] = len(taken)
        f['fed'] = fed
        if first_cmd is not None:
            f['first_cmd'] = ns(first_cmd)
        if 'k7' in t:
            f['unmatched'] = 'copy frame (K7): no flip latch to end it'
            continue
        if 'k9' not in t:
            f['unmatched'] = 'latched with no hardware timestamp' if t.get('undated_latch') else 'no latch (K9)'
            continue
        st, miss = f['stages'], f['missing']

        def put(sid, a, b, why):
            if a is None or b is None:
                miss[sid] = why
            elif b < a:
                miss[sid] = 'records out of order'
            else:
                st[sid] = (b - a) / NS

        # kernel side: every transaction with a flip latch
        k5 = t.get('k5')
        ready = None
        if k5 is None:
            why = 'no fence lookup (K5)'
        elif k5[1] == 2:
            ready = t.get('k6'); why = 'lookup armed but no K6'
        elif k5[1] == 1:
            ready = k5[0]; why = ''
        else:
            why = 'no write fence recorded (K5 rc 0)'
        put('6', ns(k1), ns(ready) if ready is not None else None, why)
        k8 = next((a for a, rc in t['k8'] if rc == 0 and (ready is None or a >= ready)), None)
        put('7', ns(ready) if ready is not None else None, ns(k8) if k8 is not None else None,
            why or 'no accepted flip request (K8 rc 0)')
        if '7' in st and k8 in t.get('flip_arm_marks', {}):
            ticks = (ready, *t['flip_arm_marks'][k8], k8)
            if list(ticks) == sorted(ticks):
                f['flip_arm_parts'] = {name: (ns(b) - ns(a)) / NS
                                       for (name, _), a, b in zip(FLIP_ARM_PARTS, ticks, ticks[1:])}
                f['flip_gate_ns'] = [ns(tick) for tick in ticks[3:5]]
        put('8', ns(k8) if k8 is not None else None, ns(t['k9']), 'no accepted flip request (K8 rc 0)')
        put('9', ns(t['k9']), ns(t['k3']) if 'k3' in t else None, 'no completion (K3)')
        # plugin side: the composite, the last fed buffer that wrote the presented surface
        S = t.get('s')
        comp = part = None
        for cid in reversed(fed):
            c = cmds[cid]
            hit = [(p, e) for p, es in c['p10'].items() for e in es if e[1] == S]
            if hit:
                comp, part = cid, hit[0][0]
                break
            if any(s == S for _, s in c['p1']):
                comp = cid
                break
        if comp is None:
            f['no_composite'] = 'no WindowServer command buffer in its window wrote its surface' if fed else \
                'no WindowServer command buffer committed in its window'
            for sid in ('4a', '4b', '4c', '5a', '5b', '6g'):
                miss[sid] = f['no_composite']
            continue
        c = cmds[comp]
        f['composite'] = comp
        p7 = c.get('p7')
        p8 = c['p8'].get(part) if part is not None else (min(c['p8'].values()) if c['p8'] else None)
        p10 = next((e[0] for e in c['p10'].get(part, []) if e[1] == S), None) if part is not None else None
        put('4a', ns(first_cmd) if first_cmd is not None else None, ns(c['created']) if 'created' in c else None,
            'a fed command buffer has no BigSurfEncode record')
        put('4b', ns(c['created']) if 'created' in c else None, ns(p7) if p7 is not None else None,
            'composite has no BigSurfEncode or BigSurfTrace 7')
        # #123 early submit: a part submitted before its buffer's commit (P8 before P7) waited 0 after the commit
        put('4c', ns(p7) if p7 is not None else None,
            ns(max(p8, p7)) if p8 is not None and p7 is not None else (ns(p8) if p8 is not None else None),
            'composite has no BigSurfTrace 7 or 8')
        put('5a', ns(p8) if p8 is not None else None, ns(p10) if p10 is not None else None,
            'no write fence registration (BigSurfTrace 10) for the presented surface')
        put('5b', ns(p10) if p10 is not None else None, ns(k1), 'no BigSurfTrace 10 for the presented surface')
        g = c['gpu'].get(part if part is not None else 0)
        spans = [x for x in c['gpu'].values() if x]
        if spans:   # the union of the command's parts (#123 early submit: a buffer of several parts)
            st['6g'] = union_len(spans, min(a for a, _ in spans), max(b for _, b in spans)) / NS
        else:
            miss['6g'] = 'no BigSurfGpu record' if g is None and (part if part is not None else 0) not in c['gpu'] \
                else 'BigSurfGpu record not valid'
        # origin: the oldest input not yet taken that precedes the frame's first command buffer
        if first_cmd is None:
            f['origin_missing'] = 'first command buffer has no creation tick'
            continue
        if taken:
            f['origin'] = ns(taken[0][0]); f['origin_kind'] = 'input'
        else:
            j = bisect.bisect_right(latches, first_cmd) - 1
            if j < 0:
                f['origin_missing'] = 'no latch before the first command buffer'
                continue
            # WindowServer starts a frame on a vblank; work that begins more than a period after the last latch
            # began on something the trace does not record (WindowServer was idle)
            if first_cmd - latches[j] > period:
                f['origin_missing'] = 'idle before the frame: first command buffer more than one period after the last latch'
                continue
            f['origin'] = ns(latches[j]); f['origin_kind'] = 'latch'
        f['frame'] = (f['latch'] - f['origin']) / NS
        f['unattributed'] = f['frame'] - sum(st[s] for s in SUM_IDS if s in st)
    counts['inputs'] = len(ins)
    counts['inputs not taken by a frame'] = len(ins) - sum(f.get('inputs', 0) for f in frames)
    for f in frames:
        if 'unmatched' in f:
            counts['unmatched: ' + f['unmatched']] += 1
        elif 'no_composite' in f:
            counts['no composite: ' + f['no_composite']] += 1
        elif 'origin_missing' in f:
            counts['no origin: ' + f['origin_missing']] += 1
    return frames, counts


def join_runqueue(frames, waits, owner, pids, ns):
    """Per frame with an origin, the run-queue wait of the given processes' threads overlapping origin -> latch (ms)."""
    sel = sorted((ns(a), ns(b)) for tid, a, b in waits if owner.get(tid, (None, None))[1] in pids)
    starts = [a for a, _ in sel]
    longest = max((b - a for a, b in sel), default=0)
    for f in frames:
        if 'frame' not in f:
            continue
        lo, hi = f['origin'], f['latch']
        j = bisect.bisect_left(starts, lo - longest)
        tot = 0.0
        while j < len(sel) and sel[j][0] < hi:
            a, b = sel[j]
            tot += max(0.0, min(b, hi) - max(a, lo))
            j += 1
        f['stages']['3'] = tot / NS


# the process that handles a phase's input after WindowServer: the title-bar drag and the pointer sweep reach the
# front app (WindowServer moves the window and the cursor itself, so the app may never be woken); the Mission
# Control and space-switch keys go to the Dock, which animates them
HANDLER = {'mission_control': 'Dock', 'space_switch': 'Dock', 'stage_manager': 'WindowManager'}


def join_input(frames, wakes, owner, poster, front, windows, ns):
    """Rows 1 and 2 of each input-started frame from the ktrace wake chain (ms):
    1: the input's post tick (taken just before CGEventPost) -> the first WindowServer thread a poster thread makes
       runnable at or after it is on core;
    2: then -> the first handler thread WindowServer makes runnable -> the first WindowServer thread that handler
       thread makes runnable after it ran (the commit's mach message).
    Every link must fall before the frame's latch, else the row is missing with the link that failed."""
    idx = collections.defaultdict(list)
    for t, wproc, tid, on in wakes.rows:
        idx[(wproc, owner.get(tid, ('?',))[0])].append((ns(t), None if on is None else ns(on)))
    for v in idx.values():
        v.sort(key=lambda x: x[0])
    keys = {k: [t for t, _ in v] for k, v in idx.items()}

    def first(key, lo, hi):
        v = idx.get(key)
        if not v:
            return None
        j = bisect.bisect_left(keys[key], lo)
        return v[j] if j < len(v) and v[j][0] < hi else None

    for f in frames:
        if f.get('origin_kind') != 'input' or 'latch' not in f:
            continue
        st, miss, t0, hi = f['stages'], f['missing'], f['origin'], f['latch']
        w = first((poster, 'WindowServer'), t0, hi)
        if w is None:
            miss['1'] = miss['2'] = '%s woke no WindowServer thread between the input and the latch' % poster
            continue
        if w[1] is None or w[1] >= hi:
            miss['1'] = miss['2'] = 'the woken WindowServer thread was not on core before the latch'
            continue
        st['1'] = (w[1] - t0) / NS
        ph = [p for p in phases_of(t0, windows) if p != 'overall']
        handler = HANDLER.get(ph[0], front) if ph else front
        h = first(('WindowServer', handler), w[1], hi)
        if h is None:
            miss['2'] = 'WindowServer woke no %s thread before the latch (it handled the event itself)' % handler
            continue
        c = first((handler, 'WindowServer'), h[1] if h[1] is not None else h[0], hi)
        if c is None:
            miss['2'] = '%s woke no WindowServer thread before the latch (no commit)' % handler
            continue
        st['2'] = (c[0] - w[1]) / NS


# ---------------------------------------------------------------- per-flip samples (#357)

# struct bsxe_kms_flip_sample (kexts/BigSurfXe/glue/include/bsxe_kms_internal.h): u64 tick, u32 seq, u32 total_us,
# u16 part_us[8] in this order; the four pin parts of the report are summed into 'pin'
FLIP_PARTS = ('wait', 'check', 'enter', 'pin', 'prepare', 'setup', 'swap', 'queue')


def read_flip_dump(path):
    """`sysctl -b debug.bigsurfxe_display_flips` (BSXF v1, bsxe_display_xnu.cpp FlipDump) -> (samples
    [(tick, seq, total_us, (part_us, ...))] oldest first, recorded since the bridge started)."""
    with open(path, 'rb') as f:
        d = f.read()
    if len(d) < 32:
        raise ValueError('flip dump too short: %s' % path)
    magic, ver, hb, sb, count, _r, recorded = struct.unpack_from('<4s5IQ', d)
    if magic != b'BSXF' or ver != 1 or sb < 32 or hb + sb * count > len(d):
        raise ValueError('not a BSXF v1 flip dump: %s' % path)
    out = []
    for i in range(count):
        r = struct.unpack_from('<QII8H', d, hb + i * sb)
        out.append((r[0], r[1], r[2], r[3:]))
    return out, recorded


def read_cursor_times(path):
    """`sysctl -b debug.bigsurfxe_cursor_times` (BSCT v1, bsxe_display_xnu.cpp CursorDump): one u64 tick per
    standalone cursor-only commit, oldest first -> (ticks, recorded since the bridge started)."""
    with open(path, 'rb') as f:
        d = f.read()
    if len(d) < 32:
        raise ValueError('cursor dump too short: %s' % path)
    magic, ver, hb, sb, count, _r, recorded = struct.unpack_from('<4s5IQ', d)
    if magic != b'BSCT' or ver != 1 or sb != 8 or hb + sb * count > len(d):
        raise ValueError('not a BSCT v1 cursor dump: %s' % path)
    return list(struct.unpack_from('<%dQ' % count, d, hb)), recorded


def served_idle_slots(in_t, cursor_t, prev, start_vblank, P, idle):
    """#763: idle slots whose pointer move the cursor plane served, as an on-time response. An idle slot is one
    refresh period between the previous latch and the frame's start vblank; it is served when an input lies in it and
    a cursor-only commit lands within one period after that input (the commit takes effect at the next vblank)."""
    n = 0
    for k in range(idle):
        lo = prev + k * P
        hi = min(lo + P, start_vblank)
        a, b = bisect.bisect_left(in_t, lo), bisect.bisect_left(in_t, hi)
        for t in in_t[a:b]:
            j = bisect.bisect_left(cursor_t, t)
            if j < len(cursor_t) and cursor_t[j] < t + P:
                n += 1
                break
    return n


def flip_phases(samples, recorded, windows, ns):
    """Per phase window: median / p99 / max (ms) of the flip's total (entry -> commit return) and of each part over
    the samples whose entry tick lies in the phase. 'overwritten' marks a ring whose oldest sample is newer than the
    phase's start (the phase lost flips)."""
    out = {}
    lost = recorded - len(samples)
    oldest = ns(samples[0][0]) if samples else None
    for phase in sorted({p for p, _, _ in windows}):
        wins = [(a, b) for p, a, b in windows if p == phase]
        sel = [s for s in samples if any(a <= ns(s[0]) <= b for a, b in wins)]
        r = {'flips': len(sel), 'total': stats([s[2] / 1000 for s in sel]),
             'parts': {k: stats([s[3][i] / 1000 for s in sel]) for i, k in enumerate(FLIP_PARTS)}}
        if lost > 0 and oldest is not None and oldest > min(a for a, _ in wins):
            r['overwritten'] = 'ring kept the newest %d of %d flips; the oldest is %.3f s after the phase start' % (
                len(samples), recorded, (oldest - min(a for a, _ in wins)) / 1e9)
        out[phase] = r
    return out


# ---------------------------------------------------------------- video (#428)

VIDEO_TALLY = re.compile(r'^(?:(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)\S*\s.*?)?bsvdec_vt: decoder (\d+) (\S{4}) '
                         r'(first picture|running|idle|ends) in (.+?) pid (\d+): (\d+) samples, (\d+) pictures, (\d+) dropped, '
                         r'(\d+) errors, (\d+) GPU copies, (\d+) CPU copies, ([\d.]+) ms per sample')
VIDEO_TAKES = re.compile(r'bsvdec_vt: decoder (\d+) takes (\S{4}) (\d+)x(\d+) in .+? pid (\d+)')
VIDEO_RING = re.compile(r'bsvdec_vt: decoder (\d+) pid (\d+) picture ring \d+-\d+ of \d+ base=(\d+):((?: \d+,\d+,\d+)*)')
LOG_TICK = re.compile(r'^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)\S*\s.*\btick=(\d+)')


def wall_ns(s):
    """'YYYY-MM-DD HH:MM:SS.fff' (log show, local time) -> ns on a day-continuous scale (date ignored beyond order)."""
    import datetime
    d = datetime.datetime.strptime(s[:26], '%Y-%m-%d %H:%M:%S.%f')
    return int((d - datetime.datetime(2000, 1, 1)).total_seconds() * 1e9)


def read_video(lines):
    """bsvdec_vt session tallies (bsv_dec_vt.c tally: at the first picture, the 60th, 300th, every 1800th and at
    the session's end) -> sessions [{decoder, codec, process, pid, size, first, last, wall_first, wall_last}],
    one per decoder instance (a 'first picture' line starts a new one). 'ring': the session's `picture ring`
    pictures [(entry tick, emit tick, IOSurface ID)] in emit order (they follow its end line)."""
    sessions, cur, size, last = [], {}, {}, {}
    for line in lines:
        m = VIDEO_RING.search(line)
        if m:
            s = last.get((int(m.group(2)), int(m.group(1))))
            if s is not None:
                base = int(m.group(3))
                for e in m.group(4).split():
                    off, d, sid = (int(x) for x in e.split(','))
                    s['ring'].append((base + off, base + off + d, sid))
            continue
        m = VIDEO_TAKES.search(line)
        if m:
            size[(int(m.group(5)), int(m.group(1)))] = '%sx%s' % (m.group(3), m.group(4))
            continue
        m = VIDEO_TALLY.search(line)
        if not m:
            continue
        g = m.groups()
        key = (int(g[5]), int(g[1]))
        rec = {'samples': int(g[6]), 'pictures': int(g[7]), 'dropped': int(g[8]), 'errors': int(g[9]),
               'gpu_copies': int(g[10]), 'cpu_copies': int(g[11]), 'ms_per_sample': float(g[12]),
               'wall': wall_ns(g[0]) if g[0] else None}
        if g[3] == 'first picture' or key not in cur:
            cur[key] = last[key] = {'decoder': key[1], 'codec': g[2], 'process': g[4], 'pid': key[0],
                                    'size': size.get(key), 'first': rec, 'last': rec, 'ring': []}
            sessions.append(cur[key])
        else:
            cur[key]['last'] = rec
        if g[3] == 'ends':
            cur.pop(key, None)
    return sessions


def video_row(s):
    """One session -> decode figures (ms): mean decodeFrame entry -> emit return over all samples, and over the
    samples after the first (the first carries the session's setup), from the first and last tallies."""
    a, b = s['first'], s['last']
    row = {k: b[k] for k in ('samples', 'pictures', 'dropped', 'errors', 'gpu_copies', 'cpu_copies')}
    row['decode_mean_ms'] = b['ms_per_sample']
    row['first_ms'] = a['ms_per_sample'] if a['samples'] == 1 else None
    n = b['samples'] - a['samples']
    row['decode_steady_ms'] = ((b['ms_per_sample'] * b['samples'] - a['ms_per_sample'] * a['samples']) / n
                               if n > 0 else None)
    return row


def video_summary(log_path, proc, clock_path=None, ns=lambda t: t):
    """The video row of one play: the decode figures of every session of `proc` with more than one sample, and the
    play windows on the mach clock (ns) when a clock log is given ({'windows': [('video', a, b)], ...})."""
    with open_lines(log_path) as f:
        sessions = read_video(f)
    off = None
    if clock_path and os.path.exists(clock_path):
        with open_lines(clock_path) as f:
            off = log_clock(f)
    rows, windows = [], []
    # every session's emits, shown or not: a later session's picture in the same IOSurface ID bounds V2's pairing
    emits = [(p[1], p[2]) for s in sessions for p in s['ring']]
    for s in sessions:
        if proc and s['process'] != proc or s['last']['samples'] < 2:
            continue
        r = dict(video_row(s), decoder=s['decoder'], codec=s['codec'], process=s['process'], pid=s['pid'],
                 size=s['size'], ring=s['ring'])
        if off is not None and s['first']['wall'] is not None and s['last']['wall'] is not None:
            r['window_ns'] = [ns(s['first']['wall'] + off), ns(s['last']['wall'] + off)]
            windows.append(('video', r['window_ns'][0], r['window_ns'][1]))
        rows.append(r)
    note = None if off is not None else 'no log clock (pipe-stream.log): the play is not placed on the trace'
    return {'sessions': rows, 'windows': windows, 'clock_note': note, 'log': os.path.abspath(log_path),
            'process': proc, 'emits': emits}


def pair_pictures(ring, reads, others=()):
    """V2 pairing. ring: pictures [(entry, emit, surface)] in emit order; reads: P13 [(tick, surface, command[,
    seed])]; others: emits [(emit, surface)] of the log's other decoder sessions. All are mach ticks of one boot (the
    ring's base= and P13's tick=), so a wall-clock step does not move them.
    A picture's read is the first read of its IOSurface ID at or after its emit and before that ID next holds other
    contents: the next picture any session put in it, or a read whose IOSurface seed went down (a new IOSurface took
    the ID; seeds count writes from 0 per IOSurface). Without that bound the last pictures of a session paired with
    reads of a later session's reuse of the ID (run Z8: 4.1 and 10.6 s). -> [(picture index, read or None)] for
    pictures with a surface."""
    by_surface = collections.defaultdict(list)
    for r in sorted(tuple(r) + (-1,) * (4 - len(r)) for r in reads):
        by_surface[r[1]].append(r)
    renew = {sid: [b[0] for a, b in zip(rs, rs[1:]) if b[3] >= 0 and a[3] >= 0 and b[3] < a[3]]
             for sid, rs in by_surface.items()}
    emits = collections.defaultdict(list)
    for e, sid in itertools.chain(((p[1], p[2]) for p in ring), others):
        emits[sid].append(e)
    for v in emits.values():
        v.sort()
    out = []
    for i, (_, emit, sid) in enumerate(ring):
        if not sid:
            continue
        bound = None
        es = emits[sid]
        k = bisect.bisect_right(es, emit)
        if k < len(es):
            bound = es[k]
        rn = renew.get(sid, [])
        k = bisect.bisect_right(rn, emit)
        if k < len(rn) and (bound is None or rn[k] < bound):
            bound = rn[k]
        rs = by_surface.get(sid, [])
        j = bisect.bisect_left(rs, (emit,))
        hit = rs[j] if j < len(rs) and (bound is None or rs[j][0] < bound) else None
        out.append((i, hit))
    return out


def video_compositor(video, cmds, frames, ns):
    """Fills V2 (emit -> P13 read) and V3 (that read -> K9 latch of the transaction the reading command buffer
    fed) per session from its picture ring; drops the rings from the summary."""
    reads = [(r[0], r[1], cid) + tuple(r[2:3]) for cid, c in cmds.items() for r in c.get('p13', ())]
    emits = video.get('emits', [])
    latch_of = {cid: f['latch'] for f in frames if 'latch' in f for cid in f.get('fed', ())}
    for s in video['sessions']:
        ring = s.pop('ring', [])
        if not ring:
            s['v2'] = s['v3'] = {'not_measured': 'no picture ring (bigsurf-present-trace=1 not set, or the session '
                                                 'did not end before the log was taken)'}
            continue
        if not reads:
            s['v2'] = s['v3'] = {'not_measured': 'no P13 records in the plugin log'}
            continue
        own = {(p[1], p[2]) for p in ring}
        pairs = pair_pictures(ring, reads, [e for e in emits if e not in own])
        v2, v3 = [], []
        for i, hit in pairs:
            if hit is None:
                continue
            v2.append((ns(hit[0]) - ns(ring[i][1])) / 1e6)
            if hit[2] in latch_of:
                v3.append((latch_of[hit[2]] - ns(hit[0])) / 1e6)
        s['v2'] = stats(v2) or {'not_measured': 'no picture\'s IOSurface was read by WindowServer'}
        s['v3'] = stats(v3) or {'not_measured': 'no reading command buffer fed a latched transaction'}
        s['ring_pictures'] = len(ring)
        s['pictures_read'] = len(v2)
        s['not_read'] = sum(1 for _, hit in pairs if hit is None)   # no read before the ID held other contents
        s['no_surface'] = len(ring) - len(pairs)
        s['reads_latched'] = len(v3)
    for s in video['sessions']:
        s.pop('ring', None)
    video.pop('emits', None)


def read_video_inputs(a, run, ns, inputs):
    clock = a.video_clock or os.path.join(run, 'pipe-stream.log')
    v = video_summary(a.video, a.video_proc, clock, ns)
    inputs['video'] = {'path': os.path.abspath(a.video), 'sha256': sha256(a.video), 'bytes': os.path.getsize(a.video)}
    return v


def log_clock(lines):
    """Log lines carrying both a log timestamp and a mach tick (`BigSurfPipe ... tick=`, pipe-stream.log) ->
    median of tick - wall (ns): wall time + it = mach time, to the log's ms precision. None without pairs."""
    d = []
    for line in lines:
        m = LOG_TICK.match(line)
        if m:
            d.append(int(m.group(2)) - wall_ns(m.group(1)))
    return sorted(d)[len(d) // 2] if d else None


# ---------------------------------------------------------------- stalls (#502)

STALL_MS = 500.0


# rows from the composite's commit to the transaction's completion: the path the stack owns. Before the commit
# (4a, 4b, a vblank-started frame's unattributed part) WindowServer paces itself: a buffer created during an idle
# desktop and committed seconds later is not a stall.
STALL_IDS = ('4c', '5a', '5b', '6', '6g', '7', '8', '9')


def find_stalls(frames, inputs_ns, latches_ns, windows, threshold_ms=STALL_MS):
    """Frames with a row of STALL_IDS at or over the threshold, or an input-started frame at or over it, each
    attributed to its largest row (unattributed included); and latch gaps at or over it with an input posted
    inside (the input waited) that no listed frame covers. Gaps without an input are pauses (nothing to draw) and
    are only counted."""
    out = []
    covered = []
    for f in frames:
        vals = dict(f['stages'])
        if 'unattributed' in f:
            vals['unattributed'] = f['unattributed']
        top = max(vals.items(), key=lambda kv: kv[1], default=None)
        frame = f.get('frame') if f.get('origin_kind') == 'input' else None
        if any(vals.get(s, 0) >= threshold_ms for s in STALL_IDS) or (frame is not None and frame >= threshold_ms):
            out.append({'kind': 'frame', 'seq': f['seq'] & 0xffffffff, 'k1_s': f['k1'] / 1e9,
                        'phases': [p for p in phases_of(f['k1'], windows) if p != 'overall'],
                        'frame_ms': frame, 'stage': top[0] if top else None, 'stage_ms': top[1] if top else None,
                        'stages': {k: round(v, 3) for k, v in sorted(vals.items())}})
            if 'origin' in f and 'latch' in f:
                covered.append((f['origin'], f['latch']))
    lat = sorted(latches_ns)
    ins = sorted(inputs_ns)
    for i in ins:
        j = bisect.bisect_right(lat, i)
        if j < len(lat) and (lat[j] - i) / NS >= threshold_ms and not any(x <= i and lat[j] <= y for x, y in covered):
            out.append({'kind': 'gap', 'from_s': i / 1e9, 'gap_ms': (lat[j] - i) / NS,
                        'phases': [p for p in phases_of(i, windows) if p != 'overall']})
    pauses = sum(1 for a, b in zip(lat, lat[1:]) if (b - a) / NS >= threshold_ms
                 and not (bisect.bisect_right(ins, a) < len(ins) and ins[bisect.bisect_right(ins, a)] < b))
    return {'threshold_ms': threshold_ms, 'stalls': out, 'pauses_without_input': pauses}


# ---------------------------------------------------------------- everyday stalls (#502, tools/stall-recorder)

STALL_LINE = re.compile(r'^BSSTALL v1 t=([\d.]+) (\w+)(.*)$')
LOGIN_S = 120.0       # an input this soon after the console login is in the 'login' phase
STALL_MIN_INPUTS = 2  # an input with no redraw (a key) is one input; a waiting user keeps moving or pressing
STALL_SPAN_MS = 100.0


def _kv(rest):
    out = {}
    for tok in rest.split():
        k, eq, v = tok.partition('=')
        if eq:
            out[k] = int(v) if re.fullmatch(r'-?\d+', v) else float(v) if re.fullmatch(r'-?\d+\.\d+', v) else v
    return out


# ---------------------------------------------------------------- post-D4a idle reading (#754)

IDLE_ORIGINS = ('with_surface', 'without_surface', 'no_surface_resource',
                'no_surface_no_resource_dirty', 'no_surface_no_resource_clean')
IDLE_COUNTS = ('transactions', 'skipped', 'marked', *IDLE_ORIGINS, 'dirty_zero', 'dirty_nonzero',
               'evicted_ids', 'evicted_marks')


def idle_uint(fields, key, bits=64, base=10):
    value = fields[key]
    n = int(str(value), base)
    if n < 0 or n >= 1 << bits:
        raise ValueError(f'{key}: outside unsigned {bits}-bit range')
    return n


def idle_deltas(start, end, keys):
    delta = {k: end[k] - start[k] for k in keys}
    if any(n < 0 for n in delta.values()):
        raise ValueError('counter reset/wrap: ' + ', '.join(k for k, n in delta.items() if n < 0))
    return delta


def idle_accel(text):
    """Registry text -> each property's registry-entry ID, header and bounded rows; reuse _kv."""
    entries, entry = {}, None
    for line in text.splitlines():
        if '+-o ' in line:
            m = re.search(r'\bid (0x[0-9a-fA-F]+)', line)
            entry = m.group(1) if m else None
        m = re.search(r'"BigSurfAccelFrameMarks"\s*=\s*"([^"]*)"', line)
        if not m:
            continue
        if entry is None or entry in entries:
            raise ValueError('Accel property lacks unique registry-entry identity')
        sections = m.group(1).split(';')
        h = _kv(sections[0])
        if h.get('v') != 1 or h.get('clock') != 'mach_absolute_time' or h.get('capacity') != 16:
            raise ValueError('unsupported Accel mark readout')
        if h.get('saturated') != 0:
            raise ValueError('saturated Accel counters: deltas unavailable')
        h.update({k: idle_uint(h, k) for k in IDLE_COUNTS + ('first_tick', 'last_tick')})
        rows = {}
        for section in sections[1:]:
            if not section.strip():
                continue
            row = _kv(section)
            sid = idle_uint(row, 'surface_id', 32)
            if sid in rows:
                raise ValueError('duplicate surface row')
            rows[sid] = {k: idle_uint(row, k) for k in ('marks', 'first_tick', 'last_tick')}
            if rows[sid]['first_tick'] > rows[sid]['last_tick'] or not rows[sid]['marks']:
                raise ValueError('invalid surface observation span')
        if h.get('rows') != len(rows) or len(rows) > 16:
            raise ValueError('incomplete bounded surface table')
        if (h['transactions'] != h['marked'] + h['skipped'] or
                h['marked'] != h['with_surface'] + h['without_surface'] or
                h['without_surface'] != sum(h[k] for k in IDLE_ORIGINS[2:]) or
                h['marked'] != h['dirty_zero'] + h['dirty_nonzero'] or
                h['with_surface'] != h['evicted_marks'] + sum(r['marks'] for r in rows.values())):
            raise ValueError('inconsistent Accel accounting')
        entries[entry] = (h, rows)
    if not entries:
        raise ValueError('no BigSurfAccelFrameMarks observations')
    return entries


def idle_hwp(start, end):
    endpoints = []
    for text in (start, end):
        fields = _kv(text)
        cpus = sorted(int(k[3:-8]) for k in fields if re.fullmatch(r'cpu\d+_written', k))
        if not cpus:
            raise ValueError('HWP unavailable: no CPU observations')
        endpoint = {}
        for cpu in cpus:
            p = f'cpu{cpu}_'
            r = {k: idle_uint(fields, p + k, 64 if k in ('written', 'seen_after') else 32,
                              16 if k in ('written', 'seen_after') else 10)
                 for k in ('written', 'seen_after', 'seen_after_valid', 'seen_after_read_failed',
                           'post_reads', 'epp_mismatches')}
            requested, seen = (r['written'] >> 24) & 255, (r['seen_after'] >> 24) & 255
            available = r['seen_after_valid'] == 1 and r['seen_after_read_failed'] == 0 and r['post_reads'] > 0
            r.update(requested_epp=requested, seen_after_epp=seen if available else None,
                     verdict=('pass' if requested == seen else 'fail') if available else 'unavailable',
                     reason=None if available else 'no valid immediate post-write observation')
            endpoint[cpu] = r
        endpoints.append(endpoint)
    a, b = endpoints
    if a.keys() != b.keys():
        raise ValueError('HWP CPU set changed')
    return {cpu: dict(start=a[cpu], end=b[cpu],
                      delta=idle_deltas(a[cpu], b[cpu], ('post_reads', 'epp_mismatches')))
            for cpu in a}


def idle_reading(start, end, plugins=()):
    """Production arithmetic over raw captures; each source has its own endpoint uptimes."""
    spans, boot = {}, None
    for source in ('hwp', 'boost', 'accel'):
        a, b = start[source + '_meta'], end[source + '_meta']
        if not a.get('boot_id') or a.get('boot_id') != b.get('boot_id'):
            raise ValueError(f'{source}: boot identity missing/changed')
        if boot is not None and boot != a['boot_id']:
            raise ValueError('sources belong to different boots')
        boot = a['boot_id']
        # Canonical console_reading supplies integer uptime seconds. Preserve that resolution.
        lo, hi = idle_uint(a, 'uptime_s'), idle_uint(b, 'uptime_s')
        if hi <= lo:
            raise ValueError(f'{source}: nonpositive uptime interval')
        spans[source] = dict(start_uptime_s=lo, end_uptime_s=hi, seconds=hi - lo,
                             resolution_s=1, clock='canonical console_reading uptime')
    hwp = idle_hwp(start['hwp'], end['hwp'])
    boost = [_kv(x['boost']) for x in (start, end)]
    if boost[0].get('boost') != boost[1].get('boost'):
        raise ValueError('frame boost enable state changed')
    if any(b.get('boost') != 1 for b in boost):
        boost_result = dict(available=False, reason='frame boost disabled or absent')
    else:
        keys = ('marks', 'opens', 'closes', 'ipis', 'handled')
        delta = idle_deltas(*({k: idle_uint(b, k, 32) for k in keys} for b in boost), keys)
        boost_result = dict(available=True, delta=delta, marks_per_s=delta['marks'] / spans['boost']['seconds'])
    a, b = idle_accel(start['accel']), idle_accel(end['accel'])
    if a.keys() != b.keys():
        raise ValueError('Accel registry-entry set changed')
    entries = {}
    for entry, (hb, rb) in b.items():
        ha, ra = a[entry]
        delta = idle_deltas(ha, hb, IDLE_COUNTS)
        if hb['last_tick'] < ha['last_tick'] or (ha['marked'] and hb['first_tick'] != ha['first_tick']):
            raise ValueError('Accel mark epoch changed')
        surfaces = []
        for sid in sorted(ra.keys() | rb.keys()):
            before, after = ra.get(sid), rb.get(sid)
            continuous = before is not None and after is not None and before['first_tick'] == after['first_tick']
            n = None
            if continuous:
                n = idle_deltas(before, after, ('marks', 'last_tick'))['marks']
            # New/lost/replaced rows are observations, never an invented exact window delta.
            names = sorted({label for c in plugins for psid, label in c.get('sampled_surfaces', ())
                            if psid == sid and spans['accel']['start_uptime_s'] * 10**9 <= c.get('created', -1)
                            <= spans['accel']['end_uptime_s'] * 10**9})
            surfaces.append(dict(surface_id=sid, start=before, end=after, delta_marks=n,
                                 coverage='continuous retained row' if continuous else 'unmatched/lost/replaced row',
                                 sampled_names=names))
        known = sum(s['delta_marks'] for s in surfaces if s['delta_marks'] is not None)
        if known > delta['with_surface']:
            raise ValueError('surface deltas exceed with-surface marks')
        entries[entry] = dict(delta=delta, marks_per_s={k: delta[k] / spans['accel']['seconds']
                                                     for k in ('marked', *IDLE_ORIGINS)},
                             surfaces=surfaces, exact_retained_delta_marks=known,
                             unassigned_with_surface_marks=delta['with_surface'] - known)
    return dict(boot_id=boot, spans=spans, hwp=hwp, boost=boost_result, accel=entries)


def idle_markdown(r):
    lines = ['# Post-D4a idle window (#754)', '', f"Boot: {r['boot_id']}.",
             'HWP seen_after is cached immediately after the last successful write, not a persistence sample.']
    for source, s in r['spans'].items():
        lines.append(f"- {source}: uptime {s['start_uptime_s']}–{s['end_uptime_s']} s; "
                     f"duration {s['seconds']} s (canonical console_reading, 1 s resolution; timestamp precedes raw read).")
    lines += ['', '## Requested vs observed EPP']
    for cpu, c in r['hwp'].items():
        for endpoint in ('start', 'end'):
            e = c[endpoint]
            lines.append(f"- CPU {cpu} {endpoint}: requested EPP {e['requested_epp']}, seen_after EPP "
                         f"{e['seen_after_epp']}; {e['verdict']}" + (f" ({e['reason']})" if e['reason'] else '') + '.')
        lines.append(f"  Window: post-read attempts +{c['delta']['post_reads']}, mismatch history "
                     f"+{c['delta']['epp_mismatches']} (cumulative endpoint totals "
                     f"{c['start']['epp_mismatches']} → {c['end']['epp_mismatches']}).")
    lines += ['', '## Separate frame-boost source']
    boost = r['boost']
    lines.append((f"- Power boost marks +{boost['delta']['marks']}: {boost['marks_per_s']:.3f}/s; "
                  f"other counter deltas {boost['delta']}.") if boost['available'] else f"- Unavailable: {boost['reason']}.")
    lines += ['', '## Accel issued callbacks by observed origin']
    for entry, e in r['accel'].items():
        lines.append(f"- Registry entry {entry}: actual invoked link callbacks +{e['delta']['marked']}; "
                     f"transactions +{e['delta']['transactions']}, skipped +{e['delta']['skipped']} (not marks).")
        for k, rate in e['marks_per_s'].items():
            lines.append(f"  - {k}: +{e['delta'][k]}, {rate:.3f}/s.")
        lines.append(f"  Table: evictions +{e['delta']['evicted_ids']}, evicted observations "
                     f"+{e['delta']['evicted_marks']}; exact retained-row window marks "
                     f"{e['exact_retained_delta_marks']}; unassigned with-surface marks {e['unassigned_with_surface_marks']}.")
        for s in e['surfaces']:
            n = s['delta_marks'] if s['delta_marks'] is not None else 'unavailable'
            lines.append(f"  - Plane0 surface ID {s['surface_id']}: delta {n}; {s['coverage']}; "
                         f"observed start/end {s['start']} / {s['end']}; sampled names {s['sampled_names']}.")
    lines += ['', 'without_surface subdivisions are disjoint resource / no-resource-dirty / no-resource-clean, '
              'not cursor classifications. Power boost marks and Accel callbacks are separate sets; no category '
              'attribution is transferred between them. Surface IDs are same-boot observations, not object-lifetime '
              'identities. Optional sampled names are ID/time candidates from an operator-supplied same-boot '
              'plugin log (Intel mach ticks in ns), not producer assignments. No comparative-watts claim.']
    return '\n'.join(lines)


def idle_window_cmd(a):
    snapshots = []
    for directory in (a.start, a.end):
        snapshot = {}
        for source in ('hwp', 'boost', 'accel'):
            with open(os.path.join(directory, source + '.txt')) as f:
                snapshot[source] = f.read()
            with open(os.path.join(directory, source + '.meta')) as f:
                snapshot[source + '_meta'] = _kv(f.read())
        snapshots.append(snapshot)
    plugins = {}
    if a.plugin_log:
        with open_lines(a.plugin_log) as f:
            plugins, _, _ = read_plugin(l[l.find('BigSurfEncode '):] if 'BigSurfEncode ' in l else l for l in f)
    try:
        result = idle_reading(*snapshots, plugins.values())
    except (KeyError, ValueError) as error:
        raise SystemExit(f'idle-window: rejected snapshots: {error}') from None
    print(idle_markdown(result))
    return result


def read_stall_log(lines):
    """bigsurf-stall's stall.log (stall.log.1 first) -> recorder runs [{boot, pid, start, config, logins, opens,
    triggers, gaps, tally, wall0, wall1}] in order. A `start` with rotated=1 continues its run."""
    runs = []
    for line in lines:
        m = STALL_LINE.match(line.strip())
        if not m:
            continue
        wall, kind, kv = float(m.group(1)), m.group(2), _kv(m.group(3))
        if kind == 'start':
            key = (kv.get('boot'), kv.get('pid'))
            if kv.get('rotated') and runs and (runs[-1]['boot'], runs[-1]['pid']) == key:
                continue
            runs.append({'boot': key[0], 'pid': key[1], 'start': kv, 'logins': [], 'opens': {}, 'triggers': {},
                         'gaps': [], 'tally': {}, 'observe_tallies': [], 'flips': [], 'forces': {}, 'hid': [], 'hid_inputs': [],
                         'wall0': wall, 'wall1': wall,
                         'tick1': kv.get('now')})
            continue
        if not runs:
            continue
        r = runs[-1]
        r['wall1'] = wall
        # #720: the newest mach tick of the run (now=, a gap line's end=); the wall clock steps by hours after boot
        tick = kv.get('now', kv.get('end'))
        if isinstance(tick, int) and (r['tick1'] is None or tick > r['tick1']):
            r['tick1'] = tick
        if kind == 'console':
            r['logins'].append((kv.get('now', 0), kv.get('uid', 0)))
        elif kind == 'open':
            r['opens'][kv.get('id')] = kv
        elif kind == 'trigger':
            r['triggers'][kv.get('id')] = kv
        elif kind == 'force':
            r['forces'][kv.get('id')] = kv
        elif kind == 'gap':
            r['gaps'].append(kv)
        elif kind == 'tally':
            r['tally'] = kv
            now, limit = kv.get('now'), r['start'].get('observe_until', 0)
            if type(now) is int and type(limit) is int and (now <= limit or kv.get('observe_end')):
                r['observe_tallies'].append(kv)
        elif kind == 'flips':
            r['flips'].append(dict(kv, wall=wall))
        elif kind == 'hid':
            r['hid'].append(kv)
        elif kind == 'hid_input':
            r['hid_inputs'].append(kv)
    return runs


SAMPLE_NODE = re.compile(r'^(\s*[+!:| ]*?)(\d+) (.+?)  \(in ([^)]+)\)')
SAMPLE_THREAD = re.compile(r'^(\s*)(\d+) Thread_\S+(.*)$')
# the main thread's names: macOS's dispatch label, WindowServer's own thread name
SAMPLE_MAIN = ('com.apple.main-thread', 'ws_main_thread')


def _sample_main_nodes(text):
    """`/usr/bin/sample` text -> (samples, [(column, count, function, module)]) of the main thread's call graph."""
    lines = text.splitlines()
    try:
        i = next(n for n, l in enumerate(lines) if l.startswith('Call graph:')) + 1
    except StopIteration:
        return 0, []
    threads = []
    for n in range(i, len(lines)):
        if not lines[n].strip() or lines[n].startswith('Total number in stack'):
            break
        t = SAMPLE_THREAD.match(lines[n])
        if t:
            threads.append((n, int(t.group(2)), any(k in t.group(3) for k in SAMPLE_MAIN)))
    if not threads:
        return 0, []
    start, total, _ = next((t for t in threads if t[2]), threads[0])
    end = next((t[0] for t in threads if t[0] > start), len(lines))
    nodes = []
    for l in lines[start + 1:end]:
        m = SAMPLE_NODE.match(l)
        if m:
            nodes.append((len(m.group(1)), int(m.group(2)), m.group(3).strip(), m.group(4)))
    return total, nodes


def sample_main_path(text):
    """`/usr/bin/sample` text -> (samples, [(count, function, module)]): the main thread's heaviest path in the call
    graph, root first (the child with the most samples at every level)."""
    total, nodes = _sample_main_nodes(text)
    path, k, depth = [], 0, -1
    while k < len(nodes):
        # the children of the current node: the nodes at the first column deeper than `depth` until one at or above it
        best = None
        j = k
        col = None
        while j < len(nodes) and nodes[j][0] > depth:
            if col is None:
                col = nodes[j][0]
            if nodes[j][0] == col and (best is None or nodes[j][1] > nodes[best][1]):
                best = j
            j += 1
        if best is None:
            break
        path.append(nodes[best][1:])
        depth, k = nodes[best][0], best + 1
    return total, path


def sample_main_waiting(text):
    """The main thread's samples waiting for work in its run loop: leaves in IDLE_LEAF whose nearest caller outside
    libsystem is a run-loop pass (IDLE_LOOP). A wait under any other caller (a semaphore in the plugin, IOKit) is
    not counted: the thread is blocked there, not idle."""
    _, nodes = _sample_main_nodes(text)
    stack, waiting = [], 0
    for k, (col, n, f, m) in enumerate(nodes):
        while stack and stack[-1][0] >= col:
            stack.pop()
        leaf = k + 1 == len(nodes) or nodes[k + 1][0] <= col
        if leaf and f in IDLE_LEAF:
            caller = next((g for _, g, gm in reversed(stack) if not gm.startswith('libsystem_')), None)
            if caller in IDLE_LOOP:
                waiting += n
        stack.append((col, f, m))
    return waiting


IDLE_LEAF = ('mach_msg2_trap', 'mach_msg_trap', '__psynch_cvwait', 'kevent', 'kevent_id', '__select')
IDLE_LOOP = ('CGXRunOneServicesPass', 'CFRunLoopServiceMachPort', 'run_one_server_pass', '__CFRunLoopServiceMachPort')
# a frame holds the main thread when it has this share of the sample's samples: a gap of the 500 ms threshold inside
# the 1 s sample. Run Z7's forced capture named setFragmentTexture from 1 of 701 samples without it.
HOLD_SHARE = 0.5
# WindowServer's own loop and display-update frames: a sample whose deepest holding frame is one of these, with this
# share or more waiting in the run loop, names no call (it drew and went back to wait)
WAIT_SHARE = 0.2
WS_LOOP = IDLE_LOOP + ('server_loop', 'SLXServer', 'post_port_data', 'non_coalesced_timer_handler', 'run_timer_pass',
                       'update_display_callback(void*, double)', 'CGXUpdateDisplay')
PLUGIN_SUBMIT = re.compile(r'commit|submit|present|waitUntil', re.I)
RUST_HASH = re.compile(r'::h[0-9a-f]{16}$')


def _plugin_module(m):
    return 'BigSurfMTL' in m or 'BigSurfMetal' in m or m.startswith('libnvmtl')


def classify_sample(total, path, waiting=None):
    """The row a stalled WindowServer main thread points to, from the frames that hold half its samples or more
    (HOLD_SHARE): the deepest such frame in the Metal plugin (4c-6 in a commit, submit or wait for it, else 4b: the composite
    encode, e.g. a shader translation), in a display pipe call (6g-8); WindowServer still starting (WSInitialize: no
    first frame yet); idle in its run loop (80% or more waiting: the input was not drawn, rows 1-2); not blocked
    (WAIT_SHARE or more waiting and no call below the display update holds half); else waiting or busy in
    WindowServer (4a) at the deepest frame outside libsystem that holds half. `waiting`: run-loop wait samples
    (sample_main_waiting); without it, the heaviest path's leaf when it is a run-loop wait."""
    if not path:
        return {'stage': 'no sample', 'path': []}
    tail = ['%s (%s)' % (f, m) for _, f, m in path[-8:]]
    leaf_n, leaf, _ = path[-1]
    if waiting is None:
        waiting = leaf_n if leaf in IDLE_LEAF and any(f in IDLE_LOOP for _, f, _ in path) else 0
    share = lambda n: round(n / total, 3) if total else 0.0
    base = {'path': tail, 'waiting': share(waiting)}
    held = [(n, f, m) for n, f, m in path if total and n >= HOLD_SHARE * total]
    plug = [(n, f) for n, f, m in held if _plugin_module(m)]
    if plug:
        n, f = plug[-1]
        stage = '4c-6 (Metal plugin)' if any(PLUGIN_SUBMIT.search(g) for _, g in plug) else \
            '4b (Metal plugin, composite encode)'
        return dict(base, stage=stage, frame=RUST_HASH.sub('', f), entry=plug[0][1], share=share(n))
    pipe = [(n, f) for n, f, m in held if m in ('IOPresentment', 'IOAccelerator') or 'DisplayPipe' in f]
    if pipe:
        return dict(base, stage='6g-8 (display pipe)', frame=pipe[-1][1], share=share(pipe[-1][0]))
    own = [(n, f) for n, f, m in held if not m.startswith('libsystem_') and m != 'dyld']
    top = own[-1] if own else (leaf_n, leaf)
    if any(f == 'WSInitialize' for _, f, _ in held):
        return dict(base, stage='WindowServer starting (before its first frame)', frame=top[1], share=share(top[0]))
    if total and waiting >= 0.8 * total:
        return dict(base, stage='WindowServer idle (input not drawn: rows 1-2)', frame=leaf, share=share(waiting))
    if total and waiting >= WAIT_SHARE * total and top[1] in WS_LOOP:
        return dict(base, stage='WindowServer not blocked (no call holds half the samples)', frame=top[1],
                    share=share(top[0]))
    waits = bool(held) and held[-1][1] in IDLE_LEAF
    return dict(base, stage='WindowServer %s (4a)' % ('waiting' if waits else 'busy'), frame=top[1],
                share=share(top[0]))


# an anomaly word as a word, not as a field name or a zero field (run Z7: 'reason=default', 'wedged=0', 'wedged-mode'
# and the boot self-tests' 'test=sched-timeout' read as 10 anomalies), or a failed step (rc < 0)
XE_ANOMALY = re.compile(r'\b(tdr|reset|timed? ?out|timeout|wedged?|hang|fault|error|quarantin\w*)\b(?![=-])|\brc=-\d', re.I)


CAPTURE_FILES = ('ws.sample', 'xe-log.txt', 'flips.bin')
# capture stages where WindowServer's main thread is held in one call (classify_sample) or the flip commit is slow
BLOCKED_STAGES = ('4b', '4c-6', '6g-8', '7 ', 'WindowServer waiting', 'WindowServer busy')


def capture_readout(cap_dir):
    name = os.path.basename(cap_dir)
    out = {'capture': name,
           'files': [name + '/' + f for f in CAPTURE_FILES + ('ws.sample.failed',)
                     if os.path.exists(os.path.join(cap_dir, f))]}
    ws = os.path.join(cap_dir, 'ws.sample')
    if os.path.exists(ws):
        with open(ws, errors='replace') as f:
            text = f.read()
        out['sample'] = classify_sample(*sample_main_path(text), waiting=sample_main_waiting(text))
    fl = os.path.join(cap_dir, 'flips.bin')
    if os.path.exists(fl):
        with open(fl, 'rb') as f:
            head = f.read(32)
        # BSXF v1 header (bsxe_display_xnu.cpp FlipDump): u32 version, header bytes, sample bytes, count; u64 recorded
        if len(head) == 32 and head[:4] == b'BSXF':
            n = struct.unpack_from('<4I', head, 4)[3]
            out['flips'] = {'samples': n, 'recorded': struct.unpack_from('<Q', head, 24)[0]}
    xe = os.path.join(cap_dir, 'xe-log.txt')
    if os.path.exists(xe):
        with open(xe, errors='replace') as f:
            ring = f.read().splitlines()
        bad = [l for l in ring if XE_ANOMALY.search(l) and ' test=' not in l]
        out['xe_log'] = {'lines': len(ring), 'anomalies': len(bad), 'first': bad[:5]}
    return out


def everyday_stalls(log_dir, threshold_ms=STALL_MS, min_inputs=STALL_MIN_INPUTS, span_ms=STALL_SPAN_MS):
    """#502's row from a bigsurf-stall directory: every gap of threshold_ms or more from an input to the next flip on
    the internal panel (on any display in a run with heads, #705), as a stall or with the reason it is not one; each stall attributed from the flip that ended
    it (row 7 when its commit took the threshold) or from its capture (WindowServer main thread, Xe log ring)."""
    lines = []
    for name in ('stall.log.1', 'stall.log'):
        p = os.path.join(log_dir, name)
        if os.path.exists(p):
            with open(p, errors='replace') as f:
                lines += f.readlines()
    runs = read_stall_log(lines)
    logins = collections.defaultdict(list)
    for r in runs:
        logins[r['boot']] += [t for t, uid in r['logins'] if uid]
    stalls, forced, not_counted, excluded, named = [], [], [], collections.Counter(), set()

    def row_capture(r, gid, s):
        # the trace row's name (cap-<row> is its capture directory) and the capture's readout
        trig = r['triggers'].get(gid, {})
        cap = trig.get('capture', '')
        run = r['start'].get('run')
        s['row'] = '%s-%s' % (run, gid) if run is not None else cap[4:] if cap.startswith('cap-') else '?-%s' % gid
        if cap.startswith('cap-') and os.path.isdir(os.path.join(log_dir, cap)):
            named.add(cap)
            s.update(capture_readout(os.path.join(log_dir, cap)))
        elif cap:
            s['capture'] = cap
        return trig

    for r in runs:
        st = r['start']
        tick_ns = lambda t, st=st: t * st.get('numer', 1) / st.get('denom', 1)
        # #705: the run read every display's flips, so a gap closed at a flip on whichever display updated
        heads = any(f.get('source') == 'heads' for f in r['flips'])
        login = min(logins[r['boot']]) if logins[r['boot']] else None
        closed = set()
        for g in r['gaps']:
            gap = g.get('gap_ms', 0.0)
            closed.add(g.get('id'))
            if g.get('how') == 'forced' or r['triggers'].get(g.get('id'), {}).get('forced') == 1:
                # the operator's check of the capture path (SIGUSR1): listed by row, not an everyday stall
                f = {'kind': 'forced', 'boot': r['boot'], 'from_s': tick_ns(g['input']) / 1e9, 'gap_ms': gap,
                     'ended': g.get('ended', g.get('how')), 'inputs': g.get('inputs')}
                row_capture(r, g.get('id'), f)
                forced.append(f)
                excluded['forced'] += 1
                continue
            o = dict(r['opens'].get(g.get('id'), {}), **{k: g[k] for k in ('power', 'displays') if k in g})
            t_in = tick_ns(g['input'])
            span = (tick_ns(g['newest']) - t_in) / NS
            s = {'kind': 'gap', 'from_s': t_in / 1e9, 'gap_ms': gap, 'boot': r['boot'], 'inputs': g.get('inputs'),
                 'end_total_us': g.get('end_total_us'), 'displays': o.get('displays', 1), 'heads': heads}
            if 'slot' in g:
                s['slot'] = g['slot']
            row_capture(r, g.get('id'), s)   # every capture is paired with its row, counted or not
            stage = s.get('sample', {}).get('stage', '')
            if g.get('end_total_us', 0) >= threshold_ms * 1000:
                s['stage'] = '7 (flip commit)'
            elif 'sample' in s:
                s['stage'] = stage
            else:
                s['stage'] = 'not captured'
            # WindowServer's main thread composites every display: held in one call, no display could update
            blocked = s['stage'].startswith(BLOCKED_STAGES)
            why = (('under %.0f ms (captured)' % threshold_ms if gap < threshold_ms else None)
                   or {'reset': 'flip ring restarted', 'exit': 'recorder stopped'}.get(g.get('how'))
                   or ('closing flip not read (ring overwritten, or no dump after a last-flip reading)'
                       if g.get('how') == 'lost' else None)
                   or ('display waking (power %s)' % o['power'] if o.get('power', 4) not in (4, -1) else None)
                   # recorder 002 at boot: the ring was readable but empty (the dump at the capture holds no flip)
                   or ('before the first frame (display bring-up)'
                       if s.get('flips', {}).get('samples') == 0 or stage.startswith('WindowServer starting')
                       else None)
                   or ('input without redraw (%d inputs over %.0f ms)' % (g.get('inputs', 0), span)
                       if g.get('inputs', 0) < min_inputs or span < span_ms else None)
                   # without heads the flips are the internal panel's: with another display lit, input drawn
                   # there flips nothing here, so only a capture that shows WindowServer held tells a stall
                   or ('internal panel idle, external active: not measurable (%d displays)' % o['displays']
                       if o.get('displays', 1) > 1 and not blocked and not heads else None))
            if why:
                excluded[why.split(' (')[0]] += 1
                s['why'] = why
                not_counted.append(s)
                continue
            s['phases'] = [('before login' if login is None or g['input'] < login else
                            'login' if (t_in - tick_ns(login)) / 1e9 < LOGIN_S else 'session')]
            stalls.append(s)
        for gid, t in r['triggers'].items():
            if gid in closed:
                continue
            if t.get('forced') == 1:   # a forced gap still open when the log was read
                f = {'kind': 'forced', 'boot': r['boot'], 'from_s': tick_ns(t.get('input', 0)) / 1e9, 'gap_ms': None,
                     'ended': 'open', 'inputs': t.get('inputs')}
                row_capture(r, gid, f)
                forced.append(f)
            else:   # a captured gap with no gap line: the recorder stopped (shutdown, crash) before it closed
                s = {'kind': 'gap', 'from_s': tick_ns(t.get('input', 0)) / 1e9, 'gap_ms': None, 'boot': r['boot'],
                     'inputs': t.get('inputs'), 'why': 'no gap line (the recorder stopped with it open)'}
                row_capture(r, gid, s)
                excluded['no gap line'] += 1
                not_counted.append(s)
    # every capture directory belongs to a row: one without is a capture no gap line or trigger names
    unnamed = sorted(n for n in (os.listdir(log_dir) if os.path.isdir(log_dir) else [])
                     if n.startswith('cap-') and n not in named and os.path.isdir(os.path.join(log_dir, n)))
    # covered: from the first readable flip dump of a run to its last line (a run without one watched nothing), in
    # mach ticks (#720: the wall clock steps by hours shortly after boot); wall time only for a line without now=
    def covered_s(r, f):
        if isinstance(f.get('now'), int) and r.get('tick1') is not None:
            return (r['tick1'] - f['now']) * r['start'].get('numer', 1) / r['start'].get('denom', 1) / 1e9
        return r['wall1'] - f['wall']
    seen = [(r, next((f for f in r['flips'] if f.get('state') == 'available'), None)) for r in runs]
    hours = sum(covered_s(r, f) for r, f in seen if f is not None) / 3600
    boots = {r['boot'] for r in runs}
    return {'threshold_ms': threshold_ms, 'stalls': stalls, 'forced': forced, 'not_counted': not_counted,
            'captures_without_row': unnamed,
            'pauses_without_input': 0, 'excluded': dict(excluded),
            'coverage': {'hours': round(hours, 2), 'boots': len(boots), 'runs': len(runs),
                         'logins': sum(1 for b in boots if logins[b]),
                         'from_boot_s': [round(r['wall0'] - r['start'].get('boottime', r['wall0']), 1) for r in runs],
                         'runs_without_flips': sum(1 for _, w in seen if w is None),
                         'flip_lost': sum(r['tally'].get('lost', 0) for r in runs),
                         'flip_resets': sum(r['tally'].get('resets', 0) for r in runs)},
            'dir': log_dir}


def everyday_row(st):
    c = st['coverage']
    cell = '%d over %.0f ms in %.1f h, %d boots, %d logins' % (len(st['stalls']), st['threshold_ms'], c['hours'],
                                                              c['boots'], c['logins'])
    return ('| | **Stalls, everyday use** | input -> next flip at or over the threshold (#502) | %s | '
            '`bigsurf-stall` `%s` |' % (cell, st['dir']))


def everyday_markdown(st):
    lines = ['## Everyday stalls of %.0f ms or more (#502)' % st['threshold_ms'], '', everyday_row(st), '']
    for s in st['stalls']:
        extra = ''
        if 'sample' in s:
            extra = '; WindowServer main thread at %s' % s['sample'].get('frame')
        if 'xe_log' in s:
            extra += '; Xe log ring %d lines, %d anomalies' % (s['xe_log']['lines'], s['xe_log']['anomalies'])
        if s.get('displays', 1) > 1:
            extra += ('; %d displays, closed by slot %s' % (s['displays'], s.get('slot', '?')) if s.get('heads')
                      else '; %d displays (WindowServer held: none could update)' % s['displays'])
        lines.append('- row %s, boot %s, uptime %.1f s (%s): %.1f ms, %d inputs, stage %s%s; files %s' % (
            s.get('row', '?'), str(s['boot'])[:8], s['from_s'], ', '.join(s['phases']), s['gap_ms'], s['inputs'] or 0,
            s['stage'], extra, ', '.join(s.get('files', [])) or s.get('capture', 'none')))
    if not st['stalls']:
        lines.append('- none')
    for f in st.get('forced', []):
        extra = ''
        if 'sample' in f:
            extra = '; WindowServer %s at %s' % (f['sample']['stage'], f['sample'].get('frame'))
        if 'xe_log' in f:
            extra += '; Xe log ring %d lines' % f['xe_log']['lines']
        lines.append('- forced row %s, boot %s, uptime %.1f s: %s, ended %s%s; files %s' % (
            f['row'], str(f['boot'])[:8], f['from_s'], 'open' if f['gap_ms'] is None else '%.1f ms' % f['gap_ms'],
            f['ended'], extra, ', '.join(f.get('files', [])) or f.get('capture', 'none')))
    for s in st.get('not_counted', []):
        # the rows a capture or the external display makes worth reading; the others are only counted below
        if not s.get('files') and not s['why'].startswith('internal panel idle'):
            continue
        extra = ''
        if 'sample' in s:
            extra = '; main thread: %s at %s' % (s['sample']['stage'], s['sample'].get('frame'))
        lines.append('- not counted row %s, boot %s, uptime %.1f s: %s, %d inputs: %s%s; files %s' % (
            s.get('row', '?'), str(s['boot'])[:8], s['from_s'],
            'open' if s['gap_ms'] is None else '%.1f ms' % s['gap_ms'], s['inputs'] or 0, s['why'], extra,
            ', '.join(s.get('files', [])) or s.get('capture', 'none')))
    if st.get('captures_without_row'):
        lines.append('- captures without a row: %s' % ', '.join(st['captures_without_row']))
    lines += ['- not counted: %s' % (', '.join('%s %d' % kv for kv in sorted(st['excluded'].items())) or 'nothing'),
              '- recorder runs started at %s s after boot; runs without a readable flip ring %d; flips lost %d, '
              'ring restarts %d' % (', '.join('%.0f' % x for x in st['coverage']['from_boot_s']) or '-',
                                    st['coverage']['runs_without_flips'], st['coverage']['flip_lost'],
                                    st['coverage']['flip_resets']), '']
    return lines


def stalls_cmd(a):
    st = everyday_stalls(a.dir, a.stall_ms, a.min_inputs, a.span_ms)
    out = a.out or a.dir
    label = a.label or os.path.basename(os.path.normpath(a.dir))
    with open(os.path.join(out, 'stalls-%s.json' % label), 'w') as f:
        json.dump(st, f, indent=1)
    md = everyday_markdown(st)
    with open(os.path.join(out, 'stalls-%s.md' % label), 'w') as f:
        f.write('\n'.join(md) + '\n')
    print('\n'.join(md))
    return st


def phase_list(windows):
    """The fixed workload's phases, then 'video' when a play window was given."""
    return PHASES + [p for p in EXTRA_PHASES if any(q == p for q, _, _ in windows)]


def summarize(frames, windows, latches_ns, report_delta, report_note, missing_inputs, flips=None):
    """Per phase: stage stats or a 'not measured' reason, frame, spacing, unattributed; with per-flip samples
    (flip_phases), the phase's flip figures."""
    out = {}
    lat = sorted(latches_ns)
    for phase in phase_list(windows):
        wins = [(a, b) for p, a, b in windows if p == phase]
        fr = [f for f in frames if any(a <= f['k1'] <= b for a, b in wins)]
        res = {'transactions': len(fr), 'unmatched': sum(1 for f in fr if 'unmatched' in f),
               'no_composite': sum(1 for f in fr if 'no_composite' in f),
               'no_origin': sum(1 for f in fr if 'origin_missing' in f), 'rows': {}}
        for sid, label, span, src, insum in STAGES:
            vals = [f['stages'][sid] for f in fr if sid in f['stages']]
            s = stats(vals)
            if s:
                res['rows'][sid] = s
            elif sid in missing_inputs:
                res['rows'][sid] = {'not_measured': missing_inputs[sid]}
            else:
                why = collections.Counter(f['missing'][sid] for f in fr if sid in f['missing'])
                res['rows'][sid] = {'not_measured': why.most_common(1)[0][0] if why else
                                    ('no matched frame in this phase' if fr else 'no transaction in this phase')}
        if report_delta and phase == 'overall':
            res['report'] = report_delta
        elif report_delta:
            res['report_note'] = 'the counters cover the dump interval, not one phase'
        elif report_note:
            res['report_note'] = report_note
        for key, sel in (('frame_input', 'input'), ('frame_latch', 'latch')):
            s = stats([f['frame'] for f in fr if f.get('origin_kind') == sel and 'frame' in f])
            res[key] = s or {'not_measured': 'no frame with this origin'}
        s = stats([f['unattributed'] for f in fr if 'unattributed' in f])
        res['unattributed'] = s or {'not_measured': 'no frame with an origin and a latch'}
        sp = [(b - a) / NS for a, b in zip(lat, lat[1:]) if any(x <= b <= y for x, y in wins)]
        res['spacing'] = stats(sp) or {'not_measured': 'fewer than two latches'}
        if flips is not None and phase in flips:
            res['flips'] = flips[phase]
        out[phase] = res
    return out


def report_delta(reports):
    """Means of the flip parts over the flips between the first and last dump (us); max is since boot."""
    a, b = reports[0], reports[-1]
    n = (b['count'] or 0) - (a['count'] or 0) if len(reports) > 1 else (b['count'] or 0)
    if not n:
        return None
    parts = {}
    for k, v in b['sum'].items():
        s = v - (a['sum'].get(k, 0) if len(reports) > 1 else 0)
        parts[k] = {'mean_us': s / n, 'max_us_since_boot': b['max'].get(k)}
    return {'flips': n, 'parts': parts}


# ---------------------------------------------------------------- slow frames

# Segments of a frame from the vblank it started on to its latch, in order; they tile that span when every record
# is present. 'pre.*' split the time before WindowServer's first command buffer (the budget's unattributed part).
SEGMENTS = [
    ('pre.input', 'start vblank -> the last input before the first buffer (the frame waited for its input)'),
    ('pre.wake', 'then -> WindowServer\'s main thread on core (vblank delivery, wake-up, run-queue)'),
    ('pre.ws', 'then -> first command buffer created (WindowServer before its first plugin call)'),
    ('pre.unobserved', 'input/start-vblank -> first command buffer created (no matching main-thread on-core interval)'),
    ('4a.cb', 'inside the buffers before the composite (created -> commit, union)'),
    ('4a.gap', 'between the buffers before the composite'),
    ('4b', 'composite encode, CPU'), ('4c', 'commit -> submit'), ('5a', 'submit'),
    ('5b', 'composite submitted -> transaction (P10 -> K1)'), ('6', 'write fence wait'), ('7', 'flip arm'),
    ('8', 'vblank wait (arm -> latch)'),
]
SEG_IDS = [s for s, _ in SEGMENTS]
# the segments that can push the arm past the slot's vblank; the vblank wait follows from where the arm lands
CAUSE_IDS = SEG_IDS[:-1]
# no frame started for this many periods or more after a latch: the desktop paused (nothing to draw), not a miss
PAUSE_PERIODS = 6


def median(v):
    return stats(v)['median'] if v else None


def vblank_grid(latches_ns, period0_ns):
    """(period ns measured from the latch intervals, function t -> the vblank at or before t, or None)."""
    lat = sorted(latches_ns)
    per = []
    for a, b in zip(lat, lat[1:]):
        r = round((b - a) / period0_ns)
        if r >= 1:
            per.append((b - a) / r)
    P = median(per) or period0_ns

    def at_or_before(t):
        j = bisect.bisect_right(lat, t) - 1
        if j < 0:
            return None
        return lat[j] + math.floor((t - lat[j]) / P) * P
    return P, at_or_before


class Intervals:
    """Sorted intervals (start, end, tag) with clipped overlap queries."""

    def __init__(self, items):
        self.v = sorted(items)
        self.starts = [x[0] for x in self.v]
        self.longest = max((x[1] - x[0] for x in self.v), default=0)

    def clip(self, lo, hi):
        j = bisect.bisect_left(self.starts, lo - self.longest)
        while j < len(self.v) and self.v[j][0] < hi:
            a, b, tag = self.v[j]
            if b > lo:
                yield max(a, lo), min(b, hi), tag
            j += 1


def union_len(spans, lo, hi):
    tot, end = 0.0, lo
    for a, b in sorted((max(a, lo), min(b, hi)) for a, b in spans):
        if b <= end or b <= a:
            continue
        tot += b - max(a, end)
        end = b
    return tot


def most_oncore_thread(durations):
    """Frame-budget's WindowServer main-thread heuristic, not explicit thread identity.
    durations maps thread identifiers to observed on-core ticks; preserve Counter's tie order.
    """
    ranked = collections.Counter(durations).most_common(1)
    return ranked[0][0] if ranked else None


def slow_frames(frames, tx, cmds, inputs, latches_ns, windows, ns, period0_ns, sched=None, compiles=(), e_cores=E_CORES,
                cursor=()):
    """Per-frame slot accounting and the causes of the missed slots, per phase.

    A frame starts on the vblank at or before its first command buffer (start vblank) and its slot is the first
    vblank after max(start vblank, previous latch); it took `periods` periods to that point and `slow` = periods - 1
    of them are slots it missed. `idle` slots passed between the previous latch and the start vblank with no frame
    started. Each slow frame's segments are compared with the median of the phase's on-time frames (periods 1); the
    segment with the largest excess (vblank wait excluded) is its cause and carries its slow slots.
    sched: (waits [(tid, a, b, cpu)], runs {tid: [(a, b, cpu)]}, owner {tid: (name, pid)}) in ticks, or None."""
    P, vb = vblank_grid(latches_ns, period0_ns)
    lat = sorted(latches_ns)
    ins = sorted((ns(t), kind) for t, kind in inputs)
    in_t = [t for t, _ in ins]
    comp = sorted((ns(t), n / NS, layer, hit) for t, n, layer, hit in compiles)
    comp_t = [c[0] for c in comp]
    cursor_t = sorted(ns(t) for t in cursor)
    runs = waits = owner = None
    main_tid = None
    if sched:
        w, r, owner, names = sched
        waits = Intervals((ns(a), ns(b), (tid, cpu)) for tid, a, b, cpu in w if owner.get(tid, ('',))[0] in names)
        runs = Intervals((ns(a), ns(b), (tid, cpu)) for tid, iv in r.items() for a, b, cpu in iv)
        ws_run = collections.Counter()
        for tid, iv in r.items():
            if owner.get(tid, ('',))[0] == 'WindowServer':
                ws_run[tid] = sum(b - a for a, b, _ in iv)
        main_tid = most_oncore_thread(ws_run)
        main_runs = Intervals((ns(a), ns(b), cpu) for a, b, cpu in r.get(main_tid, []))
    out = []
    for f in frames:
        if 'latch' not in f or 'first_cmd' not in f or 'composite' not in f:
            continue
        L, C0 = f['latch'], f['first_cmd']
        Vs = vb(C0)
        j = bisect.bisect_left(lat, L)
        prev = lat[j - 1] if j > 0 else None
        if Vs is None or prev is None:
            continue
        base = max(Vs, prev)
        periods = max(1, round((L - base) / P))
        idle = max(0, round((base - prev) / P))
        r = {'seq': f['seq'], 'k1': f['k1'], 'start_vblank': Vs, 'prev_latch': prev, 'latch': L, 'first_cmd': C0,
             'origin_kind': f.get('origin_kind', 'vblank'), 'periods': periods, 'slow': periods - 1,
             'idle': idle if idle < PAUSE_PERIODS else 0, 'pause': idle if idle >= PAUSE_PERIODS else 0,
             'overlaps_previous': Vs < prev, 'commands': f['commands'], 'composite': f['composite'],
             'fed_ids': list(f['fed'])}
        seg = {}
        k = bisect.bisect_right(in_t, C0) - 1
        last_in = in_t[k] if k >= 0 and in_t[k] > Vs else None
        r['input_pending'] = bisect.bisect_right(in_t, Vs) > bisect.bisect_right(in_t, prev)
        r['idle_served'] = served_idle_slots(in_t, cursor_t, prev, Vs, P, r['idle']) if r['input_pending'] else 0
        s0 = last_in if last_in is not None else Vs
        seg['pre.input'] = (s0 - Vs) / NS
        if runs is not None and main_tid is not None:
            on = [a for a, b, _ in main_runs.clip(s0, C0)]
            if on:
                wake = min(on)
                seg['pre.wake'] = (wake - s0) / NS
                seg['pre.ws'] = (C0 - wake) / NS
            else:
                seg['pre.unobserved'] = (C0 - s0) / NS
        else:
            seg['pre.ws'] = (C0 - s0) / NS
        st = f['stages']
        c = cmds[f['composite']]
        if '4a' in st and 'created' in c:
            ct = ns(c['created'])
            spans = [(ns(cmds[x]['created']), ns(cmds[x]['p7'])) for x in f['fed']
                     if x != f['composite'] and 'created' in cmds[x] and 'p7' in cmds[x]]
            inside = union_len(spans, C0, ct) / NS
            seg['4a.cb'], seg['4a.gap'] = inside, st['4a'] - inside
        for sid in ('4b', '4c', '5a', '5b', '6', '7', '8'):
            if sid in st:
                seg[sid] = st[sid]
        if 'flip_arm_parts' in f:
            r['flip_arm_parts'] = f['flip_arm_parts']
            r['flip_gate_ns'] = f['flip_gate_ns']
        r['segments'] = seg
        r['covered'] = (L - Vs) / NS - sum(seg.values())
        if '6g' in st:
            r['gpu'] = st['6g']
        # GPU work of all the frame's buffers (union) and when the composite's GPU work began and its fence came
        gspans = [g for x in f['fed'] for g in cmds[x]['gpu'].values() if g]
        if gspans:
            r['gpu_fed'] = union_len(gspans, Vs, L) / NS
        g = c['gpu'].get(0)
        t = tx[f['seq']]
        k5 = t.get('k5')
        ready = (t.get('k6') if k5[1] == 2 else k5[0] if k5[1] == 1 else None) if k5 else None
        if g and c['p8']:
            r['gpu_queued'] = (g[0] - ns(min(c['p8'].values()))) / NS
        if g and ready is not None:
            r['fence_after_gpu_end'] = (ns(ready) - g[1]) / NS
            r['gpu_end_after_k1'] = (g[1] - f['k1']) / NS
        enc = collections.Counter()
        for x in f['fed']:
            enc.update(cmds[x].get('enc', {}))
        r['encode'] = dict(enc)
        a, b = bisect.bisect_left(comp_t, Vs), bisect.bisect_right(comp_t, f['k1'])
        cl = collections.Counter()
        for _, ms, layer, hit in comp[a:b]:
            cl['%s %s' % (layer, 'hit' if hit > 0 else 'miss' if hit == 0 else 'n/a')] += ms
        r['compile_ms'] = dict(cl)
        if runs is not None:
            th = collections.defaultdict(lambda: {'wait': 0.0, 'run_p': 0.0, 'run_e': 0.0, 'wait_e': 0.0})
            for a, b, (tid, cpu) in runs.clip(Vs, L):
                th[tid]['run_e' if cpu in e_cores else 'run_p'] += (b - a) / NS
            for a, b, (tid, cpu) in waits.clip(Vs, L):
                th[tid]['wait'] += (b - a) / NS
                if cpu in e_cores:
                    th[tid]['wait_e'] += (b - a) / NS
            r['threads'] = {'%x' % tid: dict(v, process=owner.get(tid, ('?',))[0]) for tid, v in th.items()}
        out.append(r)
    phases = {}
    for phase in PHASES:
        wins = [(a, b) for p, a, b in windows if p == phase]
        fr = [r for r in out if any(a <= r['k1'] <= b for a, b in wins)]
        for r in fr:
            r.setdefault('phases', []).append(phase)
        phases[phase] = summarize_slow(fr, phase, P, main_tid, e_cores)
    ontime_all = [r for r in out if r['periods'] == 1]
    return {'period_ms': P / NS, 'main_ws_thread': '%x' % main_tid if main_tid is not None else None,
            'frames': out, 'phases': phases, 'ontime_reference_frames': len(ontime_all)}


def summarize_slow(fr, phase, P, main_tid, e_cores):
    ontime = [r for r in fr if r['periods'] == 1]
    slow = [r for r in fr if r['periods'] > 1]
    ref = {s: median([r['segments'][s] for r in ontime if s in r['segments']]) for s in SEG_IDS}
    res = {'frames': len(fr), 'on_time': len(ontime), 'slow': len(slow),
           'periods': dict(sorted(collections.Counter(r['periods'] for r in fr).items())),
           'idle_slots': sum(r['idle'] for r in fr), 'slow_slots': sum(r['slow'] for r in fr),
           'idle_slots_input_pending': sum(r['idle'] for r in fr if r['input_pending']),
           'idle_slots_cursor_served': sum(r.get('idle_served', 0) for r in fr),
           'pauses': sum(1 for r in fr if r['pause']), 'overlaps_previous': {
               'on_time': sum(1 for r in ontime if r['overlaps_previous']),
               'slow': sum(1 for r in slow if r['overlaps_previous'])},
           'reference': ref, 'origins': dict(collections.Counter(r['origin_kind'] for r in fr))}
    # #763: a slot the cursor plane served is an on-time response, not a missed slot; the frame-only figure stays.
    res['missed_slots'] = res['idle_slots'] - res['idle_slots_cursor_served'] + res['slow_slots']
    res['on_time_with_cursor'] = res['on_time'] + res['idle_slots_cursor_served']
    res['responses'] = res['frames'] + res['idle_slots_cursor_served']
    causes = {s: {'excess_ms': 0.0, 'frames': 0, 'slots': 0, 'excess': []} for s in CAUSE_IDS}
    causes['unmeasured'] = {'excess_ms': 0.0, 'frames': 0, 'slots': 0, 'excess': []}
    for r in slow:
        ex = {}
        for s in CAUSE_IDS:
            if s in r['segments'] and ref[s] is not None:
                ex[s] = r['segments'][s] - ref[s]
                if ex[s] > 0:
                    causes[s]['excess_ms'] += ex[s]
        if r['covered'] > 0.05:
            ex['unmeasured'] = r['covered']
            causes['unmeasured']['excess_ms'] += r['covered']
        top = max(ex, key=ex.get) if ex else 'unmeasured'
        r.setdefault('cause', {})[phase] = {'cause': top, 'excess': ex}
        causes[top]['frames'] += 1
        causes[top]['slots'] += r['slow']
        causes[top]['excess'].append(ex.get(top, 0.0))
    ranked = []
    for s, v in causes.items():
        if not v['frames'] and v['excess_ms'] <= 0:
            continue
        ranked.append({'cause': s, 'frames': v['frames'], 'slots': v['slots'], 'excess_ms': v['excess_ms'],
                       'median_excess_ms': median(v['excess']),
                       'share_of_missed': v['slots'] / res['missed_slots'] if res['missed_slots'] else None})
    ranked.sort(key=lambda x: (-x['slots'], -x['excess_ms']))
    res['causes'] = ranked
    for key, sel in (('idle_no_input', False), ('idle_input_pending', True)):
        n = sum(r['idle'] for r in fr if r['input_pending'] == sel)
        res[key + '_share'] = n / res['missed_slots'] if res['missed_slots'] else None
    seg_stats = {}
    for name, grp in (('on_time', ontime), ('slow', slow)):
        seg_stats[name] = {s: stats([r['segments'][s] for r in grp if s in r['segments']]) for s in SEG_IDS}
        arms = [r['flip_arm_parts'] for r in grp if 'flip_arm_parts' in r]
        if arms:
            seg_stats[name]['flip_arm_parts'] = {name: stats([arm[name] for arm in arms]) for name, _ in FLIP_ARM_PARTS}
        for key in ('gpu', 'gpu_fed', 'gpu_queued', 'gpu_end_after_k1', 'fence_after_gpu_end'):
            seg_stats[name][key] = stats([r[key] for r in grp if key in r])
        seg_stats[name]['frame'] = stats([(r['latch'] - r['start_vblank']) / NS for r in grp])
        mean = lambda key: (sum(r['encode'].get(key, 0) for r in grp) / len(grp)) if grp else None
        seg_stats[name]['encode_mean'] = {k: mean(k) for k in ENC_FIELDS}
        seg_stats[name]['commands_mean'] = sum(r['commands'] for r in grp) / len(grp) if grp else None
        cl = collections.Counter()
        for r in grp:
            cl.update(r['compile_ms'])
        seg_stats[name]['compile_ms_mean'] = {k: v / len(grp) for k, v in cl.items()} if grp else {}
    res['segment_stats'] = seg_stats
    if fr and 'threads' in fr[0]:
        sched = {}
        for name, grp in (('on_time', ontime), ('slow', slow)):
            per = collections.defaultdict(lambda: collections.Counter())
            span = sum((r['latch'] - r['start_vblank']) / NS for r in grp)
            for r in grp:
                for tid, v in r['threads'].items():
                    key = 'WindowServer main %s' % tid if main_tid is not None and tid == '%x' % main_tid else v['process']
                    per[key].update({k: v[k] for k in ('wait', 'run_p', 'run_e', 'wait_e')})
            sched[name] = {'frame_ms': span, 'by': {k: dict(v) for k, v in per.items()}}
        res['sched'] = sched
    return res


def frame_timeline(r, tx, cmds, inputs, ns, sched_main=None, compiles=()):
    """Events of one frame as (offset ms from its start vblank, text)."""
    V = r['start_vblank']
    ev = [(r['prev_latch'], 'previous latch'), (V, 'start vblank')]
    for t, kind in inputs:
        if V - 2 * (r['latch'] - V) <= ns(t) <= r['latch']:
            ev.append((ns(t), 'input (%s)' % kind))
    t = tx[r['seq']]
    comp = cmds[r['composite']]
    for cid in r['fed_ids']:
        c = cmds[cid]
        tag = 'composite %d' % cid if cid == r['composite'] else 'buffer %d' % cid
        e = c.get('enc', {})
        if 'created' in c:
            ev.append((ns(c['created']), '%s created (draws %d, tex_new %d %.2f ms, uploads %d %.2f ms)' % (
                tag, e.get('draws', 0), e.get('tex_new', 0), e.get('tex_new_ns', 0) / NS, e.get('uploads', 0),
                e.get('upload_ns', 0) / NS)))
        if 'p7' in c:
            ev.append((ns(c['p7']), '%s commit (P7)' % tag))
        if cid != r['composite']:
            for part, g in sorted(c['gpu'].items()):
                if g:
                    ev += [(g[0], '%s GPU start (part %d)' % (tag, part)), (g[1], '%s GPU end (part %d)' % (tag, part))]
    for part, tick in comp['p8'].items():
        ev.append((ns(tick), 'composite submit (P8 part %d)' % part))
    for part, es in comp['p10'].items():
        for tick, s, _ in es:
            if s == t.get('s'):
                ev.append((ns(tick), 'composite write fence registered (P10)'))
    if comp['gpu'].get(0):
        g = comp['gpu'][0]
        ev += [(g[0], 'GPU start (composite)'), (g[1], 'GPU end (composite)')]
    ev.append((ns(t['k1']), 'performTransaction (K1)'))
    if 'k5' in t:
        ev.append((ns(t['k5'][0]), 'fence lookup (K5 rc %d)' % t['k5'][1]))
    if 'k6' in t:
        ev.append((ns(t['k6']), 'fence signalled (K6)'))
    for tick, rc in t['k8']:
        ev.append((ns(tick), 'flip request (K8 rc %d)' % rc))
    ev.append((r['latch'], 'latch (K9)'))
    for tick, n, layer, hit in compiles:
        if V <= ns(tick) <= r['latch'] and n >= 0.2 * NS:
            ev.append((ns(tick), 'BigSurfCompile %s hit %d %.2f ms (record at its end)' % (layer, hit, n / NS)))
    if sched_main is not None:
        for a, b, cpu in sched_main.clip(V, r['latch']):
            ev.append((a, 'WindowServer main on core, CPU %d (%s) for %.2f ms' % (cpu, 'E' if cpu in E_CORES else 'P',
                                                                              (b - a) / NS)))
    return [((x - V) / NS, s) for x, s in sorted(ev)]


def slow_markdown(rep, label, timelines):
    L = ['# Slow frames: %s' % label, '',
         'Period %.5f ms (latch intervals). WindowServer main thread (most on-core time): %s. A frame starts on the '
         'vblank at or before its first command buffer; its slot is the first vblank after that (or after the '
         'previous latch); periods = vblanks to its latch. Idle slots: vblanks between the previous latch and the '
         'start vblank with no frame started. A slow frame\'s cause is the segment with the largest excess over the '
         'median of the phase\'s on-time frames (vblank wait excluded); it carries the frame\'s missed slots.' % (
             rep['period_ms'], rep['main_ws_thread']), head_line(rep.get('head')),
         ('Cursor-only commits in the dump: %d of %d recorded (`sysctl -b debug.bigsurfxe_cursor_times`).' % (
             rep['cursor_dump']['samples'], rep['cursor_dump']['recorded'])
          if rep.get('cursor_dump') else 'No cursor-times dump: pointer moves served by the cursor plane are counted '
                                         'as idle slots (#763).'), '']
    if rep.get('scheduler_not_measured'):
        L += ['Scheduler-dependent rows not measured: ' + rep['scheduler_not_measured'], '',
              'Without scheduler events, `pre.ws` is the entire input/start-vblank -> first-command interval '
              '(including wake/run-queue wait), not isolated WindowServer processing time.', '']
    pct = lambda x: '-' if x is None else '%.0f %%' % (100 * x)
    num = lambda x: '-' if x is None else '%.2f' % x
    for phase in PHASES:
        r = rep['phases'][phase]
        L += ['## %s' % phase, '',
              '%d frames: %d on time, %d slow; periods %s; origins %s.%s' % (
                  r['frames'], r['on_time'], r['slow'], r['periods'], r['origins'],
                  ' %d idle slot(s) served by the cursor plane (on time).' % r['idle_slots_cursor_served']
                  if r.get('idle_slots_cursor_served') else ''),
              'Missed slots %d: %d idle (%d with an input pending, %s; %s without), %d served by the cursor plane, '
              '%d in slow frames. '
              'Pauses (%d+ periods with no frame, not counted): %d. Frames whose first buffer precedes the previous '
              'latch: %d on time, %d slow.' % (
                  r['missed_slots'], r['idle_slots'], r['idle_slots_input_pending'], pct(r['idle_input_pending_share']),
                  pct(r['idle_no_input_share']), r['idle_slots_cursor_served'], r['slow_slots'], PAUSE_PERIODS,
                  r['pauses'], r['overlaps_previous']['on_time'], r['overlaps_previous']['slow']), '',
              '| Cause | Slow frames | Missed slots | Share of missed | Excess sum ms | Median excess ms | On-time median ms |',
              '| --- | --- | --- | --- | --- | --- | --- |']
        for c in r['causes']:
            L.append('| %s | %d | %d | %s | %.1f | %s | %s |' % (
                c['cause'], c['frames'], c['slots'], pct(c['share_of_missed']), c['excess_ms'], num(c['median_excess_ms']),
                num(r['reference'].get(c['cause']))))
        L += ['', '| Segment | On time median / p99 | Slow median / p99 |', '| --- | --- | --- |']
        ss = r['segment_stats']
        cellm = lambda s: '-' if not s else '%.2f / %.2f (n %d)' % (s['median'], s['p99'], s['n'])
        for s, text in SEGMENTS + [('gpu', 'GPU execution of the composite (overlaps)'),
                                   ('gpu_fed', 'GPU execution of all the frame\'s buffers, union (overlaps)'),
                                   ('gpu_queued', 'composite submit (P8) -> its GPU start'),
                                   ('gpu_end_after_k1', 'performTransaction (K1) -> composite GPU end'),
                                   ('fence_after_gpu_end', 'composite GPU end -> fence seen ready (K5/K6)'),
                                   ('frame', 'start vblank -> latch')]:
            if s == 'pre.ws' and rep.get('scheduler_not_measured'):
                text = 'input/start-vblank -> first command (wake/run-queue wait included)'
            L.append('| %s: %s | %s | %s |' % (s, text, cellm(ss['on_time'].get(s)), cellm(ss['slow'].get(s))))
        if any('flip_arm_parts' in group for group in ss.values()):
            for key, text in FLIP_ARM_PARTS:
                L.append('| 7.%s: %s (within row 7) | %s | %s |' % (
                    key, text, cellm(ss['on_time'].get('flip_arm_parts', {}).get(key)),
                    cellm(ss['slow'].get('flip_arm_parts', {}).get(key))))
        L += ['', '| Per frame, mean | On time | Slow |', '| --- | --- | --- |',
              '| command buffers | %s | %s |' % (num(ss['on_time']['commands_mean']), num(ss['slow']['commands_mean']))]
        for k in ENC_FIELDS:
            a, b = ss['on_time']['encode_mean'][k], ss['slow']['encode_mean'][k]
            scale = 1 / NS if k.endswith('_ns') else 1 / 1048576 if k.endswith('bytes') else 1
            unit = ' ms' if k.endswith('_ns') else ' MiB' if k.endswith('bytes') else ''
            L.append('| %s%s | %s | %s |' % (k.replace('_ns', '').replace('_bytes', ''), unit,
                                            num(a * scale if a is not None else None), num(b * scale if b is not None else None)))
        for k in sorted(set(ss['on_time']['compile_ms_mean']) | set(ss['slow']['compile_ms_mean'])):
            L.append('| BigSurfCompile %s ms | %s | %s |' % (k, num(ss['on_time']['compile_ms_mean'].get(k, 0.0)),
                                                          num(ss['slow']['compile_ms_mean'].get(k, 0.0))))
        if 'sched' in r:
            L += ['', '| Threads inside the frames (ms per frame) | Group | Run P | Run E | Run-queue wait | of it on E |',
                  '| --- | --- | --- | --- | --- | --- |']
            for g in ('on_time', 'slow'):
                n = r[g if g == 'slow' else 'on_time'] or 1
                by = r['sched'][g]['by']
                for k in sorted(by, key=lambda k: -(by[k].get('run_p', 0) + by[k].get('run_e', 0))):
                    v = by[k]
                    L.append('| %s | %s | %.2f | %.2f | %.2f | %.2f |' % (k, g, v.get('run_p', 0) / n, v.get('run_e', 0) / n,
                                                                    v.get('wait', 0) / n, v.get('wait_e', 0) / n))
        L.append('')
        for title, events in timelines.get(phase, []):
            L += ['### %s' % title, '', '| ms | Event |', '| --- | --- |']
            L += ['| %+.2f | %s |' % (o, s) for o, s in events]
            L.append('')
    return '\n'.join(L) + '\n'


def representative(rep, phase, n=3):
    """Per phase: for each of the top causes the slow frame with the median excess in it, and one idle start."""
    fr = [r for r in rep['frames'] if phase in r.get('phases', ())]
    picks = []
    for c in rep['phases'][phase]['causes'][:n]:
        grp = sorted((r for r in fr if r.get('cause', {}).get(phase, {}).get('cause') == c['cause']),
                     key=lambda r: r['cause'][phase]['excess'].get(c['cause'], 0))
        if grp:
            picks.append(('%s: seq %d, %d periods, cause %s' % (phase, grp[len(grp) // 2]['seq'] & 0xffffffff, grp[len(grp) // 2]['periods'],
                                                              c['cause']), grp[len(grp) // 2]))
    idle = [r for r in fr if r['idle'] >= 1]
    if idle:
        r = idle[len(idle) // 2]
        picks.append(('%s: seq %d, %d idle slot(s) before it, %d period(s)' % (phase, r['seq'] & 0xffffffff, r['idle'], r['periods']), r))
    return picks


# ---------------------------------------------------------------- output

def cell(r, digits=2):
    if r is None:
        return 'not measured'
    if 'not_measured' in r:
        return 'not measured (%s)' % r['not_measured']
    return '%.*f / %.*f / %.*f ms (n %d)' % (digits, r['median'], digits, r['p99'], digits, r['max'], r['n'])


VIDEO_STAGES = [
    ('V1', 'Decode', 'decodeFrame entry -> picture emitted (VTDecoderSessionEmitDecodedFrame returned), mean per sample',
     '`bsvdec_vt` session tally'),
    ('V2', 'Picture -> compositor sample', 'picture emitted -> the first WindowServer command buffer that reads its '
     'IOSurface (P13)', '`bsvdec_vt` picture ring; `BigSurfTrace` 13'),
    ('V3', 'Compositor -> latch', 'that read (P13) -> K9 latch of the transaction its command buffer fed',
     '`BigSurfTrace` 13, 7; `BigSurfPipe trace` 9'),
]


def video_markdown(v):
    L = ['## Video (#428): %s' % (v['process'] or 'every process'), '',
         'Log `%s`.%s' % (v['log'], ' ' + v['clock_note'] + '.' if v.get('clock_note') else ''), '',
         '| # | Stage | From -> to | Value | Source |', '| --- | --- | --- | --- | --- |']
    for s in v['sessions']:
        tag = 'decoder %d %s %s pid %d' % (s['decoder'], s['codec'], s['size'] or '?', s['pid'])
        steady = '-' if s['decode_steady_ms'] is None else '%.2f' % s['decode_steady_ms']
        first = '-' if s['first_ms'] is None else '%.2f' % s['first_ms']
        L.append('| V1 | Decode (%s) | %s | %.2f ms mean, %s ms after the first picture (first %s ms); %d samples, '
                 '%d pictures, %d dropped, %d errors, %d GPU / %d CPU copies | %s |' % (
                     tag, VIDEO_STAGES[0][2], s['decode_mean_ms'], steady, first, s['samples'], s['pictures'],
                     s['dropped'], s['errors'], s['gpu_copies'], s['cpu_copies'], VIDEO_STAGES[0][3]))
    if not v['sessions']:
        L.append('| V1 | Decode | %s | not measured (no session of more than one sample) | %s |' % (
            VIDEO_STAGES[0][2], VIDEO_STAGES[0][3]))
    for sid, key in (('V2', 'v2'), ('V3', 'v3')):
        st = VIDEO_STAGES[1 if key == 'v2' else 2]
        rows = [s for s in v['sessions'] if key in s]
        for s in rows:
            extra = ''
            if 'ring_pictures' in s:
                extra = '; %d of %d pictures read, %d not read' % (
                    s['pictures_read'], s['ring_pictures'], s.get('not_read', 0)) if key == 'v2' else \
                        '; %d reads latched' % s['reads_latched']
            L.append('| %s | %s (decoder %d pid %d) | %s | %s%s | %s |' % (
                sid, st[1], s['decoder'], s['pid'], st[2], cell(s[key]), extra, st[3]))
        if not rows:
            L.append('| %s | %s | %s | not measured (needs the frame trace: frame-budget.py measure --video) | %s |' % (
                sid, st[1], st[2], st[3]))
    return L + ['']


def markdown(budget):
    lines = ['# Frame budget: %s' % budget['label'], '',
             'Run `%s`; kit: %s.' % (budget['run'], budget['kit_line']),
             head_line(budget.get('head')),
             'Cells: median / p99 / max over the phase. Rows marked "overlaps" or "after the latch" are not in the '
             'sum; Unattributed = frame (origin -> latch) minus rows 4a-8 of that frame.', '']
    for phase in [p for p in PHASES + EXTRA_PHASES if p in budget['phases']]:
        r = budget['phases'][phase]
        lines += ['## %s (%d transactions; %d without a flip latch, %d without a composite, %d without an origin)' % (
            phase, r['transactions'], r['unmatched'], r['no_composite'], r['no_origin']), '',
                  *(['Workload: %s' % r['workload_note'], ''] if 'workload_note' in r else []),
                  '| # | Stage | From -> to | %s | Source |' % budget['label'], '| --- | --- | --- | --- | --- |']
        for sid, label, span, src, insum in STAGES:
            lines.append('| %s | %s | %s | %s | %s |' % (sid, label, span, cell(r['rows'][sid]), src))
            if sid == '7' and 'flips' in r:
                fl = r['flips']
                lines += ['| 7.%s | flip part %s, per flip | %s | %s | `debug.bigsurfxe_display_flips` (slot 0) |'
                          % (k, k, span_, cell(v, 3)) for k, span_, v in
                          [('total', 'flip entry -> commit return', fl['total'])] +
                          [(k, 'part of the flip', fl['parts'][k]) for k in FLIP_PARTS]]
                if 'overwritten' in fl:
                    lines.append('| 7.x | per-flip samples | - | %s | - |' % fl['overwritten'])
            elif sid == '7' and 'report' in r:
                for k, v in r['report']['parts'].items():
                    lines.append('| 7.%s | flip part %s (counter mean) | BigSurfXeDisplay flip-%s-us / flips | %.3f ms mean'
                                 ' over %d flips, max %.3f ms since boot | display report |'
                                 % (k, k, k, v['mean_us'] / 1000, r['report']['flips'], (v['max_us_since_boot'] or 0) / 1000))
            elif sid == '7' and 'report_note' in r:
                lines.append('| 7.x | flip parts | BigSurfXeDisplay report | not measured (%s) | display report |'
                             % r['report_note'])
        lines.append('| | **Frame, input-started** | input -> latch | %s | workload; `BigSurfPipe trace` 9 |'
                     % cell(r['frame_input']))
        lines.append('| | **Frame, vblank-started** | previous latch -> latch | %s | `BigSurfPipe trace` 9 |'
                     % cell(r['frame_latch']))
        lines.append('| | **Frame spacing** | latch -> next latch | %s | `BigSurfPipe trace` 9 |' % cell(r['spacing']))
        lines.append('| | **Unattributed** | frame minus rows 4a-8 | %s | - |' % cell(r['unattributed']))
        sampled = (budget.get('sampled') or {}).get(phase)
        if sampled:
            lines += ['', '### Sampled surfaces (#763): %d primary composites carry `samp=`, %d sampled more surfaces '
                      'than the record holds' % (sampled['composites'], sampled['with_overflow']), '',
                      '| IOSurface | Size | Format | Composites | IOSurfaceName |', '| --- | --- | --- | --- | --- |']
            for s in sampled['surfaces']:
                lines.append('| %d | %dx%d | %s | %d | %s |' % (
                    s['id'], s['w'], s['h'], ', '.join(s['formats']), s['composites'],
                    ', '.join(s['names']) if s['names'] else '-'))
            lines.append('')
        lines.append('')
    if 'video' in budget:
        lines += video_markdown(budget['video'])
    felt = budget.get('felt_lag')
    if felt:
        lines += ['## Felt lag: frames per second inside each animation', '',
                  *felt_lag_markdown(felt['animations'], felt['sched_route'], felt['sched_route_note']), '']
    st = budget.get('stalls')
    if st:
        lines += ['## Stalls of %.0f ms or more (#502)' % st['threshold_ms'], '']
        for s in st['stalls']:
            if s['kind'] == 'frame':
                lines.append('- transaction %d at %.3f s (%s): frame %s ms, largest row %s %.2f ms; rows %s' % (
                    s['seq'], s['k1_s'], ', '.join(s['phases']) or 'outside the phases',
                    'n/a' if s['frame_ms'] is None else '%.2f' % s['frame_ms'], s['stage'], s['stage_ms'],
                    ', '.join('%s %.2f' % kv for kv in s['stages'].items())))
            else:
                lines.append('- input at %.3f s (%s) waited %.2f ms for the next latch; no frame of it is listed' % (
                    s['from_s'], ', '.join(s['phases']) or '-', s['gap_ms']))
        if not st['stalls']:
            lines.append('- none in the trace')
        lines += ['- latch gaps of %.0f ms or more without an input (pauses): %d' % (st['threshold_ms'],
                                                                                st['pauses_without_input']), '']
    lines += ['## Counts', '']
    lines += ['- %s: %s' % (k, v) for k, v in sorted(budget['counts'].items())]
    lines += ['', '## Inputs', '']
    lines += ['- %s: `%s` sha256 %s' % (k, v['path'], v['sha256']) for k, v in budget['inputs'].items()]
    return '\n'.join(lines) + '\n'


def measure(a):
    run = os.path.abspath(a.run)
    label = a.label or os.path.basename(run.rstrip('/'))
    path = lambda opt, name: opt if opt else os.path.join(run, name)
    files = {'workload': path(a.workload, 'workload.jsonl'), 'pipe': path(a.pipe_log, 'pipe.log'),
             'plugin': path(a.plugin_log, 'plugin.log'), 'loaded': path(a.loaded, 'loaded.txt')}
    inputs, missing_inputs = {}, {}
    for k, p in list(files.items()) + [('report%d' % i, p) for i, p in enumerate(a.report or [])] + \
            ([('ktrace', a.ktrace)] if a.ktrace else []):
        if p and os.path.exists(p):
            inputs[k] = {'path': os.path.abspath(p), 'sha256': sha256(p), 'bytes': os.path.getsize(p)}
    for need in ('workload', 'pipe'):
        if need not in inputs:
            sys.exit('frame-budget: %s not found: %s' % (need, files[need]))
    with open_lines(files['workload']) as f:
        (numer, denom), markers, ins = read_workload(f)
    ns = lambda t: t * numer / denom
    with open_lines(files['pipe']) as f:
        tx, kdrop, kwin = read_pipe(f)
    if 'plugin' in inputs:
        with open_lines(files['plugin']) as f:
            cmds, pdrop, ws_pid = read_plugin(f)
    else:
        cmds, pdrop, ws_pid = {}, 0, None
        for sid in ('4a', '4b', '4c', '5a', '5b', '6g'):
            missing_inputs[sid] = 'plugin log not collected: %s' % files['plugin']
    # the panel period in ticks: a frame whose work starts later than this after a latch did not start on it
    frames, counts = reconstruct(tx, cmds, ins, ns, 1e9 / a.refresh_hz * denom / numer)
    counts['refresh Hz (option)'] = a.refresh_hz
    counts['kernel trace dropped'] = kdrop
    counts['plugin trace dropped'] = pdrop
    if kdrop:
        counts['WARNING'] = 'kernel trace dropped records: frames after the drop are incomplete'
    sched = None
    windows = phase_windows(markers, ns)
    inside, total = workloads_in_trace(windows, kwin, ns)
    counts['workloads inside the kernel trace window'] = '%d of %d' % (inside, total)
    if inside < total:
        counts['WARNING trace window'] = 'a workload runs outside the kernel trace window: its frames are missing'
    video = None
    if a.video:
        video = read_video_inputs(a, run, ns, inputs)
        windows += video.pop('windows')
    if a.ktrace:
        sched_names = {'WindowServer', a.front or ''} | set(a.sched_proc or ())
        wakes = Wakes({a.poster, 'WindowServer', a.front or ''} | set(HANDLER.values()))
        if a.slow:
            waits4, runs, owner, span, unclosed = read_sched(ktrace_lines(a.ktrace), sched_names, wakes)
            waits = [w[:3] for w in waits4]
        else:
            waits, owner, span, unclosed = read_ktrace(ktrace_lines(a.ktrace), wakes)
        counts['ktrace runnable threads seen running without a switch record'] = unclosed
        names = {'WindowServer', a.front or ''}
        pids = {pid for name, pid in owner.values() if name in names}
        lo, hi = (ns(span[0]), ns(span[1])) if span[0] is not None else (None, None)
        flo = min((f['origin'] for f in frames if 'origin' in f), default=None)
        fhi = max((f['latch'] for f in frames if 'latch' in f), default=None)
        if lo is None:
            missing_inputs['3'] = 'ktrace has no scheduler events'
        elif flo is None or hi < flo or lo > fhi:
            missing_inputs['3'] = 'ktrace covers %.3f-%.3f s, frames %.3f-%.3f s: not the same capture' % (
                lo / 1e9, hi / 1e9, (flo or 0) / 1e9, (fhi or 0) / 1e9)
        elif not pids:
            missing_inputs['3'] = 'ktrace names no WindowServer or %s thread' % a.front
        else:
            frames_in = [f for f in frames if 'frame' in f and lo <= f['origin'] and f['latch'] <= hi]
            join_runqueue(frames_in, waits, owner, pids, ns)
            join_input(frames_in, wakes, owner, a.poster, a.front or '', windows, ns)
            counts['frames inside the ktrace'] = len(frames_in)
            counts['ktrace wakes by %s' % a.poster] = sum(1 for r in wakes.rows if r[1] == a.poster)
            if a.slow:
                sched = (waits4, runs, owner, sched_names)
        if '3' in missing_inputs:
            missing_inputs['1'] = missing_inputs['2'] = missing_inputs['3']
    else:
        missing_inputs['3'] = 'no ktrace in the run (COLLECT.md: ktrace dump S0x0140 during the workload)'
        missing_inputs['1'] = missing_inputs['2'] = 'no ktrace in the run (the wake chain from the poster)'
    missing_inputs['10'] = 'not measurable without a camera'
    reports = [read_report(p) for p in a.report or []]
    delta = report_delta(reports) if reports else None
    note = None if delta else ('no display report dump given' if not reports else 'report has no flips between dumps')
    flips_path = a.flips or next((p for p in (os.path.join(run, 'a1mid', 'flips-end.bin'), os.path.join(run, 'flips.bin'))
                                  if os.path.exists(p)), None)
    flips = None
    if flips_path:
        samples, recorded = read_flip_dump(flips_path)
        inputs['flips'] = {'path': os.path.abspath(flips_path), 'sha256': sha256(flips_path),
                           'bytes': os.path.getsize(flips_path)}
        flips = flip_phases(samples, recorded, windows, ns)
        counts['flip samples (slot 0) in the dump / recorded'] = '%d / %d' % (len(samples), recorded)
    latches = [ns(t['k9']) for t in tx.values() if 'k9' in t]
    display = a.display or next((p for p in (os.path.join(run, 'spdisplays.txt'),
                                             os.path.join(run, os.pardir, 'reads', 'spdisplays.txt')) if os.path.exists(p)), None)
    head = read_head(tx, files['plugin'] if 'plugin' in inputs else None, ws_pid, latches, a.refresh_hz, display)
    if head is not None:
        with open_lines(files['workload']) as f:
            head['scene'] = read_scene(f)
    phases = summarize(frames, windows, latches, delta, note, missing_inputs, flips)
    route, route_note = read_sched_route(a.sched_status or os.path.join(run, 'sched-status-end.txt'))
    felt = {'animations': felt_lag(markers, latches, ns), 'sched_route': route, 'sched_route_note': route_note}
    with open_lines(files['workload']) as f:
        for phase, why in workload_notes(f).items():
            if phase in phases:
                phases[phase]['workload_note'] = why
    stalls = find_stalls(frames, [ns(t) for t, _ in ins], latches, windows, a.stall_ms)
    kit = []
    if 'loaded' in inputs:
        with open_lines(files['loaded']) as f:
            kit = [l.strip() for l in f if l.startswith('org.bigsurf.') or re.match(r'^[0-9A-F-]{36}$', l.strip())]
    kit_line = (a.kit + '; ' if a.kit else '') + (', '.join(kit) if kit else 'loaded.txt not found')
    budget = {'label': label, 'run': run, 'kit': a.kit, 'loaded': kit, 'kit_line': kit_line, 'inputs': inputs,
              'timebase': [numer, denom], 'kernel_window_ticks': kwin, 'windowserver_pid': ws_pid,
              'head': head,
              'phases': phases, 'felt_lag': felt, 'counts': dict(counts), 'stalls': stalls,
              'sampled': sampled_surfaces(frames, cmds, windows),
              'phase_windows_ns': [[p, x, y] for p, x, y in windows]}
    if video is not None:
        video_compositor(video, cmds, frames, ns)
        budget['video'] = video
    out = a.out or run
    os.makedirs(out, exist_ok=True)
    jp = os.path.join(out, 'budget-%s.json' % label)
    with open(jp, 'w') as f:
        json.dump(budget, f, indent=1, sort_keys=True)
    md = markdown(budget)
    with open(os.path.join(out, 'budget-%s.md' % label), 'w') as f:
        f.write(md)
    print(md)
    if a.slow:
        write_slow(a, out, label, frames, tx, cmds, ins, latches, windows, ns, sched,
                   files['plugin'] if 'plugin' in inputs else None, ws_pid, head)
    return budget


def write_slow(a, out, label, frames, tx, cmds, ins, latches, windows, ns, sched, plugin_path, ws_pid, head=None):
    compiles = []
    if plugin_path:
        with open_lines(plugin_path) as f:
            compiles = read_compiles(f, ws_pid)
    e_cores = frozenset(int(x) for x in a.e_cores.split(',')) if a.e_cores else E_CORES
    cursor, cursor_dump = [], None
    # A workload can leave an empty redirect when the cursor sysctl emits no bytes.
    ct_path = a.cursor_times or next((p for p in (os.path.join(a.run, 'a1mid', 'cursor-times.bin'),
                                                  os.path.join(a.run, 'cursor-times.bin'))
                                     if os.path.isfile(p) and os.path.getsize(p)), None)
    if ct_path:
        cursor, recorded = read_cursor_times(ct_path)
        cursor_dump = {'path': os.path.abspath(ct_path), 'samples': len(cursor), 'recorded': recorded}
    rep = slow_frames(frames, tx, cmds, ins, latches, windows, ns, 1e9 / a.refresh_hz, sched, compiles, e_cores,
                      cursor)
    if cursor_dump:
        rep['cursor_dump'] = cursor_dump
    main_runs = None
    if sched and rep['main_ws_thread']:
        tid = int(rep['main_ws_thread'], 16)
        main_runs = Intervals((ns(x), ns(y), cpu) for x, y, cpu in sched[1].get(tid, []))
    timelines = {}
    for phase in PHASES[1:]:
        timelines[phase] = [(title, frame_timeline(r, tx, cmds, ins, ns, main_runs, compiles))
                            for title, r in representative(rep, phase)]
    rep['label'] = label
    rep['head'] = head
    rep['sched_processes'] = sorted(sched[3]) if sched else None
    if sched is None:
        rep['scheduler_not_measured'] = ('no usable scheduler ktrace: input wake chain (rows 1/2), runnable wait '
                                         '(row 3), pre.wake, thread Run P/Run E/run-queue wait and main-thread '
                                         'residency; pre.ws includes unseparated wake/run-queue wait')
    with open(os.path.join(out, 'slow-%s.json' % label), 'w') as f:
        json.dump(rep, f, indent=None, sort_keys=True)
    with open(os.path.join(out, 'slow-%s.md' % label), 'w') as f:
        f.write(slow_markdown(rep, label, timelines))
    return rep


def table(a):
    cols = []
    for spec in a.budgets:
        label, _, p = spec.partition('=')
        with open(p) as f:
            cols.append((label, json.load(f)))
    rel = lambda path: os.path.relpath(path) if path.startswith(os.getcwd() + os.sep) else path
    lines = ['- %s: run `%s`, kit %s, inputs %s. %s' % (l, rel(b['run']), b['kit_line'], ', '.join(
        '%s %s' % (k, v['sha256'][:12]) for k, v in sorted(b['inputs'].items())), head_line(b.get('head'))) for l, b in cols]
    lines += ['', 'Cells: overall phase of the workload (`budget-<label>.md` has drag, sweep, Mission Control and space'
              ' switch). Rows 3, 6g, 7.x and 9 overlap the sum or follow the latch; Unattributed = frame minus 4a-8.', '']
    head = '| # | Stage | From -> to | %s | Source |' % ' | '.join(l for l, _ in cols)
    lines += [head, '| --- | --- | --- | %s | --- |' % ' | '.join('---' for _ in cols)]
    med = lambda r: ('not measured (%s)' % r['not_measured'] if 'not_measured' in r else '%.2f ms median, %.2f p99, %.2f max' %
                     (r['median'], r['p99'], r['max']))
    for sid, label, span, src, insum in STAGES:
        lines.append('| %s | %s | %s | %s | %s |' % (sid, label, span, ' | '.join(
            med(b['phases']['overall']['rows'][sid]) for _, b in cols), src))
        if sid == '7' and any('flips' in b['phases']['overall'] for _, b in cols):
            for k in ('total',) + FLIP_PARTS:
                vals = []
                for _, b in cols:
                    fl = b['phases']['overall'].get('flips')
                    v = None if fl is None else (fl['total'] if k == 'total' else fl['parts'][k])
                    vals.append('%.3f ms median, %.3f p99, %.3f max (%d flips)' % (v['median'], v['p99'], v['max'], v['n'])
                                if v else 'not measured')
                lines.append('| 7.%s | flip %s, per flip | %s | %s | `debug.bigsurfxe_display_flips` |' % (
                    k, k, 'flip entry -> commit return' if k == 'total' else 'part of the flip', ' | '.join(vals)))
        elif sid == '7':
            parts = sorted({k for _, b in cols for k in b['phases']['overall'].get('report', {}).get('parts', {})})
            for k in parts:
                vals = []
                for _, b in cols:
                    r = b['phases']['overall'].get('report')
                    vals.append('%.3f ms mean (%d flips)' % (r['parts'][k]['mean_us'] / 1000, r['flips'])
                                if r and k in r['parts'] else 'not measured')
                lines.append('| 7.%s | flip part %s | display report counter | %s | BigSurfXeDisplay |' % (k, k, ' | '.join(vals)))
    for key, label, span in (('frame_input', '**Frame, input-started**', 'input -> latch'),
                             ('frame_latch', '**Frame, vblank-started**', 'previous latch -> latch'),
                             ('spacing', '**Frame spacing**', 'latch -> next latch'),
                             ('unattributed', '**Unattributed**', 'frame minus rows 4a-8')):
        lines.append('| | %s | %s | %s | %s |' % (label, span, ' | '.join(med(b['phases']['overall'][key])
                                                                          for _, b in cols),
                                                   '; '.join('`%s`' % rel(b['run']) for _, b in cols)))
    stall = lambda b: ('not checked' if 'stalls' not in b else '%d over %.0f ms' % (
        len(b['stalls']['stalls']), b['stalls']['threshold_ms']))
    lines.append('| | **Stalls** | any row or frame over the threshold, or an input with no latch for that long | %s | '
                 '`BigSurfPipe trace`, `BigSurfTrace` |' % ' | '.join(stall(b) for _, b in cols))
    for p in a.everyday or ():
        with open(p) as f:
            lines.append(everyday_row(json.load(f)))
    for _, b in cols:
        if 'video' in b:
            lines += [''] + video_markdown(b['video'])
    print('\n'.join(lines))


# ---- felt lag: frames delivered inside each animation ---------------------------------------------------------------

# (scene, input marker): the four animations the pass lines were derived from. Mission Control close is not read
# because some of its iterations are shorter than FELT_MIN_FRAMES.
FELT_ANIMATIONS = (('Stage Manager', 'stage_manager_away'), ('Stage Manager', 'stage_manager_back'),
                   ('Mission Control', 'mission_control_open'), ('space switch', 'space_switch_away'))
# Pass lines, read on the internal panel at fixed 120 Hz with BigSurfSched's route installed, where WindowServer
# fills every refresh slot of these animations.
FELT_MIN_FPS = 114.0
FELT_MAX_START_GAP_MS = 35.0
FELT_WINDOW_NS = 1.5e9     # latches this long after the input belong to the iteration; the animations end sooner
FELT_HEAD_NS = 0.25e9      # the start gap lies among the intervals that begin this soon after the input
FELT_PAUSE_MS = 60.0       # two or more empty 33.3 ms repeat frames: the animation is over
FELT_MIN_FRAMES = 30       # fewer latches or animation intervals than this cannot fill three segments
FELT_FIRST, FELT_LAST = 8, 12
FELT_SEGMENTS = (('first', 'first %d frames' % FELT_FIRST), ('middle', 'middle'), ('last', 'last %d frames' % FELT_LAST))


def animation_segments(input_ns, latches_ns):
    """One iteration of an animation, from the sorted latch times of the panel: the start gap and the mean latch
    interval of the first FELT_FIRST frames, the middle and the last FELT_LAST frames, all in ms. None when the
    iteration cannot be read: under FELT_MIN_FRAMES latches in the window, none in its first FELT_HEAD_NS, or an
    animation shorter than FELT_MIN_FRAMES intervals.

    The start gap is the longest interval that begins in the first FELT_HEAD_NS after the input: the last frame of
    the still scene to the first frame of the animation. The animation is the run of intervals after it up to the
    first pause over FELT_PAUSE_MS. A refresh slot WindowServer skips lengthens an interval, so a segment's mean
    interval gives the frames per second the panel showed in it."""
    lo = bisect.bisect_left(latches_ns, input_ns)
    lat = latches_ns[lo:bisect.bisect_left(latches_ns, input_ns + FELT_WINDOW_NS)]
    if len(lat) < FELT_MIN_FRAMES:
        return None
    iv = [(b - a) / NS for a, b in zip(lat, lat[1:])]
    head = [(x, i) for i, x in enumerate(iv) if lat[i] < input_ns + FELT_HEAD_NS]
    if not head:
        return None
    gap, gi = max(head)
    end = next((i for i in range(gi + 1, len(iv)) if iv[i] > FELT_PAUSE_MS), len(iv))
    body = iv[gi + 1:end]
    if len(body) < FELT_MIN_FRAMES:
        return None
    mean = lambda v: sum(v) / len(v)
    return {'start_gap_ms': gap, 'first_frame_ms': (lat[gi + 1] - input_ns) / NS,
            'first_ms': mean(body[:FELT_FIRST]), 'middle_ms': mean(body[FELT_FIRST:-FELT_LAST]),
            'last_ms': mean(body[-FELT_LAST:]), 'frames': len(body), 'span_ms': sum(body)}


def felt_lag(markers, latches_ns, ns):
    """The felt-lag rows of a run, one per FELT_ANIMATIONS entry: over the iterations animation_segments could read,
    the mean and largest start gap, each segment's frames per second (1000 / the mean over the iterations of its
    mean interval), the mean frame count and length, and which pass lines the row misses. `markers` are
    read_workload's (event, tick) and `ns` converts a tick; the input of an iteration is posted right after its
    marker. The latches of every display pipe are taken together, like the spacing row: the reading is of a run with
    one display lit."""
    lat = sorted(latches_ns)
    rows = []
    for scene, event in FELT_ANIMATIONS:
        its = [animation_segments(ns(t), lat) for ev, t in markers if ev == event]
        read = [x for x in its if x]
        row = {'scene': scene, 'animation': event, 'iterations': len(its), 'measured': len(read)}
        if read:
            mean = lambda key: sum(x[key] for x in read) / len(read)
            row.update({'start_gap_ms': mean('start_gap_ms'), 'start_gap_max_ms': max(x['start_gap_ms'] for x in read),
                        'first_frame_ms': mean('first_frame_ms'), 'frames': mean('frames'), 'span_ms': mean('span_ms'),
                        'fps': {seg: 1000 / mean(seg + '_ms') for seg, _ in FELT_SEGMENTS}})
            row['misses'] = [label for seg, label in FELT_SEGMENTS if row['fps'][seg] < FELT_MIN_FPS] + \
                (['start gap'] if row['start_gap_ms'] > FELT_MAX_START_GAP_MS else [])
        rows.append(row)
    return rows


def sched_route(status):
    """BigSurfSched's route state out of `sysctl -n kern.bigsurf_sched.status` text (BigSurfSched.cpp writes
    `route=<state> (<why>)`, `enable=<mode>`, `guard=<verdict> at-boot=<record>`). WindowServer's threads are kept
    on the P cores only while the route is installed and enforced, so the pass is route=installed enable=enforce."""
    parts = [m.group(0) for m in (re.search(pattern, status) for pattern in (
        r'route=\S+(?: \((?:[^()]|\([^()]*\))*\))?', r'enable=\S+', r'guard=\S+ at-boot=\S+')) if m]
    if not parts:
        return None
    state = ' '.join(parts)
    return {'state': state, 'pass': 'route=installed' in state.split() and 'enable=enforce' in state.split()}


def f3_onp(text):
    """The per-phase `onP>=95` verdicts out of an f3read report (one line per workload phase: label, phase, the
    WindowServer main thread's `onP <share>%`, then the verdicts) -> [(phase, share %, passed)]. A run without the
    scheduler ktrace has no such line."""
    return [(m.group(1), float(m.group(2)), m.group(3) == 'PASS') for m in
            re.finditer(r'^\S+\s+(\S+)\s+ontime\b.*?\bonP\s+([\d.]+)%.*?\bonP>=95 (PASS|FAIL)', text, re.M)]


def felt_lag_markdown(rows, route=None, route_note=None):
    """The felt-lag table and, when a route state or the reason it is missing is given, the route line."""
    lines = ['Pass: %.0f fps or more in every segment and a mean start gap of %.0f ms or less. A segment\'s rate is '
             '1000 / its mean latch interval, over the iterations; a skipped refresh slot lowers it.'
             % (FELT_MIN_FPS, FELT_MAX_START_GAP_MS), '',
             '| Scene | Animation | Iterations read | Start gap ms (max) | First new frame after the input | '
             'First %d frames | Middle | Last %d frames | Frames in the animation | Verdict |' % (FELT_FIRST, FELT_LAST),
             '| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |']
    for r in rows:
        if not r['measured']:
            lines.append('| %s | %s | 0 of %d | - | - | - | - | - | - | not measured (%s) |' % (
                r['scene'], r['animation'], r['iterations'], 'no iteration of %d frames or more' % FELT_MIN_FRAMES
                if r['iterations'] else 'no marker in the workload'))
            continue
        lines.append('| %s | %s | %d of %d | %.0f (%.0f) | %.0f ms | %.0f fps | %.0f fps | %.0f fps | %.1f in %.0f ms | %s |' % (
            r['scene'], r['animation'], r['measured'], r['iterations'], r['start_gap_ms'], r['start_gap_max_ms'],
            r['first_frame_ms'], r['fps']['first'], r['fps']['middle'], r['fps']['last'], r['frames'], r['span_ms'],
            'FAIL: ' + ', '.join(r['misses']) if r['misses'] else 'PASS'))
    if route:
        lines += ['', 'BigSurfSched route: %s: %s (pass: route=installed enable=enforce)' % (
            route['state'], 'PASS' if route['pass'] else 'FAIL')]
    elif route_note:
        lines += ['', 'BigSurfSched route: not read (%s)' % route_note]
    return lines


def read_sched_route(path):
    """-> (sched_route of the status file, None) or (None, why it could not be read)."""
    try:
        with open(path, errors='replace') as f:
            route = sched_route(f.read())
    except OSError:
        return None, 'no %s' % path
    return route, None if route else 'no route= in %s' % path


def felt_lag_cmd(a):
    """`felt-lag`: the reading `measure` writes into the budget, then the F3 onP verdict, which exists only after
    workload-run.py's f3read step has read measure's slow report. Prints the lines workload-run.py appends to the
    run's post report and returns the reading."""
    run = os.path.abspath(a.run)
    label = a.label or os.path.basename(run.rstrip('/'))
    with open_lines(a.workload or os.path.join(run, 'workload.jsonl')) as f:
        (numer, denom), markers, _ = read_workload(f)
    with open_lines(a.pipe_log or os.path.join(run, 'pipe.log')) as f:
        tx, _, _ = read_pipe(f)
    ns = lambda t: t * numer / denom
    rows = felt_lag(markers, [ns(t['k9']) for t in tx.values() if 'k9' in t], ns)
    route, route_note = read_sched_route(a.sched_status or os.path.join(run, 'sched-status-end.txt'))
    f3_path = a.f3read or os.path.join(os.path.dirname(run), '%s.f3read.txt' % label)
    try:
        with open(f3_path, errors='replace') as f:
            onp = f3_onp(f.read())
        f3_note = None if onp else 'no phase line with an onP>=95 verdict in %s' % f3_path
    except OSError:
        onp, f3_note = [], 'no %s' % f3_path
    lines = felt_lag_markdown(rows, route, route_note)
    if onp:
        lines.append('F3 onP>=95: %s (WindowServer main thread on P cores: %s)' % (
            'PASS' if all(ok for _, _, ok in onp) else 'FAIL',
            ', '.join('%s %.1f %%' % (phase, share) for phase, share, _ in onp)))
    else:
        lines.append('F3 onP>=95: not measured (%s)' % f3_note)
    met = all(r['measured'] and not r['misses'] for r in rows) and bool(route and route['pass']) and \
        bool(onp) and all(ok for _, _, ok in onp)
    lines.append('Felt-lag reading (frames per second, start gap, route, onP): %s' % ('ALL PASS' if met else 'NOT MET'))
    print('\n'.join(lines))
    return {'label': label, 'run': run, 'animations': rows, 'sched_route': route,
            'f3_onp': [{'phase': p, 'onp_pct': s, 'pass': ok} for p, s, ok in onp], 'pass': met}


# ---- #840 VRR8: variable refresh -------------------------------------------------------------------------------------

def pipe_chains(tx):
    """Each display pipe's transactions, [(seq key, flip request tick, latch tick)] in latch order. A pipe flips its
    own surfaces, so a transaction joins the pipe that already flipped its surface; a surface not seen yet joins the
    pipe whose last seq is one below its own (a pipe numbers its own transactions, Presentation.cpp
    ++fState->sequence), else starts a pipe. A transaction without an accepted flip request (K8 rc 0) or a latch is
    left out."""
    chains = []
    for key in sorted(tx, key=lambda k: tx[k].get('k1', 0)):
        t = tx[key]
        seq, s = key & 0xffffffff, t.get('s')
        chain = next((c for c in chains if s in c['surfaces']), None) or \
            next((c for c in chains if c['last'] == seq - 1), None)
        if chain is None:
            chain = {'last': seq, 'rows': [], 'surfaces': set()}
            chains.append(chain)
        chain['last'] = seq
        chain['surfaces'].add(s)
        arm = next((a for a, rc in t['k8'] if rc == 0), None)
        if arm is not None and 'k9' in t and arm <= t['k9']:
            chain['rows'].append((key, arm, t['k9']))
    return [sorted(c['rows'], key=lambda x: x[2]) for c in chains if c['rows']]


def vrr_latch(arm, prev, min_ns, max_ns, push_ns=0.0):
    """The earliest latch VRR allows a flip requested at `arm` after the latch `prev`: the panel's frame started at
    prev, or at the last repeat frame it began every max_ns (1/MIN) after it, and ends no sooner than min_ns
    (1/MAX) after its start; the push ends it push_ns after the request."""
    start = prev
    if arm > prev + max_ns:
        start = prev + math.floor((arm - prev) / max_ns) * max_ns
    return max(arm + push_ns, start + min_ns)


def vrr_spacing(latches, min_ns, max_ns, tol_ns):
    """Latch intervals against [min_ns, max_ns]: short (< min - tol), in range, held (> max + tol: the panel
    repeated the frame floor(interval / max) times)."""
    lat = sorted(latches)
    d = [b - a for a, b in zip(lat, lat[1:])]
    short = [x for x in d if x < min_ns - tol_ns]
    held = [x for x in d if x > max_ns + tol_ns]
    return {'intervals': len(d), 'short': len(short), 'in_range': len(d) - len(short) - len(held), 'held': len(held),
            'repeats': sum(int(x // max_ns) for x in held), 'interval_ms': stats([x / NS for x in d]),
            'shortest_ms': min(d) / NS if d else None}


def vrr_frames(rows, min_ns, max_ns, tol_ns, push_ns):
    """VRR run: each frame's delay past the earliest latch VRR allows; on time within tol_ns."""
    delays = [(L - vrr_latch(arm, prev[2], min_ns, max_ns, push_ns), L) for prev, (_, arm, L) in zip(rows, rows[1:])]
    late = [x for x, _ in delays if x > tol_ns]
    return {'frames': len(delays), 'on_time': len(delays) - len(late), 'late': len(late),
            'late_delay_ms': stats([x / NS for x in late]), 'rows': delays}


def vrr_whatif(rows, period_ns, min_ns, max_ns, push_ns):
    """Fixed-grid trace: the gain fixed latch - VRR latch of each frame (negative: VRR's push or 1/MAX floor would
    have latched it later), all frames and the late ones (requested after prev + period, the slot that followed
    the previous latch)."""
    out = []
    for prev, (_, arm, L) in zip(rows, rows[1:]):
        out.append((L - vrr_latch(arm, prev[2], min_ns, max_ns, push_ns), arm - prev[2] > period_ns, L))
    allg = [g / NS for g, _, _ in out]
    lateg = [g / NS for g, late, _ in out if late]
    return {'frames': len(out), 'late': len(lateg), 'gain_ms': stats(allg), 'late_gain_ms': stats(lateg),
            'late_gain_sum_ms': sum(lateg), 'rows': out}


def vrr_cmd(a):
    lo, hi = (float(x) for x in a.range.split(':'))
    min_ns, max_ns = 1e9 / hi, 1e9 / lo
    tol_ns, push_ns = a.tol_ms * NS, a.push_lines * a.line_us * 1e3
    with open_lines(a.workload or os.path.join(a.run, 'workload.jsonl')) as f:
        (numer, denom), markers, _ = read_workload(f)
    with open_lines(a.pipe_log or os.path.join(a.run, 'pipe.log')) as f:
        tx, dropped, _ = read_pipe(f)
    ns = lambda t: t * numer / denom
    windows = phase_windows(markers, ns)
    out = {'run': a.run, 'range_hz': [lo, hi], 'what_if': a.what_if, 'tol_ms': a.tol_ms, 'push_ms': push_ns / NS,
           'dropped': dropped, 'pipes': []}
    for rows in pipe_chains(tx):
        rows = [(k, ns(arm), ns(L)) for k, arm, L in rows]
        lat = [L for _, _, L in rows]
        P, _ = vblank_grid(lat, min_ns)
        pipe = {'transactions': len(rows), 'period_ms': P / NS, 'spacing': vrr_spacing(lat, min_ns, max_ns, tol_ns),
                'wait_ms': stats([(L - arm) / NS for _, arm, L in rows[1:]]), 'phases': {}}   # row 8: K8 -> latch
        res = vrr_whatif(rows, P, min_ns, max_ns, push_ns) if a.what_if else vrr_frames(rows, min_ns, max_ns, tol_ns,
                                                                                         push_ns)
        for phase in PHASES:
            wins = [(x, y) for p, x, y in windows if p == phase]
            wait = stats([(L - arm) / NS for _, arm, L in rows[1:] if any(x <= L <= y for x, y in wins)])
            if a.what_if:
                g = [(gain, late) for gain, late, L in res['rows'] if any(x <= L <= y for x, y in wins)]
                lg = [gain / NS for gain, late in g if late]
                pipe['phases'][phase] = {'frames': len(g), 'late': len(lg), 'gain_ms': stats([x / NS for x, _ in g]),
                                         'late_gain_ms': stats(lg), 'wait_ms': wait}
            else:
                d = [x for x, L in res['rows'] if any(u <= L <= v for u, v in wins)]
                pipe['phases'][phase] = {'frames': len(d), 'late': sum(1 for x in d if x > tol_ns), 'wait_ms': wait}
        res.pop('rows')
        pipe.update(res)
        out['pipes'].append(pipe)
    for i, p in enumerate(out['pipes']):
        s = p['spacing']
        line = ('pipe %d: %d transactions, period %.3f ms; intervals %s: %d short, %d in range, %d held (%d repeats); '
                'row 8 %s') % (i, p['transactions'], p['period_ms'], cell(s['interval_ms']), s['short'], s['in_range'],
                               s['held'], s['repeats'], cell(p['wait_ms']))
        if a.what_if:
            line += '; what-if %d frames, gain %s; %d late, late gain %s, sum %.1f ms' % (
                p['frames'], cell(p['gain_ms']), p['late'], cell(p['late_gain_ms']), p['late_gain_sum_ms'])
        else:
            line += '; %d frames: %d on time, %d late' % (p['frames'], p['on_time'], p['late'])
        print(line)
    if a.out:
        with open(a.out, 'w') as f:
            json.dump(out, f, indent=1)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = ap.add_subparsers(dest='command', required=True)
    m = sub.add_parser('measure')
    m.add_argument('run')
    m.add_argument('--label'); m.add_argument('--workload'); m.add_argument('--pipe-log'); m.add_argument('--plugin-log')
    m.add_argument('--loaded'); m.add_argument('--report', action='append'); m.add_argument('--ktrace')
    m.add_argument('--front', default='TextEdit', help='front app process name for the run-queue join')
    m.add_argument('--refresh-hz', type=float, default=60.0, help='panel refresh of the run (default 60)')
    m.add_argument('--kit'); m.add_argument('--out')
    m.add_argument('--display', help='`system_profiler SPDisplaysDataType` text of the run\'s boot for the header '
                   '(default <run>/spdisplays.txt, else <run>/../reads/spdisplays.txt)')
    m.add_argument('--slow', action='store_true', help='also write slow-<label>.md/.json: per-frame slot accounting')
    m.add_argument('--sched-proc', action='append', help='more processes for the slow report\'s thread rows')
    m.add_argument('--e-cores', help='comma-separated E-core CPU numbers (default 4-7)')
    m.add_argument('--poster', default='BigSurfGUI', help='process that posts the workload input (rows 1 and 2)')
    m.add_argument('--flips', help='`sysctl -b debug.bigsurfxe_display_flips` dump taken after the workload '
                                   '(default <run>/a1mid/flips-end.bin or <run>/flips.bin)')
    m.add_argument('--cursor-times', help='`sysctl -b debug.bigsurfxe_cursor_times` dump taken after the workload '
                   '(default <run>/a1mid/cursor-times.bin or <run>/cursor-times.bin); counts a pointer move the '
                   'cursor plane served as an on-time response (#763)')
    m.add_argument('--stall-ms', type=float, default=STALL_MS, help='stall threshold (default 500)')
    m.add_argument('--video', help='log with the bsvdec_vt session lines of a play (video row and phase)')
    m.add_argument('--video-proc', default='QuickTime Player', help='process whose sessions make the video row')
    m.add_argument('--video-clock', help='log lines with a log time and tick= (default <run>/pipe-stream.log)')
    m.add_argument('--sched-status', help='`sysctl -n kern.bigsurf_sched.status` text taken after the workload, for '
                   'the felt-lag section\'s route line (default <run>/sched-status-end.txt)')
    fl = sub.add_parser('felt-lag', help='frames per second inside each animation, the BigSurfSched route state '
                        'and the F3 onP verdict of a run')
    fl.add_argument('run')
    fl.add_argument('--label'); fl.add_argument('--workload'); fl.add_argument('--pipe-log')
    fl.add_argument('--sched-status', help='default <run>/sched-status-end.txt')
    fl.add_argument('--f3read', help='the f3read report of the run (default <run>/../<label>.f3read.txt)')
    idle = sub.add_parser('idle-window', help='#754 post-D4a reading from raw START/END captures (host only)')
    idle.add_argument('--start', required=True, help='directory containing hwp/boost/accel .txt and .meta files')
    idle.add_argument('--end', required=True, help='matching endpoint directory from the same boot')
    idle.add_argument('--plugin-log', help='optional same-boot #763 BigSurfEncode samp= names (Intel mach ticks)')
    t = sub.add_parser('table')
    t.add_argument('budgets', nargs='+')
    t.add_argument('--everyday', action='append', help='stalls-<label>.json from `stalls`: adds #502\'s row')
    st = sub.add_parser('stalls', help='#502\'s everyday-use stall row from a bigsurf-stall directory')
    st.add_argument('dir')
    st.add_argument('--stall-ms', type=float, default=STALL_MS, help='stall threshold (default 500)')
    st.add_argument('--min-inputs', type=int, default=STALL_MIN_INPUTS, help='inputs a gap needs (default 2)')
    st.add_argument('--span-ms', type=float, default=STALL_SPAN_MS, help='first to last input of a gap (default 100)')
    st.add_argument('--label'); st.add_argument('--out')
    v = sub.add_parser('video', help='the video row from a play\'s log alone (no frame trace)')
    v.add_argument('log')
    v.add_argument('--proc', default='QuickTime Player', help='process name; empty for every process')
    v.add_argument('--clock', help='log lines with a log time and tick=, to place the play on the mach clock')
    v.add_argument('--plugin-log', help='WindowServer BigSurfTrace lines (P13) for V2 and the pictures read')
    vr = sub.add_parser('vrr', help='#840 a VRR run against [1/MAX, 1/MIN], or --what-if on a fixed-grid trace')
    vr.add_argument('run')
    vr.add_argument('--range', required=True, help='MIN:MAX refresh in Hz (the panel: 30:120)')
    vr.add_argument('--what-if', action='store_true', help='the trace ran on a fixed grid: VRR latch gain estimate')
    vr.add_argument('--pipe-log'); vr.add_argument('--workload'); vr.add_argument('--out')
    vr.add_argument('--tol-ms', type=float, default=0.5, help='on-time tolerance past the earliest VRR latch')
    vr.add_argument('--push-lines', type=float, default=80, help='lines from the push to the latch (guardband)')
    vr.add_argument('--line-us', type=float, default=1e6 / (120 * 2000), help='line time in us (120 Hz panel)')
    a = ap.parse_args(argv)
    if a.command == 'vrr':
        return vrr_cmd(a)
    if a.command == 'felt-lag':
        return felt_lag_cmd(a)
    if a.command == 'video':
        r = video_summary(a.log, a.proc, a.clock)
        r.pop('windows')
        if a.plugin_log:
            with open_lines(a.plugin_log) as f:   # raw /tmp/nvmtl.log lines carry a 'pid N NVMTL: ' prefix
                cmds, _, _ = read_plugin(l[l.find('BigSurfTrace '):] if 'BigSurfTrace ' in l else l for l in f)
            video_compositor(r, cmds, [], lambda t: t)
        r.pop('emits', None)
        for x in r['sessions']:
            x.pop('ring', None)
        print('\n'.join(video_markdown(r)))
        return r
    if a.command == 'idle-window':
        return idle_window_cmd(a)
    if a.command == 'stalls':
        return stalls_cmd(a)
    return measure(a) if a.command == 'measure' else table(a)


if __name__ == '__main__':
    main()
