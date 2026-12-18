"""tools/frame-budget.py on small synthetic traces with known answers (python3 -I).

Each trace is built here in the records' own line forms (BigSurfPipe trace, BigSurfTrace/BigSurfEncode/BigSurfGpu,
workload.jsonl, `ktrace trace -t` text, a BigSurfXeDisplay dump). Ticks are ns (timebase 1/1) so every expected
interval is a whole number of ms.
"""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import struct
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('frame_budget', TOOLS / 'frame-budget.py')
fb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fb)

MS = 1_000_000
T0 = 1000 * MS


def k(tick, seq, event, surface=7, rc=0):
    return 'kernel: BigSurfPipe trace tick=%d surface=%d seq=%d event=%d rc=%d\n' % (tick, surface, seq, event, rc)


def p(tick, command, event, surface=0, part=None, rc=0):
    return ('BigSurfTrace tick=%d surface=%d plane=0 seed=1 event=%d inuse=0 rc=%d command=%d part=%d dropped=0\n'
            % (tick, surface, event, rc, command, 18446744073709551615 if part is None else part))


def enc(command, created):
    return 'BigSurfEncode command=%d created=%d draws=1 cb_wall_ns=0 pid=220\n' % (command, created)


def gpu(command, part, start_ns, end_ns):
    # calibration: GPU tick 0 = host 0 ns, 1 ns per tick
    return ('BigSurfGpu command=%d part=%d valid=1 start=%d end=%d host_before_ns=0 host_after_ns=0 clock_tick=0 '
            'clock_ns=0 period_ns=1 valid_bits=64 uncertainty_ns=0\n' % (command, part, start_ns, end_ns))


def flip_frame(seq, base, command, surface=7, armed=True, extra_cmd=None):
    """One flip frame at base (ms offsets): created 0, commit 1, submit 1.5, fence registered 2, perform 3,
    lookup 3.5 (armed: signalled 5), flip armed 6, latch 16, complete 16.5; GPU 2.5 -> 4.5."""
    t = lambda ms: base + int(ms * MS)
    plugin = [enc(command, t(0)), p(t(1), command, 7), p(t(1.1), command, 1, surface), p(t(1.5), command, 8, part=0),
              p(t(2), command, 10, surface, part=0), gpu(command, 0, t(2.5), t(4.5))]
    if extra_cmd is not None:   # an earlier buffer of the frame that writes another surface
        plugin = [enc(extra_cmd, t(-1)), p(t(-0.5), extra_cmd, 7), p(t(-0.4), extra_cmd, 8, part=0),
                  p(t(-0.3), extra_cmd, 10, surface + 100, part=0)] + plugin
    kernel = [k(t(3), seq, 1, surface), k(t(3.5), seq, 5, surface, 2 if armed else 1)]
    if armed:
        kernel.append(k(t(5), seq, 6, surface))
    kernel += [k(t(6), seq, 8, surface), k(t(16.5), seq, 9, surface), k(t(16.5), seq, 3, surface)]
    # K9 carries the vblank tick of the latch, logged at completion time
    kernel[-2] = k(t(16), seq, 9, surface)
    return plugin, kernel


# The first transaction of a trace has no window start, so its feeding buffers are unknown; each synthetic trace
# opens with one before the workload (K1 only: counted as 'no latch').
LEAD = [k(T0 - 5 * MS, 100, 1)]


class Run:
    def __init__(self, workload, kernel, plugin=None, reports=(), ktrace=None):
        self.dir = tempfile.TemporaryDirectory()
        d = self.dir.name
        with open(os.path.join(d, 'workload.jsonl'), 'w') as f:
            f.write(json.dumps({'event': 'configuration', 'numer': 1, 'denom': 1}) + '\n')
            for m in workload:
                f.write(json.dumps(m) + '\n')
        with open(os.path.join(d, 'pipe.log'), 'w') as f:
            f.writelines(LEAD + kernel)
        if plugin is not None:
            with open(os.path.join(d, 'plugin.log'), 'w') as f:
                f.writelines(plugin)
        self.reports = []
        for i, text in enumerate(reports):
            path = os.path.join(d, 'r%d.txt' % i)
            with open(path, 'w') as f:
                f.write(text)
            self.reports.append(path)
        self.ktrace = None
        if ktrace is not None:
            self.ktrace = os.path.join(d, 'kt.txt')
            with open(self.ktrace, 'w') as f:
                f.writelines(ktrace)

    def measure(self, extra=()):
        args = ['measure', self.dir.name, '--label', 't', '--out', self.dir.name] + list(extra)
        for r in self.reports:
            args += ['--report', r]
        if self.ktrace:
            args += ['--ktrace', self.ktrace]
        import contextlib
        import io
        with contextlib.redirect_stdout(io.StringIO()):
            fb.main(args)
        with open(os.path.join(self.dir.name, 'budget-t.json')) as f:
            budget = json.load(f)
        self.dir.cleanup()
        return budget


def marker(event, tick, **kw):
    m = {'event': event, 'iteration': 1, 'mach_absolute_time': tick}
    m.update(kw)
    return m


def window(start, end, extra=()):
    return [marker('workload_start', start)] + list(extra) + [marker('workload_end', end)]


class StatsTests(unittest.TestCase):
    def test_median_p99_max(self):
        self.assertEqual(fb.stats([3.0, 1.0, 2.0, 4.0]), {'n': 4, 'median': 2.5, 'p99': 4.0, 'max': 4.0})
        v = list(range(1, 201))   # nearest rank: ceil(0.99 * 200) = 198
        self.assertEqual(fb.stats(v)['p99'], 198)
        self.assertIsNone(fb.stats([]))


class MatchingTests(unittest.TestCase):
    def test_stages_tile_the_frame_and_the_remainder_is_input_to_first_buffer(self):
        # frame 1 starts on the latch of frame 0; frame 2 on an input 4 ms before its first buffer
        p0, k0 = flip_frame(1, T0, 11)
        p1, k1 = flip_frame(2, T0 + 17 * MS, 12, extra_cmd=21)    # first buffer at +16 ms, 0 ms after latch 0
        p2, k2 = flip_frame(3, T0 + 40 * MS, 13)
        wl = window(T0 - MS, T0 + 80 * MS, [marker('drag_start', T0 - MS), marker('drag_end', T0 + 80 * MS),
                                            {'event': 'drag_observed', 'iteration': 1, 'input_ticks': [T0 + 36 * MS]}])
        b = Run(wl, k0 + k1 + k2, p0 + p1 + p2).measure()
        o = b['phases']['overall']
        self.assertEqual(o['transactions'], 3)
        self.assertEqual(o['unmatched'], 0)
        r = o['rows']
        # stage medians over the three frames; frame 2 has a 1 ms earlier buffer (4a = 1 ms), the others 0
        self.assertAlmostEqual(r['4a']['max'], 1.0)
        self.assertAlmostEqual(r['4b']['median'], 1.0)
        self.assertAlmostEqual(r['4c']['median'], 0.5)
        self.assertAlmostEqual(r['5a']['median'], 0.5)
        self.assertAlmostEqual(r['5b']['median'], 1.0)
        self.assertAlmostEqual(r['6']['median'], 2.0)    # perform 3 -> signalled 5
        self.assertAlmostEqual(r['6g']['median'], 2.0)   # GPU 2.5 -> 4.5
        self.assertAlmostEqual(r['7']['median'], 1.0)
        self.assertAlmostEqual(r['8']['median'], 10.0)
        self.assertAlmostEqual(r['9']['median'], 0.5)
        # frame 2: latch of frame 1 at T0+16, first buffer (cmd 21) at T0+16 -> frame 17 ms, remainder 0
        self.assertEqual(o['frame_latch']['n'], 1)
        self.assertAlmostEqual(o['frame_latch']['median'], 17.0)
        # frame 3: input at +36, first buffer +40, latch +56 -> 20 ms frame, 4 ms unattributed
        self.assertEqual(o['frame_input']['n'], 1)
        self.assertAlmostEqual(o['frame_input']['median'], 20.0)
        self.assertEqual(o['unattributed']['n'], 2)
        self.assertAlmostEqual(o['unattributed']['max'], 4.0)
        self.assertAlmostEqual(o['unattributed']['median'], 2.0)
        # frame 1 has no latch before its buffer: counted, not dropped
        self.assertEqual(b['counts']['no origin: no latch before the first command buffer'], 1)
        self.assertAlmostEqual(o['spacing']['median'], 20.0)  # latches +16, +33, +56 -> 17, 23

    def test_composite_is_the_last_writer_of_the_presented_surface(self):
        pl, kl = flip_frame(1, T0, 11)
        # a later buffer in the same window writes another surface; it must not become the composite
        late = [enc(12, T0 + int(1.2 * MS)), p(T0 + int(1.3 * MS), 12, 7), p(T0 + int(1.4 * MS), 12, 8, part=0),
                p(T0 + int(1.45 * MS), 12, 10, 99, part=0)]
        frames, counts = fb.reconstruct(*self._parse(kl, pl + late), lambda t: t, 1e9 / 60)
        self.assertEqual(frames[1]['composite'], 11)
        self.assertEqual(frames[1]['commands'], 2)
        self.assertEqual(counts['unmatched: no latch (K9)'], 1)   # LEAD

    def test_unmatched_frames_are_counted_and_keep_their_inputs(self):
        pl, kl = flip_frame(1, T0, 11)
        # seq 2: a copy frame (K7); seq 3: no latch; seq 4: its window has no writer of surface 7
        p2, k2 = flip_frame(2, T0 + 20 * MS, 12)
        k2 = [x for x in k2 if 'event=9' not in x and 'event=8' not in x] + [k(T0 + 26 * MS, 2, 7)]
        p3, k3 = flip_frame(3, T0 + 40 * MS, 13)
        k3 = [x for x in k3 if 'event=9' not in x]
        p4 = [enc(14, T0 + 60 * MS), p(T0 + 61 * MS, 14, 7), p(T0 + 61 * MS, 14, 8, part=0),
              p(T0 + 62 * MS, 14, 10, 55, part=0)]
        k4 = [k(T0 + 63 * MS, 4, 1), k(T0 + 63 * MS, 4, 5, rc=1), k(T0 + 64 * MS, 4, 8), k(T0 + 66 * MS, 4, 9)]
        p5, k5 = flip_frame(5, T0 + 80 * MS, 15)
        inputs = [T0 + 19 * MS, T0 + 39 * MS, T0 + 59 * MS, T0 + 79 * MS]
        wl = window(T0 - MS, T0 + 120 * MS, [{'event': 'drag_observed', 'iteration': 1, 'input_ticks': inputs}])
        b = Run(wl, kl + k2 + k3 + k4 + k5, pl + p2 + p3 + p4 + p5).measure()
        c = b['counts']
        self.assertEqual(c['transactions'], 6)
        self.assertEqual(c['unmatched: copy frame (K7): no flip latch to end it'], 1)
        self.assertEqual(c['unmatched: no latch (K9)'], 2)   # with LEAD
        self.assertEqual(c['no composite: no WindowServer command buffer in its window wrote its surface'], 1)
        self.assertEqual(c['inputs not taken by a frame'], 0)
        o = b['phases']['overall']
        self.assertEqual(o['unmatched'], 2)
        self.assertEqual(o['no_composite'], 1)
        self.assertEqual(o['rows']['8']['n'], 3)   # the kernel stages of the frame without a composite count
        # frame 5 takes only its own input (+79 -> latch +96 = 17 ms), not the ones of the unmatched frames
        self.assertEqual(o['frame_input']['n'], 1)
        self.assertAlmostEqual(o['frame_input']['median'], 17.0)

    def test_missing_records_leave_the_stage_unmeasured_and_grow_the_remainder(self):
        pl, kl = flip_frame(1, T0, 11)
        p2, k2 = flip_frame(2, T0 + 17 * MS, 12)
        p2 = [x for x in p2 if 'event=10 ' not in x and not x.startswith('BigSurfGpu')]   # no fence registration
        wl = window(T0 - MS, T0 + 60 * MS)
        o = Run(wl, kl + k2, pl + p2).measure()['phases']['overall']
        self.assertEqual(o['rows']['5a']['n'], 1)
        self.assertEqual(o['rows']['6g']['n'], 1)
        # frame 2: latch of frame 1 at +16, first buffer at +17 -> 1 ms gap; 5a (0.5) and 5b (1.0) missing
        self.assertEqual(o['unattributed']['n'], 1)
        self.assertAlmostEqual(o['unattributed']['median'], 1.0 + 0.5 + 1.0)

    def test_no_plugin_log_names_the_missing_file(self):
        _, kl = flip_frame(1, T0, 11)
        o = Run(window(T0 - MS, T0 + 30 * MS), kl).measure()['phases']['overall']
        for sid in ('4a', '4b', '4c', '5a', '5b', '6g'):
            self.assertIn('plugin log not collected', o['rows'][sid]['not_measured'])
        self.assertIn('not_measured', o['rows']['3'])
        self.assertIn('no frame with an origin', o['unattributed']['not_measured'])
        self.assertAlmostEqual(o['rows']['8']['median'], 10.0)   # kernel stages still measured

    def _parse(self, kl, pl):
        tx, _, _ = fb.read_pipe(LEAD + kl)
        cmds, _, _ = fb.read_plugin(pl)
        return tx, cmds, []


class PhaseTests(unittest.TestCase):
    def test_frames_split_by_phase_window(self):
        plugin, kernel = [], []
        for i in range(6):   # frames every 17 ms; 0-2 in drag, 3-5 in mission control, the vblank wait grows by i
            pl, kl = flip_frame(i + 1, T0 + i * 17 * MS, 10 + i)
            kl = [x if 'event=9' not in x else k(T0 + i * 17 * MS + (16 + i) * MS, i + 1, 9) for x in kl]
            plugin += pl; kernel += kl
        wl = window(T0 - MS, T0 + 200 * MS, [
            marker('drag_start', T0 - MS), marker('drag_end', T0 + 40 * MS),
            marker('mission_control_open', T0 + 45 * MS), marker('mission_control_close', T0 + 46 * MS)])
        ph = Run(wl, kernel, plugin).measure()['phases']
        self.assertEqual(ph['drag']['transactions'], 3)
        self.assertEqual(ph['mission_control']['transactions'], 3)   # open -> close + 1.2 s
        self.assertEqual(ph['space_switch']['transactions'], 0)
        self.assertAlmostEqual(ph['drag']['rows']['8']['median'], 11.0)       # 10, 11, 12
        self.assertAlmostEqual(ph['mission_control']['rows']['8']['median'], 14.0)
        self.assertAlmostEqual(ph['overall']['rows']['8']['max'], 15.0)
        self.assertIn('no transaction', ph['space_switch']['rows']['8']['not_measured'])
        # the mission control markers are inputs: the frame after +45 ms (first buffer +51) starts on the open
        self.assertEqual(ph['mission_control']['frame_input']['n'], 1)
        self.assertAlmostEqual(ph['mission_control']['frame_input']['median'], (51 + 19 - 45))
        # the remainder per phase: drag frames start 1 and 0 ms after the previous latch; mission control frames
        # 6 ms after the open marker, then 16 and 15 ms after the latest latch (the previous one latched later)
        self.assertEqual(ph['drag']['unattributed']['n'], 2)
        self.assertAlmostEqual(ph['drag']['unattributed']['max'], 1.0)
        self.assertAlmostEqual(ph['drag']['unattributed']['median'], 0.5)
        self.assertEqual(ph['mission_control']['unattributed']['n'], 3)
        self.assertAlmostEqual(ph['mission_control']['unattributed']['median'], 15.0)
        self.assertAlmostEqual(ph['mission_control']['unattributed']['max'], 16.0)


    def test_stage_manager_switches_are_a_phase_with_inputs(self):
        # #866: away -> back + 1.2 s is the stage_manager window; both markers are inputs (the activation follows)
        plugin, kernel = [], []
        for i in range(4):
            pl, kl = flip_frame(i + 1, T0 + i * 17 * MS, 10 + i)
            plugin += pl; kernel += kl
        wl = window(T0 - MS, T0 + 1500 * MS, [
            marker('stage_manager_away', T0 + 30 * MS), marker('stage_manager_back', T0 + 31 * MS)])
        ph = Run(wl, kernel, plugin).measure()['phases']
        self.assertEqual(ph['stage_manager']['transactions'], 2)
        self.assertEqual(ph['stage_manager']['frame_input']['n'], 1)
        self.assertEqual(ph['space_switch']['transactions'], 0)
        lines = [json.dumps(m) for m in wl]
        self.assertEqual(fb.workload_notes(lines), {})
        lines.append(json.dumps({'event': 'stage_manager_skipped', 'reason': 'Stage Manager is off', 'tick': T0}))
        self.assertEqual(fb.workload_notes(lines), {'stage_manager': 'skipped: Stage Manager is off'})

    def test_two_workloads_in_one_trace_window(self):
        # #343: a pipe log holding two workloads; each workload file is measured on its own against it
        wl = window(T0, T0 + 45_000 * MS) + window(T0 + 60_000 * MS, T0 + 105_000 * MS)
        w = fb.phase_windows([(m['event'], m['mach_absolute_time']) for m in wl], lambda t: t)
        self.assertEqual([(a, b) for p, a, b in w if p == 'overall'],
                         [(T0, T0 + 45_000 * MS), (T0 + 60_000 * MS, T0 + 105_000 * MS)])
        self.assertEqual(fb.workloads_in_trace(w, (T0 - MS, T0 + 300_000 * MS), lambda t: t), (2, 2))
        self.assertEqual(fb.workloads_in_trace(w, (T0 - MS, T0 + 90_000 * MS), lambda t: t), (1, 2))
        self.assertEqual(fb.workloads_in_trace(w, (T0 - MS, None), lambda t: t), (2, 2))

class ReportAndKtraceTests(unittest.TestCase):
    def test_flip_parts_are_means_over_the_flips_between_dumps(self):
        a = '"BigSurfXeDisplay" = {"flip-count"=100,"flip-commit-us"=1000000,"flip-commit-max-us"=20000,"flip-lock-us"=50}'
        b = '"BigSurfXeDisplay" = {"flip-count"=300,"flip-commit-us"=13000000,"flip-commit-max-us"=90000,"flip-lock-us"=250}'
        pl, kl = flip_frame(1, T0, 11)
        r = Run(window(T0 - MS, T0 + 30 * MS), kl, pl, reports=[a, b]).measure()['phases']['overall']['report']
        self.assertEqual(r['flips'], 200)
        self.assertAlmostEqual(r['parts']['commit']['mean_us'], 60000.0)
        self.assertEqual(r['parts']['commit']['max_us_since_boot'], 90000)
        self.assertAlmostEqual(r['parts']['lock']['mean_us'], 1.0)

    def test_runqueue_wait_is_clipped_to_the_frame_and_limited_to_the_processes(self):
        p0, k0 = flip_frame(1, T0, 11)
        p1, k1 = flip_frame(2, T0 + 17 * MS, 12)      # frame 2: origin +16 (latch 1) -> latch +33

        def line(tick, name, a1, a2, tid, proc, pid):
            return '%d  1.0  %s  %x  %x  0  0  %x  0(AP) %s(%d)\n' % (tick, name, a1, a2, tid, proc, pid)
        kt = [line(T0, 'MACH_DISPATCH', 0, 0, 0x50, 'WindowServer', 220),
              line(T0 + 1 * MS, 'MACH_DISPATCH', 0, 0, 0x60, 'other', 300),
              # WindowServer 0x50 runnable at +15, on core at +18: 2 ms inside the frame (+16..+18)
              line(T0 + 15 * MS, 'MACH_MKRUNNABLE', 0x50, 0, 0x99, 'kernel_task', 0),
              line(T0 + 18 * MS, 'MACH_SCHED', 0, 0x50, 0x99, 'kernel_task', 0),
              # another process's thread waits 5 ms inside the frame: not counted
              line(T0 + 20 * MS, 'MACH_MKRUNNABLE', 0x60, 0, 0x99, 'kernel_task', 0),
              line(T0 + 25 * MS, 'MACH_STKHANDOFF', 0, 0x60, 0x99, 'kernel_task', 0),
              # WindowServer again, 1 ms, by stack handoff
              line(T0 + 30 * MS, 'MACH_MKRUNNABLE', 0x50, 0, 0x99, 'kernel_task', 0),
              line(T0 + 31 * MS, 'MACH_STKHANDOFF', 0, 0x50, 0x99, 'kernel_task', 0),
              line(T0 + 40 * MS, 'MACH_DISPATCH', 0, 0, 0x99, 'kernel_task', 0)]
        b = Run(window(T0 - MS, T0 + 60 * MS), k0 + k1, p0 + p1, ktrace=kt).measure()
        r = b['phases']['overall']['rows']['3']
        self.assertEqual(r['n'], 1)
        self.assertAlmostEqual(r['median'], 3.0)
        self.assertEqual(b['counts']['frames inside the ktrace'], 1)

    def test_runqueue_from_another_capture_is_not_joined(self):
        p0, k0 = flip_frame(1, T0, 11)
        p1, k1 = flip_frame(2, T0 + 17 * MS, 12)
        kt = ['%d  1.0  MACH_DISPATCH  0  0  0  0  50  0(AP) WindowServer(220)\n' % t for t in (5 * MS, 6 * MS)]
        r = Run(window(T0 - MS, T0 + 60 * MS), k0 + k1, p0 + p1, ktrace=kt).measure()['phases']['overall']['rows']['3']
        self.assertIn('not the same capture', r['not_measured'])

    def test_unclosed_runnable_thread_is_not_measured(self):
        lines = ['100  1.0  MACH_MKRUNNABLE  50  0  0  0  99  0(AP) kernel_task(0)\n',
                 '200  1.0  MACH_DISPATCH  0  0  0  0  50  1(AP) WindowServer(220)\n',
                 '900  1.0  MACH_SCHED  0  50  0  0  99  0(AP) kernel_task(0)\n']
        waits, owner, span, unclosed = fb.read_ktrace(lines)
        self.assertEqual(waits, [])
        self.assertEqual(unclosed, 1)
        self.assertEqual(owner[0x50], ('WindowServer', 220))

    def test_gpu_ticks_wrap_at_valid_bits(self):
        r = {'valid_bits': 8, 'clock_tick': 250, 'clock_ns': 1000, 'period_ns': 2.0}
        self.assertEqual(fb.gpu_host_ns(r, 4), 1000 + 10 * 2.0)   # 250 -> 255 -> 0 .. 4: 10 ticks later


# ---------------------------------------------------------------- slow frames (period 10 ms: --refresh-hz 100)

def sframe(seq, created, latch, extra=None, surface=7):
    """One flip frame (ms from T0): composite created, commit +0.5, sealed +0.6, submit +0.7, fence registered +0.8,
    GPU +0.9 -> +1.0, perform +1.0, fence signalled at the lookup +1.1, flip armed +1.3, latch, complete +0.1.
    extra = (created, commit) of a buffer before the composite that writes another surface."""
    t = lambda ms: T0 + int(round(ms * MS))
    c = 1000 + seq
    plugin = [enc(c, t(created)), p(t(created + 0.5), c, 7), p(t(created + 0.6), c, 1, surface),
              p(t(created + 0.7), c, 8, part=0), p(t(created + 0.8), c, 10, surface, part=0),
              gpu(c, 0, t(created + 0.9), t(created + 1.0))]
    if extra:
        x = 2000 + seq
        plugin = [enc(x, t(extra[0])), p(t(extra[1]), x, 7)] + plugin
    kernel = [k(t(created + 1.0), seq, 1, surface), k(t(created + 1.1), seq, 5, surface, 1),
              k(t(created + 1.3), seq, 8, surface), k(t(latch), seq, 9, surface), k(t(latch + 0.1), seq, 3, surface)]
    return plugin, kernel


def write_cursor_dump(path, ticks, recorded=None):
    """A BSCT v1 dump as `sysctl -b debug.bigsurfxe_cursor_times` writes it (32-byte header, u64 ticks)."""
    hdr = struct.pack('<4s5IQ', b'BSCT', 1, 32, 8, len(ticks), 0, len(ticks) if recorded is None else recorded)
    with open(path, 'wb') as f:
        f.write(hdr + struct.pack('<%dQ' % len(ticks), *ticks))


def slow_run(frames, ktrace=None, workload=None, cursor=None):
    plugin, kernel = [], []
    for pl, kl in frames:
        plugin += pl; kernel += kl
    r = Run(workload or window(T0 - 30 * MS, T0 + 400 * MS), kernel, plugin, ktrace=ktrace)
    if cursor is not None:
        write_cursor_dump(os.path.join(r.dir.name, 'cursor-times.bin'), cursor)
    args = ['measure', r.dir.name, '--label', 't', '--out', r.dir.name, '--refresh-hz', '100', '--slow']
    if r.ktrace:
        args += ['--ktrace', r.ktrace]
    import contextlib
    import io
    with contextlib.redirect_stdout(io.StringIO()):
        fb.main(args)
    with open(os.path.join(r.dir.name, 'slow-t.json')) as f:
        rep = json.load(f)
    with open(os.path.join(r.dir.name, 'slow-t.md')) as f:
        md = f.read()
    r.dir.cleanup()
    return rep, md


# F0 opens the latch chain; F1, F2 on time; F3 spends 8 ms in a buffer before its composite and arms after the
# 30 ms vblank (latch 40: 2 periods); F4 starts one idle vblank after latch 40; F5 starts 11 periods after F4's
# latch (a pause); F6's first buffer is created before F5 latches and it still makes the next slot.
SLOT_FRAMES = [sframe(1, -9, 0), sframe(2, 1, 10), sframe(3, 11, 20), sframe(4, 29.5, 40, extra=(21, 29)),
               sframe(5, 51, 60), sframe(6, 171, 180), sframe(7, 183, 190, extra=(175, 176))]


class SlowFrameTests(unittest.TestCase):
    def test_slots_periods_idle_and_pause(self):
        rep, md = slow_run(SLOT_FRAMES)
        self.assertAlmostEqual(rep['period_ms'], 10.0)
        by = {f['seq']: f for f in rep['frames']}
        self.assertNotIn(1, by)                      # no previous latch
        self.assertEqual([by[s]['periods'] for s in (2, 3, 4, 5, 6, 7)], [1, 1, 2, 1, 1, 1])
        self.assertEqual(by[5]['idle'], 1)
        self.assertEqual(by[5]['origin_kind'], 'vblank')   # the budget's 'idle before the frame'
        self.assertEqual((by[6]['idle'], by[6]['pause']), (0, 11))
        self.assertTrue(by[7]['overlaps_previous'])
        o = rep['phases']['overall']
        self.assertEqual((o['on_time'], o['slow'], o['idle_slots'], o['slow_slots'], o['missed_slots'], o['pauses']),
                         (5, 1, 1, 1, 2, 1))
        self.assertIn('Missed slots 2', md)

    def test_a_pointer_move_the_cursor_plane_served_is_an_on_time_response(self):
        # #763: frame 5 waits one idle slot (latch 40 -> start vblank 50); the input in it is served by a cursor
        # commit, so that slot is not a missed slot and the cursor-aware count includes it.
        wl = window(T0 - 30 * MS, T0 + 400 * MS,
                    [{'event': 'drag_observed', 'iteration': 1, 'input_ticks': [T0 + 45 * MS]}])
        rep, md = slow_run(SLOT_FRAMES, workload=wl, cursor=[T0 + 46 * MS])
        o = rep['phases']['overall']
        self.assertEqual(o['idle_slots'], 1)
        self.assertEqual(o['idle_slots_cursor_served'], 1)
        self.assertEqual(o['missed_slots'], 1)
        self.assertEqual((o['on_time_with_cursor'], o['responses']), (6, 7))
        self.assertEqual(rep['cursor_dump']['samples'], 1)
        self.assertIn('1 idle slot(s) served by the cursor plane (on time).', md)

    def test_cursor_dump_parser(self):
        path = os.path.join(tempfile.mkdtemp(), 'cursor-times.bin')
        write_cursor_dump(path, [10, 20, 30], recorded=5)
        self.assertEqual(fb.read_cursor_times(path), ([10, 20, 30], 5))

    def test_segments_tile_the_slow_frame_and_the_cause_carries_its_slot(self):
        rep, _ = slow_run(SLOT_FRAMES)
        f = next(f for f in rep['frames'] if f['seq'] == 4)
        seg = f['segments']
        want = {'pre.input': 0, 'pre.ws': 1, '4a.cb': 8, '4a.gap': 0.5, '4b': 0.5, '4c': 0.2, '5a': 0.1, '5b': 0.2,
                '6': 0.1, '7': 0.2, '8': 9.2}
        for s, v in want.items():
            self.assertAlmostEqual(seg[s], v, places=6, msg=s)
        self.assertAlmostEqual(f['covered'], 0.0, places=6)
        self.assertEqual(f['cause']['overall']['cause'], '4a.cb')
        self.assertAlmostEqual(f['cause']['overall']['excess']['4a.cb'], 8.0, places=6)   # on-time frames: 0
        top = rep['phases']['overall']['causes'][0]
        self.assertEqual((top['cause'], top['frames'], top['slots']), ('4a.cb', 1, 1))
        self.assertAlmostEqual(top['share_of_missed'], 0.5)

    def test_threads_inside_the_frame_split_by_core_type_and_the_main_thread_wake(self):
        def line(ms, name, a1, a2, tid, cpu, proc, pid):
            return '%d  1.0  %s  %x  %x  0  0  %x  %d(AP) %s(%d)\n' % (T0 + int(ms * MS), name, a1, a2, tid, cpu, proc, pid)
        kt = [line(-25, 'MACH_DISPATCH', 0, 0, 0x99, 1, 'kernel_task', 0),
              line(-25, 'MACH_DISPATCH', 0, 0, 0x99, 5, 'kernel_task', 0),
              line(-20, 'MACH_SCHED', 0, 0x99, 0x99, 1, 'kernel_task', 0),   # each CPU's first switch opens it
              line(-20, 'MACH_SCHED', 0, 0x99, 0x99, 5, 'kernel_task', 0),
              # F4 (start vblank 20): WindowServer 0x50 runnable at 20.2, on E core 5 at 20.5 until 24.5, then on
              # P core 1 from 25 to 27
              line(20.2, 'MACH_MKRUNNABLE', 0x50, 0x2f, 0x99, 1, 'kernel_task', 0),
              line(20.5, 'MACH_SCHED', 0, 0x50, 0x99, 5, 'kernel_task', 0),
              line(24.5, 'MACH_SCHED', 0, 0x99, 0x50, 5, 'WindowServer', 220),
              line(25, 'MACH_SCHED', 0, 0x50, 0x99, 1, 'kernel_task', 0),
              line(27, 'MACH_SCHED', 0, 0x99, 0x50, 1, 'WindowServer', 220),
              line(390, 'MACH_DISPATCH', 0, 0, 0x99, 1, 'kernel_task', 0)]
        rep, md = slow_run(SLOT_FRAMES, ktrace=kt)
        self.assertEqual(rep['main_ws_thread'], '50')
        f = next(f for f in rep['frames'] if f['seq'] == 4)
        th = f['threads']['50']
        self.assertAlmostEqual(th['run_e'], 4.0); self.assertAlmostEqual(th['run_p'], 2.0)
        self.assertAlmostEqual(th['wait'], 0.3); self.assertAlmostEqual(th['wait_e'], 0.3)
        self.assertAlmostEqual(f['segments']['pre.wake'], 0.5)
        self.assertAlmostEqual(f['segments']['pre.ws'], 0.5)
        self.assertIn('WindowServer main 50', md)

    def test_union_of_spans_is_clipped_to_the_window(self):
        # overlapping spans count once; spans wholly before or after the window count nothing
        self.assertEqual(fb.union_len([(0, 4), (2, 6), (8, 9), (-5, -1), (12, 20)], 1, 10), 6)

    def test_existing_budget_is_unchanged_by_the_slow_report(self):
        plugin, kernel = [], []
        for pl, kl in SLOT_FRAMES:
            plugin += pl; kernel += kl
        a = Run(window(T0 - 30 * MS, T0 + 400 * MS), kernel, plugin).measure()
        rep_dir = Run(window(T0 - 30 * MS, T0 + 400 * MS), kernel, plugin)
        import contextlib
        import io
        with contextlib.redirect_stdout(io.StringIO()):
            fb.main(['measure', rep_dir.dir.name, '--label', 't', '--out', rep_dir.dir.name, '--slow'])
        with open(os.path.join(rep_dir.dir.name, 'budget-t.json')) as f:
            b = json.load(f)
        rep_dir.dir.cleanup()
        self.assertEqual(a['phases'], b['phases'])
        self.assertEqual(a['counts'], b['counts'])



class EarlySubmitTests(unittest.TestCase):
    def test_part_submitted_before_commit_and_gpu_union(self):
        # #123 early submit: the composite's writing part (0) was submitted (P8) before the commit (P7); a later
        # part (1) follows the commit. 4c is 0, 5a is P8 -> P10 of the writing part, 6g the union of both parts.
        t = lambda ms: T0 + int(ms * MS)
        plugin = [enc(11, t(0)), p(t(0.5), 11, 8, part=0), p(t(0.6), 11, 10, 7, part=0), p(t(1), 11, 7),
                  p(t(1.1), 11, 1, 7), p(t(1.5), 11, 8, part=1), gpu(11, 0, t(0.7), t(2.0)), gpu(11, 1, t(1.6), t(3.2))]
        _, kernel = flip_frame(1, T0, 11)
        r = Run(window(T0 - MS, T0 + 30 * MS), kernel, plugin).measure()['phases']['overall']['rows']
        self.assertAlmostEqual(r['4c']['median'], 0.0)
        self.assertAlmostEqual(r['5a']['median'], 0.1)
        self.assertAlmostEqual(r['6g']['median'], 2.5)


def kt(tick, name, a1, a2, tid, proc, pid, cpu=0):
    return '%d  1.0  %s  %x  %x  0  0  %x  %d(AP) %s(%d)\n' % (tick, name, a1, a2, tid, cpu, proc, pid)


class InputChainTests(unittest.TestCase):
    def test_rows_1_and_2_follow_the_wake_chain_across_cpus(self):
        p0, k0 = flip_frame(1, T0, 11)
        p1, k1 = flip_frame(2, T0 + 20 * MS, 12)     # first buffer +20, latch +36
        p2, k2 = flip_frame(3, T0 + 40 * MS, 13)     # first buffer +40, latch +56
        wl = window(T0 - MS, T0 + 80 * MS, [marker('drag_start', T0 - MS), marker('drag_end', T0 + 80 * MS),
                                            {'event': 'drag_observed', 'iteration': 1,
                                             'input_ticks': [T0 + 18 * MS, T0 + 38 * MS]}])
        t = lambda ms: T0 + int(ms * MS)
        lines = [kt(T0, 'MACH_DISPATCH', 0, 0, 0x99, 'kernel_task', 0),
                 kt(t(17), 'MACH_MKRUNNABLE', 0x51, 0, 0x10, 'BigSurfGUI', 400),      # before the input: ignored
                 kt(t(18.2), 'MACH_MKRUNNABLE', 0x50, 0, 0x10, 'BigSurfGUI', 400, cpu=0),
                 kt(t(18.7), 'MACH_SCHED', 0, 0x50, 0x99, 'kernel_task', 0, cpu=1),   # row 1: 18 -> 18.7
                 kt(t(19), 'MACH_MKRUNNABLE', 0x70, 0, 0x50, 'WindowServer', 220, cpu=1),
                 kt(t(19.4), 'MACH_STKHANDOFF', 0, 0x70, 0x98, 'kernel_task', 0, cpu=2),
                 kt(t(20.5), 'MACH_MKRUNNABLE', 0x52, 0, 0x60, 'other', 500, cpu=3),
                 kt(t(21), 'MACH_MKRUNNABLE', 0x51, 0, 0x70, 'TextEdit', 300, cpu=2),  # row 2: 18.7 -> 21
                 kt(t(22), 'MACH_SCHED', 0, 0x51, 0x99, 'kernel_task', 0, cpu=3),
                 kt(t(22.1), 'MACH_DISPATCH', 0, 0, 0x51, 'WindowServer', 220, cpu=3),
                 # frame 3: WindowServer takes the input and never wakes the app
                 kt(t(38.1), 'MACH_MKRUNNABLE', 0x50, 0, 0x10, 'BigSurfGUI', 400, cpu=0),
                 kt(t(38.3), 'MACH_SCHED', 0, 0x50, 0x99, 'kernel_task', 0, cpu=2),
                 kt(t(70), 'MACH_DISPATCH', 0, 0, 0x99, 'kernel_task', 0)]
        b = Run(wl, k0 + k1 + k2, p0 + p1 + p2, ktrace=lines).measure()
        r = b['phases']['drag']['rows']
        self.assertEqual(r['1']['n'], 2)
        self.assertAlmostEqual(r['1']['max'], 0.7)
        self.assertAlmostEqual(r['1']['median'], 0.5)    # (0.3 + 0.7) / 2
        self.assertEqual(r['2']['n'], 1)
        self.assertAlmostEqual(r['2']['median'], 2.3)


def flip_dump(samples, recorded=None):
    import struct
    head = struct.pack('<4s5IQ', b'BSXF', 1, 32, 32, len(samples), 0, len(samples) if recorded is None else recorded)
    return head + b''.join(struct.pack('<QII8H', tick, seq, total, *parts) for tick, seq, total, parts in samples)


class FlipSampleTests(unittest.TestCase):
    def test_medians_per_phase_and_a_ring_that_lost_the_phase_start(self):
        p0, k0 = flip_frame(1, T0, 11)
        wl = window(T0 - MS, T0 + 60 * MS, [marker('drag_start', T0 + 10 * MS), marker('drag_end', T0 + 30 * MS)])
        # four flips in the drag (check 100, 300, 200, 900 us), one before it, one after the workload
        sm = [(T0 + 5 * MS, 1, 50, (0, 40, 0, 0, 0, 0, 0, 0))]
        sm += [(T0 + (12 + i) * MS, 2 + i, c + 20, (1, c, 2, 3, 0, 0, 0, 4)) for i, c in enumerate((100, 300, 200, 900))]
        sm += [(T0 + 70 * MS, 9, 7000, (0, 7000, 0, 0, 0, 0, 0, 0))]
        run = Run(wl, k0, p0)
        path = os.path.join(run.dir.name, 'flips.bin')
        with open(path, 'wb') as f:
            f.write(flip_dump(sm))
        b = run.measure()
        d = b['phases']['drag']['flips']
        self.assertEqual(d['flips'], 4)
        self.assertAlmostEqual(d['parts']['check']['median'], 0.25)
        self.assertAlmostEqual(d['parts']['check']['max'], 0.9)
        self.assertAlmostEqual(d['total']['median'], 0.27)
        self.assertEqual(b['phases']['overall']['flips']['flips'], 5)
        self.assertNotIn('overwritten', d)
        # the same samples from a ring that recorded more: the oldest kept (+5) is after the workload start, before
        # the drag's
        run = Run(wl, k0, p0)
        path = os.path.join(run.dir.name, 'x.bin')
        with open(path, 'wb') as f:
            f.write(flip_dump(sm, recorded=9000))
        b = run.measure(['--flips', path])
        self.assertIn('overwritten', b['phases']['overall']['flips'])
        self.assertNotIn('overwritten', b['phases']['drag']['flips'])


class VrrTests(unittest.TestCase):
    """#840 VRR8: latch spacing against [1/MAX, 1/MIN] and on time without a fixed grid; the what-if gain."""
    MIN, MAX = 1e9 / 120, 1e9 / 30   # 8.333 ms, 33.333 ms
    PUSH = 0.3 * MS

    def pipe(self, rows, surfaces=(7, 8)):
        """(seq, flip request, latch) rows of one pipe through read_pipe's own line forms."""
        lines = []
        for i, (seq, arm, latch) in enumerate(rows):
            s = surfaces[i % len(surfaces)]
            lines += [k(arm - MS, seq, 1, s), k(arm, seq, 8, s), k(latch, seq, 9, s)]
        return lines

    def test_vrr_latch_follows_the_request_inside_the_range(self):
        L = lambda arm: fb.vrr_latch(T0 + arm, T0, self.MIN, self.MAX, self.PUSH) - T0
        self.assertAlmostEqual(L(2 * MS), self.MIN)                  # early request: the 120 Hz floor
        self.assertAlmostEqual(L(11 * MS), 11.3 * MS)                # late request: request + push, no grid
        self.assertAlmostEqual(L(45 * MS), 45.3 * MS)                # inside the repeat frame begun at 33.3 ms
        self.assertAlmostEqual(L(34 * MS), self.MAX + self.MIN, delta=1)   # the repeat frame's own 1/MAX floor

    def test_non_grid_latches_on_time_and_late(self):
        # latches at 8.4, 19.7, 31.0 (each 0.3 ms after its request) and 45.0 (requested 41.0: 3.7 ms late)
        rows = [(1, T0 - 2 * MS, T0), (2, T0 + 2 * MS, T0 + int(8.4 * MS)), (3, T0 + int(19.4 * MS), T0 + int(19.7 * MS)),
                (4, T0 + int(30.7 * MS), T0 + 31 * MS), (5, T0 + 41 * MS, T0 + 45 * MS)]
        tx, _, _ = fb.read_pipe(self.pipe(rows))
        (chain,) = fb.pipe_chains(tx)
        self.assertEqual([x[2] for x in chain], [r[2] for r in rows])
        r = fb.vrr_frames(chain, self.MIN, self.MAX, 0.5 * MS, self.PUSH)
        self.assertEqual((r['frames'], r['on_time'], r['late']), (4, 3, 1))
        self.assertAlmostEqual(r['late_delay_ms']['max'], 3.7, places=6)
        s = fb.vrr_spacing([x[2] for x in chain], self.MIN, self.MAX, 0.05 * MS)
        self.assertEqual((s['intervals'], s['short'], s['in_range'], s['held']), (4, 0, 4, 0))
        # a 4 ms interval breaks the 120 Hz floor; a 70 ms one holds the frame through two repeats
        s = fb.vrr_spacing([T0, T0 + 4 * MS, T0 + 74 * MS], self.MIN, self.MAX, 0.05 * MS)
        self.assertEqual((s['short'], s['in_range'], s['held'], s['repeats']), (1, 0, 1, 2))

    def test_what_if_gain_of_a_fixed_grid_trace(self):
        P = 8.333 * MS
        g = lambda n: T0 + int(n * P)
        # grid latches; frames 2 and 3 requested 1 and 6 ms after their previous latch (inside 1/MAX: VRR latches
        # them no sooner), frame 4 requested 2 ms after the slot that followed its previous latch (late, latched
        # on the next vblank: gain = 8.333 - 2 - 0.3 ms)
        rows = [(1, g(0) - MS, g(1)), (2, g(1) + MS, g(2)), (3, g(2) + 6 * MS, g(3)), (4, g(4) + 2 * MS, g(5))]
        tx, _, _ = fb.read_pipe(self.pipe(rows))
        (chain,) = fb.pipe_chains(tx)
        r = fb.vrr_whatif(chain, P, self.MIN, self.MAX, self.PUSH)
        gains = [x[0] / MS for x in r['rows']]
        self.assertAlmostEqual(gains[0], (P - self.MIN) / MS, places=3)
        self.assertAlmostEqual(gains[1], (P - self.MIN) / MS, places=3)
        self.assertAlmostEqual(gains[2], (P - 2 * MS - self.PUSH) / MS, places=3)
        self.assertEqual(r['late'], 1)
        self.assertAlmostEqual(r['late_gain_ms']['median'], (P - 2.3 * MS) / MS, places=3)

    def test_pipes_split_by_surface_across_seq_gaps(self):
        a = [(10, T0, T0 + 9 * MS), (11, T0 + 10 * MS, T0 + 17 * MS), (20, T0 + 30 * MS, T0 + 34 * MS)]
        b = [(9, T0 + MS, T0 + 8 * MS), (10, T0 + 12 * MS, T0 + 25 * MS)]
        tx, _, _ = fb.read_pipe(self.pipe(a) + self.pipe(b, surfaces=(5, 6)))
        chains = fb.pipe_chains(tx)
        self.assertEqual(sorted(len(c) for c in chains), [2, 3])
        self.assertEqual(sorted([x[2] for x in c] for c in chains),
                         sorted([[r[2] for r in a], [r[2] for r in b]]))


class StallTests(unittest.TestCase):
    def test_stalls_are_owned_rows_or_waiting_inputs_not_idle_buffers(self):
        f_idle = {'seq': 1, 'k1': 1000 * MS, 'origin': 0, 'origin_kind': 'latch', 'latch': 1010 * MS,
                  'frame': 1010.0, 'stages': {'4a': 900.0, '8': 5.0}, 'unattributed': 100.0}
        f_stall = {'seq': 2, 'k1': 2000 * MS, 'origin': 1990 * MS, 'origin_kind': 'latch', 'latch': 2620 * MS,
                   'frame': 630.0, 'stages': {'4b': 1.0, '6': 600.0, '8': 20.0}, 'unattributed': 9.0}
        lat = [1010 * MS, 2620 * MS, 3000 * MS, 5000 * MS, 5005 * MS, 8000 * MS]
        ins = [2500 * MS,              # inside the listed stall's frame: covered
               3100 * MS,              # waits 1900 ms for the latch at 5000: a stall
               5001 * MS]              # waits 4 ms
        r = fb.find_stalls([f_idle, f_stall], ins, lat, [('overall', 0, 9000 * MS)])
        frames = [s for s in r['stalls'] if s['kind'] == 'frame']
        gaps = [s for s in r['stalls'] if s['kind'] == 'gap']
        self.assertEqual([s['seq'] for s in frames], [2])
        self.assertEqual(frames[0]['stage'], '6')
        self.assertEqual(len(gaps), 1)
        self.assertAlmostEqual(gaps[0]['gap_ms'], 1900.0)
        self.assertEqual(r['pauses_without_input'], 1)   # only 5005 -> 8000 has no input



def sample_text(main_leaf_module, main_leaf, idle=False):
    """A `/usr/bin/sample` call graph: a worker thread first, then the main thread."""
    leaf = ('    +         ! 900 mach_msg2_trap  (in libsystem_kernel.dylib) + 10  [0x7ff8]\n' if idle else
            '    +         ! 700 %s  (in %s) + 64  [0x1]\n'
            '    +         ! : 690 __psynch_cvwait  (in libsystem_kernel.dylib) + 10  [0x2]\n'
            '    +         ! 200 CGXUpdateDisplay  (in SkyLight) + 12  [0x3]\n' % (main_leaf, main_leaf_module))
    return ('Analysis of sampling WindowServer (pid 151) every 1 millisecond\n\nCall graph:\n'
            '    900 Thread_2001   DispatchQueue_9: com.apple.root.default-qos\n'
            '    + 900 start_wqthread  (in libsystem_pthread.dylib) + 15  [0x7ff9]\n'
            '    900 Thread_1999   DispatchQueue_1: com.apple.main-thread  (serial)\n'
            '    + 900 start  (in dyld) + 1903  [0x7ff0]\n'
            '    +   900 SLSWindowServerMain  (in SkyLight) + 64  [0x7ff1]\n'
            '    +     900 run_one_server_pass  (in SkyLight) + 893  [0x7ff2]\n'
            '    +       900 CGXRunOneServicesPass  (in SkyLight) + 551  [0x7ff3]\n'
            + leaf +
            '\nTotal number in stack (recursive counted multiple times):\n')


def tree_sample(nodes, total):
    """A `/usr/bin/sample` call graph with a worker thread first, then WindowServer's main thread (named as macOS 26
    names it) holding `nodes`: (depth, count, function, module), root first."""
    body = ''.join('    +%s %d %s  (in %s) + 1  [0x1]\n' % ('  ' * (d + 1), n, f, m) for d, n, f, m in nodes)
    return ('Analysis of sampling WindowServer (pid 214) every 1 millisecond\n\nCall graph:\n'
            '    %d Thread_2874: com.apple.coreanimation.render-server\n'
            '    + %d start_wqthread  (in libsystem_pthread.dylib) + 15  [0x7ff9]\n'
            '    %d Thread_968: ws_main_thread\n%s'
            '\nTotal number in stack (recursive counted multiple times):\n' % (total, total, total, body))


LOOP = [(0, 0, 'start', 'dyld'), (1, 0, 'SLXServer', 'SkyLight'), (2, 0, 'server_loop', 'SkyLight')]


def ws_sample(branches, total):
    """server_loop holding `total` samples, then `branches` (depth from 3 on)."""
    return tree_sample([(d, total, f, m) for d, _, f, m in LOOP] + branches, total)


# run Z7 cap-1794737351-257 (forced, panel flipping): 202 of 701 waiting in the run loop, 422 drawing, and the
# heaviest path ends in a 1-sample plugin call
Z7_FORCED = ws_sample([(3, 202, 'CGXRunOneServicesPass', 'SkyLight'), (4, 202, 'mach_msg', 'libsystem_kernel.dylib'),
                       (5, 202, 'mach_msg2_trap', 'libsystem_kernel.dylib'),
                       (3, 422, 'CGXRunOneServicesPass', 'SkyLight'), (4, 402, 'CGXUpdateDisplay', 'SkyLight'),
                       (5, 237, 'WS::Updater::UpdateDisplays()', 'SkyLight'),
                       (6, 137, 'CA::OGL::Renderer::render()', 'QuartzCore'),
                       (7, 3, 'CA::OGL::MetalContext::draw()', 'QuartzCore'),
                       (8, 1, '-[BigSurfMTLRenderCommandEncoder setFragmentTexture:atIndex:]', 'BigSurfMTLDriver'),
                       (5, 165, 'WS::Updater::prepare_coreanimation()', 'SkyLight'),
                       (3, 77, 'CGXRunOneEventPass', 'SkyLight')], 701)
# run Z7 cap-1794737351-101 (the 14.65 s gap): every sample in the plugin's shader translation under CA's draw
Z7_TRANSLATE = ws_sample([(3, 721, 'CGXRunOneServicesPass', 'SkyLight'), (4, 721, 'CGXUpdateDisplay', 'SkyLight'),
                          (5, 721, 'CA::OGL::MetalContext::create_fragment_shader()', 'QuartzCore'),
                          (6, 721, '-[BigSurfMTLLibrary newFunctionWithName:constantValues:error:]', 'BigSurfMTLDriver'),
                          (7, 721, 'nvmtl_translate_with_fc', 'BigSurfMTLDriver'),
                          (8, 721, 'metal2vulkan::translate_native_no_retry::hc36c1f7c5b8c105d',
                           'libnvmtl_translate.dylib'),
                          (9, 373, 'metal2vulkan::native::emitter::Emitter::emit_inner::he5b8c5e0dd242761',
                           'libnvmtl_translate.dylib'),
                          (10, 185, 'metal2vulkan::native::cfg::blocks::lower_switches::h82a8b60e92853ef6',
                           'libnvmtl_translate.dylib'),
                          (9, 348, 'metal2vulkan::native::ir::parse::h0000000000000000', 'libnvmtl_translate.dylib')],
                         721)
# run Z7 cap-1794765783-1 (login): WindowServer still in WSInitialize, waiting for the registry to go quiet
Z7_STARTING = ws_sample([(3, 878, 'WSInitialize', 'SkyLight'), (4, 878, '__WSWaitForIOKitReady_block_invoke', 'SkyLight'),
                         (5, 878, 'io_service_wait_quiet', 'IOKit'), (6, 878, 'mach_msg2_trap', 'libsystem_kernel.dylib')],
                        878)
# the main thread blocked on a plugin semaphore: a wait, but not in the run loop
PLUGIN_WAIT = ws_sample([(3, 900, 'CGXRunOneServicesPass', 'SkyLight'),
                         (4, 900, '-[BigSurfMTLCommandBuffer waitUntilScheduled]', 'BigSurfMTLDriver'),
                         (5, 900, '__psynch_cvwait', 'libsystem_kernel.dylib')], 900)


def flips_bin(n):
    """A BSXF v1 dump header for n samples (bsxe_display_xnu.cpp FlipDump), then the samples."""
    import struct
    return b'BSXF' + struct.pack('<5IQ', 1, 32, 32, n, 0, n) + bytes(32 * n)


def stall_line(t, kind, **kv):
    return 'BSSTALL v1 t=%.3f %s %s\n' % (t, kind, ' '.join('%s=%s' % x for x in kv.items()))


class EverydayStallTests(unittest.TestCase):
    def test_sample_main_thread_heaviest_path(self):
        total, path = fb.sample_main_path(sample_text('BigSurfMTLDriver', 'BigSurfMTLCommandQueue::submit'))
        self.assertEqual(total, 900)
        self.assertEqual([f for _, f, _ in path], ['start', 'SLSWindowServerMain', 'run_one_server_pass',
                                                   'CGXRunOneServicesPass', 'BigSurfMTLCommandQueue::submit',
                                                   '__psynch_cvwait'])
        self.assertEqual(fb.classify_sample(total, path)['stage'], '4c-6 (Metal plugin)')
        self.assertTrue(fb.classify_sample(*fb.sample_main_path(sample_text('', '', idle=True)))['stage']
                        .startswith('WindowServer idle'))
        busy = fb.classify_sample(*fb.sample_main_path(sample_text('SkyLight', 'CGXCompositeDisplay')))
        self.assertEqual((busy['stage'], busy['frame']), ('WindowServer waiting (4a)', 'CGXCompositeDisplay'))

    def test_attribution_needs_half_the_samples(self):
        # run Z7's forced capture: the heaviest path ends in a 1-sample plugin call; it names no call
        r = fb.classify_sample(*fb.sample_main_path(Z7_FORCED), waiting=fb.sample_main_waiting(Z7_FORCED))
        self.assertEqual((r['stage'], r['frame'], r['waiting']),
                         ('WindowServer not blocked (no call holds half the samples)', 'CGXUpdateDisplay', 0.288))
        # the 14.65 s gap: held in the plugin's shader translation, a 4b row (inside the composite encode)
        r = fb.classify_sample(*fb.sample_main_path(Z7_TRANSLATE), waiting=fb.sample_main_waiting(Z7_TRANSLATE))
        self.assertEqual((r['stage'], r['frame'], r['entry'], r['share'], r['waiting']),
                         ('4b (Metal plugin, composite encode)', 'metal2vulkan::native::emitter::Emitter::emit_inner',
                          '-[BigSurfMTLLibrary newFunctionWithName:constantValues:error:]', 0.517, 0.0))
        r = fb.classify_sample(*fb.sample_main_path(Z7_STARTING), waiting=fb.sample_main_waiting(Z7_STARTING))
        self.assertEqual((r['stage'], r['frame']),
                         ('WindowServer starting (before its first frame)', 'io_service_wait_quiet'))
        # a wait under a plugin call is the thread blocked there, not idle: the wait does not count as run-loop time
        self.assertEqual(fb.sample_main_waiting(PLUGIN_WAIT), 0)
        r = fb.classify_sample(*fb.sample_main_path(PLUGIN_WAIT), waiting=0)
        self.assertEqual((r['stage'], r['frame']), ('4c-6 (Metal plugin)', '-[BigSurfMTLCommandBuffer waitUntilScheduled]'))
        self.assertEqual(fb.sample_main_waiting(sample_text('', '', idle=True)), 900)

    def test_external_display_rows_and_old_capture_names(self):
        # run Z7: an external display attached (displays=2), recorder 002 (no run=, cap-<start>-<id>) and 003 rows
        B = 'CCCC3333-0000'
        start = dict(pid=30, boot=B, boottime=1000, numer=1, denom=1, now=5 * 10**9, threshold_ms=500)
        gap = lambda gid, t, cap, **kv: [
            stall_line(1000 + t, 'trigger', id=gid, now=(t + 0.6) * 10**9, input=t * 10**9, newest=(t + 0.3) * 10**9,
                       inputs=4, capture=cap),
            stall_line(1001 + t, 'gap', id=gid, input=t * 10**9, newest=int((t + 0.3) * 10**9), inputs=4,
                       end=int((t + 1) * 10**9), end_total_us=60, gap_ms='1000.000', lost=0, triggered=1, how='flip',
                       power=4, displays=2, **kv)]
        old = ([stall_line(1005, 'start', **start),
                stall_line(1006, 'flips', state='available', now=6 * 10**9, recorded=0)]
               + gap(1, 7, 'cap-1005-1'))   # 002 at boot: the ring readable but empty
        new = ([stall_line(1100, 'start', **dict(start, pid=31, run=1100)),
                stall_line(1100, 'flips', state='available', now=100 * 10**9, recorded=500),
                stall_line(1100, 'console', now=100 * 10**9, uid=501)]
               + gap(101, 200, 'cap-1100-101')    # WindowServer held in the plugin: a stall whatever the displays
               + gap(238, 300, 'cap-1100-238')    # WindowServer not blocked: input drawn on the other display
               + gap(240, 400, 'none(budget)')    # no capture
               + gap(250, 500, 'cap-1100-250')[:1])   # captured, the recorder stopped before its gap line
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log').write_text(''.join(old + new))
            for n, text, flips in (('cap-1005-1', Z7_STARTING, 0), ('cap-1100-101', Z7_TRANSLATE, 8192),
                                   ('cap-1100-238', Z7_FORCED, 8192), ('cap-1100-250', Z7_FORCED, 8192)):
                cap = Path(d, n); cap.mkdir()
                (cap / 'ws.sample').write_text(text)
                (cap / 'flips.bin').write_bytes(flips_bin(flips))
            # run Z7's ring: field names, zero fields and boot self-tests are no anomaly; a failed step is
            Path(d, 'cap-1100-101', 'xe-log.txt').write_text(
                'BigSurfXe: v1 seq=2 t_ms=0 stage=0 ev=step rc=0 what=gpu-power level=0 reason=default\n'
                'BigSurfXe: v1 seq=5 t_ms=36756 stage=1 ev=step rc=0 what=wedged-mode wanted=1 mode=1\n'
                'BigSurfXe: v1 seq=14 t_ms=36808 stage=1 ev=step rc=1 test=sched-timeout class=lost-wakeup req=1\n'
                'BigSurfXe: v1 seq=68 t_ms=41054 stage=3 ev=step rc=0 what=guc gt=0 wedged=0\n'
                'BigSurfXe: v1 seq=84 t_ms=41349 stage=4 ev=step rc=0 what=migrate-clear timed-out=0 fence-err=0 err=0\n'
                'BigSurfXe: v1 seq=141 t_ms=43831 stage=0 ev=step rc=-70 what=kms-mode slot=1 index=0 kind=none\n')
            Path(d, 'cap-999-9').mkdir()
            st = fb.everyday_stalls(d)
            self.assertEqual((st['stalls'][0]['xe_log']['lines'], st['stalls'][0]['xe_log']['anomalies']), (6, 1))
            self.assertEqual([(s['row'], s['stage'], s['displays']) for s in st['stalls']],
                             [('1100-101', '4b (Metal plugin, composite encode)', 2)])
            self.assertEqual([(s['row'], s['why'], s.get('capture')) for s in st['not_counted']],
                             [('1005-1', 'before the first frame (display bring-up)', 'cap-1005-1'),
                              ('1100-238', 'internal panel idle, external active: not measurable (2 displays)',
                               'cap-1100-238'),
                              ('1100-240', 'internal panel idle, external active: not measurable (2 displays)',
                               'none(budget)'),
                              ('1100-250', 'no gap line (the recorder stopped with it open)', 'cap-1100-250')])
            self.assertEqual(st['not_counted'][0]['flips'], {'samples': 0, 'recorded': 0})
            self.assertEqual(st['captures_without_row'], ['cap-999-9'])
            md = '\n'.join(fb.everyday_markdown(st))
            self.assertIn('- row 1100-101, boot CCCC3333, uptime 200.0 s (login): 1000.0 ms, 4 inputs, stage 4b '
                          '(Metal plugin, composite encode); WindowServer main thread at '
                          'metal2vulkan::native::emitter::Emitter::emit_inner; Xe log ring 6 lines, 1 anomalies; '
                          '2 displays (WindowServer held: none could update)', md)
            self.assertIn('- not counted row 1100-238, boot CCCC3333, uptime 300.0 s: 1000.0 ms, 4 inputs: internal '
                          'panel idle, external active: not measurable (2 displays); main thread: WindowServer not '
                          'blocked (no call holds half the samples) at CGXUpdateDisplay', md)
            self.assertIn('- captures without a row: cap-999-9', md)

    def test_row_counts_waiting_inputs_and_attributes_them(self):
        B = 'AAAA1111-0000'
        start = dict(pid=10, boot=B, boottime=1000, numer=1, denom=1, now=5 * 10**9, threshold_ms=500)
        log1 = [stall_line(1005, 'start', **start),
                stall_line(1006, 'flips', state='available', now=6 * 10**9, recorded=10),
                stall_line(1006, 'console', now=6 * 10**9, uid=0),
                # before login: a stall with a capture whose sample is in the plugin
                stall_line(1010, 'open', id=1, input=10 * 10**9, power=4, displays=1),
                stall_line(1010.6, 'trigger', id=1, now=10_600_000_000, input=10 * 10**9, newest=10_300_000_000,
                           inputs=4, capture='cap-1005-1'),
                stall_line(1011, 'gap', id=1, input=10 * 10**9, newest=10_300_000_000, inputs=4, end=10_850_000_000,
                           end_total_us=300, gap_ms='850.000', lost=0, triggered=1, how='flip'),
                stall_line(1030, 'console', now=30 * 10**9, uid=501)]
        log0 = [stall_line(1031, 'start', rotated=1, **start),
                # login phase: the closing flip's commit took 600 ms -> row 7
                stall_line(1040, 'open', id=2, input=40 * 10**9, power=4, displays=1),
                stall_line(1041, 'gap', id=2, input=40 * 10**9, newest=40_400_000_000, inputs=3, end=40_700_000_000,
                           end_total_us=600000, gap_ms='700.000', lost=0, triggered=1, how='flip'),
                # not stalls: a single key, display wake, external display, ring restart
                stall_line(1200, 'open', id=3, input=200 * 10**9, power=4, displays=1),
                stall_line(1203, 'gap', id=3, input=200 * 10**9, newest=200 * 10**9, inputs=1, end=203 * 10**9,
                           end_total_us=100, gap_ms='3000.000', lost=0, triggered=0, how='flip'),
                stall_line(1301, 'gap', id=4, input=300 * 10**9, newest=300_500_000_000, inputs=5, end=301 * 10**9,
                           end_total_us=100, gap_ms='1000.000', lost=0, triggered=1, how='flip', power=1, displays=1),
                stall_line(1401, 'gap', id=5, input=400 * 10**9, newest=400_500_000_000, inputs=5, end=401 * 10**9,
                           end_total_us=100, gap_ms='1000.000', lost=0, triggered=1, how='flip', power=4, displays=2),
                stall_line(1500, 'gap', id=6, input=500 * 10**9, newest=500_500_000_000, inputs=5, end=501 * 10**9,
                           end_total_us=0, gap_ms='1000.000', lost=0, triggered=1, how='reset'),
                stall_line(1600, 'tally', now=600 * 10**9, lost=3, resets=1),
                # the recorder restarted in the same boot (new pid); session phase
                stall_line(1700, 'start', **dict(start, pid=11)),
                stall_line(1700, 'flips', state='available', now=700 * 10**9, recorded=3),
                # a run that never read the flip ring covers nothing
                stall_line(1800, 'open', id=1, input=800 * 10**9, power=4, displays=1),
                stall_line(1801, 'gap', id=1, input=800 * 10**9, newest=800_200_000_000, inputs=2, end=800_600_000_000,
                           end_total_us=200, gap_ms='600.000', lost=0, triggered=1, how='flip'),
                stall_line(1805, 'tally', now=805 * 10**9, lost=0, resets=0, exit=1),
                stall_line(1900, 'start', **dict(start, pid=12)),
                stall_line(1900, 'flips', state='unavailable', now=900 * 10**9, recorded=0),
                stall_line(5500, 'tally', now=4500 * 10**9, lost=0, resets=0, exit=1)]
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log.1').write_text(''.join(log1))
            Path(d, 'stall.log').write_text(''.join(log0))
            cap = Path(d, 'cap-1005-1'); cap.mkdir()
            (cap / 'ws.sample').write_text(sample_text('BigSurfMTLDriver', 'BigSurfMTLCommandQueue::submit'))
            (cap / 'xe-log.txt').write_text('BigSurfXe: v1 gt0 ok\nBigSurfXe: v1 TDR seq 26 trying reset\n')
            st = fb.everyday_stalls(d)
            self.assertEqual([(s['phases'], s['gap_ms'], s['stage']) for s in st['stalls']],
                             [(['before login'], 850.0, '4c-6 (Metal plugin)'), (['login'], 700.0, '7 (flip commit)'),
                              (['session'], 600.0, 'not captured')])
            self.assertEqual(st['stalls'][0]['xe_log'], {'lines': 2, 'anomalies': 1,
                                                         'first': ['BigSurfXe: v1 TDR seq 26 trying reset']})
            self.assertEqual(st['excluded'], {'input without redraw': 1, 'display waking': 1, 'flip ring restarted': 1,
                                              'internal panel idle, external active: not measurable': 1})
            c = st['coverage']
            self.assertEqual((c['runs'], c['boots'], c['logins'], c['from_boot_s'], c['flip_lost'], c['flip_resets'],
                              c['runs_without_flips']), (3, 1, 1, [5.0, 700.0, 900.0], 3, 1, 1))
            self.assertAlmostEqual(c['hours'], (1600 - 1006 + 1805 - 1700) / 3600, places=2)
            self.assertIn('| 3 over 500 ms in 0.2 h, 1 boots, 1 logins |', fb.everyday_row(st))
            # a higher threshold drops the shorter ones
            self.assertEqual(len(fb.everyday_stalls(d, threshold_ms=800)['stalls']), 1)

    def test_coverage_spans_a_wall_clock_step(self):
        # #720 (run R1): the wall clock steps back 8 h after the first flip dump; coverage follows the mach ticks
        # (timebase 125/3), the last tick being a gap line's end= when that is newer than every now=
        start = dict(pid=40, boot='DDDD4444-0000', boottime=30000, numer=125, denom=3, now=24 * 10**8,
                     threshold_ms=500)
        tk = lambda s: int(s * 1e9 * 3 / 125)
        log = [stall_line(30100, 'start', **start),
               stall_line(30101, 'flips', state='available', now=tk(101), recorded=0),
               stall_line(1300, 'console', now=tk(130), uid=501),
               stall_line(1600, 'tally', now=tk(400), lost=0, resets=0),
               stall_line(1900, 'gap', id=1, input=tk(699), newest=tk(699), inputs=1, end=tk(700), gap_ms=1000.0,
                          how='flip', power=4, displays=1)]
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log').write_text(''.join(log))
            c = fb.everyday_stalls(d)['coverage']
            self.assertAlmostEqual(c['hours'], (700 - 101) / 3600, places=2)
            self.assertEqual(c['from_boot_s'], [100.0])

    def test_heads_measure_gaps_with_an_external_display(self):
        # #705: a recorder reading every display's flips (source=heads) closes a gap at a flip on any display, so a
        # gap with an external display lit is a stall like any other, named by its closing slot; a log without heads
        # keeps the 'not measurable' label for the same gap
        B = 'CCCC3333-0000'
        start = dict(pid=30, boot=B, boottime=1000, numer=1, denom=1, now=5 * 10**9, threshold_ms=500, run=1005)

        def log(source):
            return [stall_line(1005, 'start', **start),
                    stall_line(1006, 'flips', state='available', now=6 * 10**9, recorded=10, source=source),
                    stall_line(1006, 'console', now=6 * 10**9, uid=501),
                    stall_line(1100, 'open', id=1, input=100 * 10**9, power=4, displays=2),
                    stall_line(1101, 'gap', id=1, input=100 * 10**9, newest=100_400_000_000, inputs=6,
                               end=100_900_000_000, end_total_us=0, gap_ms='900.000', lost=0, triggered=0, how='flip',
                               power=4, displays=2, slot=1),
                    stall_line(1200, 'tally', now=200 * 10**9, lost=0, resets=0)]
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log').write_text(''.join(log('heads')))
            st = fb.everyday_stalls(d)
            self.assertEqual([(s['gap_ms'], s['slot'], s['displays'], s['stage']) for s in st['stalls']],
                             [(900.0, 1, 2, 'not captured')])
            self.assertEqual(st['excluded'], {})
            self.assertIn('2 displays, closed by slot 1', '\n'.join(fb.everyday_markdown(st)))
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log').write_text(''.join(log('last')))
            st = fb.everyday_stalls(d)
            self.assertEqual(st['stalls'], [])
            self.assertEqual(st['excluded'], {'internal panel idle, external active: not measurable': 1})

    def test_forced_gap_holds_one_capture_named_by_its_row(self):
        # #704 acceptance: the operator's forced gap (SIGUSR1) is one capture named by its row, not an everyday stall;
        # a log with no over-threshold row holds no capture, and a capture no row names is listed
        B = 'BBBB2222-0000'
        start = dict(pid=20, boot=B, boottime=1000, numer=1, denom=1, now=5 * 10**9, threshold_ms=500, run=1005)
        head = [stall_line(1005, 'start', **start),
                stall_line(1006, 'flips', state='available', now=6 * 10**9, recorded=10, source='last'),
                stall_line(1006, 'console', now=6 * 10**9, uid=501)]
        forced = [stall_line(1100, 'force', id=1, now=100 * 10**9),
                  stall_line(1100.5, 'trigger', id=1, now=100_500_000_000, input=100 * 10**9, newest=100 * 10**9,
                             inputs=0, capture='cap-1005-1', forced=1),
                  # the Surface has the external display attached: a forced gap is listed whatever the display state
                  stall_line(1100.6, 'gap', id=1, input=100 * 10**9, newest=100 * 10**9, inputs=0,
                             end=100_612_000_000, end_total_us=150, gap_ms='612.000', lost=0, triggered=1,
                             how='forced', ended='flip', power=4, displays=2),
                  stall_line(1300, 'force', id=2, now=300 * 10**9),
                  stall_line(1300.5, 'trigger', id=2, now=300_500_000_000, input=300 * 10**9, newest=300 * 10**9,
                             inputs=0, capture='cap-1005-2', forced=1)]
        tally = [stall_line(1400, 'tally', now=400 * 10**9, polls=7900, inputs=3, lost=0, resets=0, gaps=1,
                            captures=0, forced=2)]
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log').write_text(''.join(head + forced + tally))
            for n in ('cap-1005-1', 'cap-1005-2'):
                cap = Path(d, n); cap.mkdir()
                (cap / 'ws.sample').write_text(sample_text('', '', idle=True))
                (cap / 'xe-log.txt').write_text('BigSurfXe: v1 gt0 ok\n')
                (cap / 'flips.bin').write_bytes(b'BSXF')
            st = fb.everyday_stalls(d)
            self.assertEqual(st['stalls'], [])
            self.assertEqual(st['excluded'], {'forced': 1})
            self.assertEqual(st['captures_without_row'], [])
            f = st['forced']
            self.assertEqual([(x['row'], x['gap_ms'], x['ended'], x['capture']) for x in f],
                             [('1005-1', 612.0, 'flip', 'cap-1005-1'), ('1005-2', None, 'open', 'cap-1005-2')])
            self.assertEqual(f[0]['files'], ['cap-1005-1/ws.sample', 'cap-1005-1/xe-log.txt', 'cap-1005-1/flips.bin'])
            self.assertTrue(f[0]['sample']['stage'].startswith('WindowServer idle'))
            self.assertEqual(f[0]['xe_log']['lines'], 1)
            md = '\n'.join(fb.everyday_markdown(st))
            self.assertIn('- forced row 1005-1, boot BBBB2222, uptime 100.0 s: 612.0 ms, ended flip', md)
            self.assertIn('files cap-1005-1/ws.sample, cap-1005-1/xe-log.txt, cap-1005-1/flips.bin', md)
            self.assertIn('| 0 over 500 ms in', fb.everyday_row(st))
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'stall.log').write_text(''.join(head + tally))
            st = fb.everyday_stalls(d)
            self.assertEqual((st['stalls'], st['forced'], st['captures_without_row']), ([], [], []))
            Path(d, 'cap-999-4').mkdir()
            self.assertEqual(fb.everyday_stalls(d)['captures_without_row'], ['cap-999-4'])


class VideoPairTests(unittest.TestCase):
    def test_reused_pool_surface_pairs_each_picture_with_its_own_read(self):
        # the decoder's pool cycles surfaces 5 and 6: pictures 0 and 2 both land in 5
        ring = [(T0, T0 + 2 * MS, 5), (T0 + 10 * MS, T0 + 12 * MS, 6), (T0 + 20 * MS, T0 + 22 * MS, 5),
                (T0 + 30 * MS, T0 + 32 * MS, 6)]
        reads = [(T0 + 1 * MS, 5, 1),     # before picture 0's emit: the previous contents
                 (T0 + 6 * MS, 5, 2),     # picture 0
                 (T0 + 8 * MS, 5, 3),     # picture 0 again: not the first read
                 (T0 + 27 * MS, 5, 4),    # picture 2 (after its emit at 22)
                 (T0 + 40 * MS, 6, 5)]    # picture 3; picture 1 was replaced in 6 before anyone read it
        got = [(i, r and r[2]) for i, r in fb.pair_pictures(ring, reads)]
        self.assertEqual(got, [(0, 2), (1, None), (2, 4), (3, 5)])

    def test_v2_and_v3_from_the_ring_and_the_command_chain(self):
        ring = [(T0, T0 + 2 * MS, 5), (T0 + 10 * MS, T0 + 12 * MS, 5)]
        cmds = {2: dict(fb._cmd(), p13=[(T0 + 6 * MS, 5)]), 4: dict(fb._cmd(), p13=[(T0 + 15 * MS, 5)])}
        frames = [{'fed': [2], 'latch': T0 + 16 * MS}, {'fed': [4], 'latch': T0 + 25 * MS}]
        video = {'sessions': [{'decoder': 1, 'pid': 9, 'ring': ring}]}
        fb.video_compositor(video, cmds, frames, lambda t: t)
        s = video['sessions'][0]
        self.assertEqual((s['v2']['n'], s['v2']['median'], s['v2']['max']), (2, 3.5, 4.0))
        self.assertEqual((s['v3']['n'], s['v3']['median'], s['v3']['max']), (2, 10.0, 10.0))
        self.assertNotIn('ring', s)

    def test_last_use_of_a_surface_stops_at_its_next_owner(self):
        # surface 5's last picture in this session: the next session puts its own picture in ID 5 at 50 ms
        ring = [(T0, T0 + 2 * MS, 5), (T0 + 10 * MS, T0 + 12 * MS, 6)]
        reads = [(T0 + 60 * MS, 5, 1), (T0 + 14 * MS, 6, 2)]
        got = [(i, r and r[2]) for i, r in fb.pair_pictures(ring, reads, [(T0 + 50 * MS, 5)])]
        self.assertEqual(got, [(0, None), (1, 2)])
        # no other session's emit, but the read's seed went down: a new IOSurface took the ID
        reads = [(T0 + 4 * MS, 6, 1, 7), (T0 + 60 * MS, 5, 2, 1), (T0 + 14 * MS, 6, 3, 8)]
        got = [(i, r and r[2]) for i, r in fb.pair_pictures(ring, reads + [(T0 + 1 * MS, 5, 4, 9)])]
        self.assertEqual(got, [(0, None), (1, 3)])
        # the same surface read again with its seed unchanged or up still pairs (the first read after the emit)
        reads = [(T0 + 1 * MS, 5, 1, 3), (T0 + 5 * MS, 5, 2, 4), (T0 + 7 * MS, 5, 3, 4)]
        self.assertEqual([(i, r and r[2]) for i, r in fb.pair_pictures(ring[:1], reads)], [(0, 2)])
        # a recycled pool: picture 2 reuses 5 and picture 0 was never read before it; picture 2's own read pairs
        ring3 = ring + [(T0 + 20 * MS, T0 + 22 * MS, 5)]
        reads = [(T0 + 24 * MS, 5, 1, 2), (T0 + 30 * MS, 6, 2, 2)]
        self.assertEqual([(i, r and r[2]) for i, r in fb.pair_pictures(ring3, reads)], [(0, None), (1, 2), (2, 1)])

    def test_z8_fixture_last_pictures_are_not_read_by_a_later_play(self):
        # run Z8's H.264 play (pid 1147), its last 31 pictures and the real P13 reads of their 16 surfaces up to
        # 315 s, after the HEVC play (pid 1230) took the IDs again with their seeds back at 0-1: before the fix 9
        # of these pictures paired with those reads 3.9-4.4 s after their emit
        d = TOOLS / 'tests/fixtures/video-v2-z8'
        v = fb.video_summary(str(d / 'qt-ulog.txt'), 'QuickTime Player')
        self.assertEqual(len(v['sessions'][0]['ring']), 31)
        with fb.open_lines(str(d / 'ws-nvmtl.log')) as f:
            cmds, _, _ = fb.read_plugin(f)
        self.assertTrue(all(len(r) == 3 and r[2] >= 0 for c in cmds.values() for r in c['p13']))
        fb.video_compositor(v, cmds, [], lambda t: t)
        s = v['sessions'][0]
        self.assertEqual((s['ring_pictures'], s['pictures_read'], s['not_read'], s['no_surface']), (31, 20, 11, 0))
        self.assertLess(s['v2']['max'], 300.0)
        self.assertNotIn('emits', v)
        self.assertIn('20 of 31 pictures read, 11 not read', '\n'.join(fb.video_markdown(v)))


class SceneTests(unittest.TestCase):
    """#118: only runs whose workload started on the empty-desktop scene (quit-user-apps) are compared."""
    def scene(self, home, away):
        lines = [json.dumps({'event': 'configuration', 'owner': 'TextEdit'})]
        lines += [json.dumps({'event': 'scene', 'space': sp, 'windows': sum(o.values()), 'owners': o, 'other_layers': 9})
                  for sp, o in (('home', home), ('away', away)) if o is not None]
        return fb.read_scene(lines)

    def test_empty_desktop(self):
        self.assertTrue(fb.empty_desktop(self.scene({'TextEdit': 2}, {})))
        self.assertTrue(fb.empty_desktop(self.scene({'TextEdit': 1}, {})))

    def test_other_windows_are_not_comparable(self):
        self.assertFalse(fb.empty_desktop(self.scene({'TextEdit': 2, 'Google Chrome': 1}, {})))
        self.assertFalse(fb.empty_desktop(self.scene({'TextEdit': 1}, {'Google Chrome': 2})))
        self.assertFalse(fb.empty_desktop(self.scene({'TextEdit': 1}, {'TextEdit': 1})))

    def test_missing_markers_are_not_comparable(self):
        self.assertFalse(fb.empty_desktop(self.scene({'TextEdit': 1}, None)))
        self.assertFalse(fb.empty_desktop({'home': {'owners': {'TextEdit': 1}}, 'away': {'windows': 0, 'owners': {}}}))


# ---------------------------------------------------------------- #763 sampled surfaces of the primary composites

# One real record from R17's plugin-raw.log (BigSurfEncode for command 2725), kept verbatim: the field shape and
# values the sweep report parses. R17 predates the #763 samp= field, which the plugin now writes before pid=.
REAL_ENCODE = 'BigSurfEncode command=2725 created=360831387241 draws=38 draw_ns=122754 passes=23 imports=0 import_ns=0 import_kept=0 import_again=0 samplers=0 sets=0 set_fail=0 uploads=186 upload_ns=321396763 tex_new=1763 tex_new_ns=478406812 recycled=0 writes=0 reuse=0 btex=275 blit_up=6 blit_up_bytes=393216 tex_new_bytes=602984448 import_bytes=691457152 park_hit=1464 park_miss=258 park_inel=41 park_miss_bytes=525463552 park_inel_bytes=77520896 cb_wall_ns=87969147 cb_cpu_ns=86629613 alloc_bytes=668635136 ab_tex_p=27185152 ab_tex_s=90112 ab_tex_m=72843264 ab_buf_p=0 ab_buf_s=0 ab_buf_m=0 ab_heap=0 ab_pool=33554432 ab_import=534962176 ab_tpark=958464 ab_bpark=0 purge_vol=1048576 purge_empty=0 fb_new=2 fb_hit=21 fb_evict=0 fb_miss_pview=0 fb_miss_extent=1 fb_miss_shape=0 fb_miss_views=1 fb_drop=155 av_new=0 av_kept=0 clear_img=0 clear_rp=16 fence_new=0 set_dup=0 blits=0 computes=0 queue=0 early_mode=0 early_points=0 early_parts=0 early_passes=0 early_first_ns=0 early_tail_ns=0 early_cpu_ns=0 early_refused=0 early_why=0 early_stale=0 early_late=0 early_conflicts=0 early_overlap=0 early_abandoned=0 early_sched_pre=0 heap_miss=0 binds=1 tab_push=69 set_first=0 set_empty=76 pass_ns=144513 begin_ns=136290 bind_ns=81756 commit_ns=18216 pid=214'


def encode_with(command, created, samp, over=0, n=None):
    head = REAL_ENCODE.rsplit(' pid=', 1)[0].replace('command=2725 ', 'command=%d ' % command, 1)
    head = re.sub(r'created=\d+ ', 'created=%d ' % created, head, count=1)
    parts = [p for p in samp.split(',') if p and p != '+more'] if samp != '-' else []
    return '%s samp_n=%d samp_over=%d samp=%s pid=214\n' % (head, len(parts) if n is None else n, over, samp)


class SampledSurfaceTests(unittest.TestCase):
    def test_a_sweep_groups_its_composites_sampled_surfaces_by_id_and_size(self):
        t = lambda ms: T0 + int(ms * MS)
        wl = window(T0 - MS, T0 + 80 * MS, [marker('pointer_sweep_start', T0), marker('pointer_sweep_end', t(70))])
        plugin, kernel = [], []
        for seq, created_ms, samp, over in [
                (1, 0, '1234@2880x1920:BGRA:WindowServer,5678@2880x1920:BGRA:-', 0),
                (2, 17, '1234@2880x1920:BGRA:WindowServer', 0),
                (3, 34, '9012@320x240:BGRA:Menu Bar', 1)]:
            p, k = flip_frame(seq, t(created_ms), 1000 + seq)
            plugin += p + [encode_with(1000 + seq, t(created_ms), samp, over)]
            kernel += k
        b = Run(wl, kernel, plugin).measure()
        s = b['sampled']['sweep']
        self.assertEqual((s['composites'], s['with_overflow']), (3, 1))
        by = {x['id']: x for x in s['surfaces']}
        self.assertEqual(sorted(by), [1234, 5678, 9012])
        self.assertEqual((by[1234]['w'], by[1234]['h'], by[1234]['composites'], by[1234]['names']),
                         (2880, 1920, 2, ['WindowServer']))
        self.assertEqual((by[5678]['composites'], by[5678]['names']), (1, []))
        self.assertEqual((by[9012]['w'], by[9012]['h'], by[9012]['composites'], by[9012]['names']),
                         (320, 240, 1, ['Menu Bar']))
        self.assertIn('Sampled surfaces (#763)', fb.markdown(b))

    def test_a_run_without_the_samp_field_reports_no_sampled_surfaces(self):
        p, k = flip_frame(1, 0, 11)
        b = Run(window(T0 - MS, T0 + 40 * MS), k, p).measure()
        self.assertEqual(b['sampled'], {})

class FeltLagTests(unittest.TestCase):
    """felt_lag and animation_segments: where an animation starts and ends among the latches, its three segments,
    and the pass lines, on a built latch train and on latches recorded on the Surface."""

    @staticmethod
    def train(*runs, start=T0 + 2 * MS):
        """Latch times: `start`, then each (count, interval ms) run in turn."""
        lat = [start]
        for count, interval in runs:
            for _ in range(count):
                lat.append(lat[-1] + round(interval * MS))
        return lat

    def test_segments_lie_between_the_start_gap_and_the_first_pause(self):
        # The still scene's last latch 2 ms after the input, 40 ms without a frame, 8 frames on every second slot,
        # 20 on every slot but one that follows two skipped slots (it begins 250 ms after the input, outside the
        # start-gap search), 12 at 10 ms, then the scene rests 100 ms before five unrelated frames.
        lat = self.train((1, 40), (8, 16), (10, 8), (1, 50), (9, 8), (12, 10), (1, 100), (5, 8))
        s = fb.animation_segments(T0, lat)
        self.assertAlmostEqual(s['start_gap_ms'], 40)
        self.assertAlmostEqual(s['first_frame_ms'], 42)
        self.assertAlmostEqual(s['first_ms'], 16)
        self.assertAlmostEqual(s['middle_ms'], (19 * 8 + 50) / 20)
        self.assertAlmostEqual(s['last_ms'], 10)
        self.assertEqual(s['frames'], 40)
        self.assertAlmostEqual(s['span_ms'], 8 * 16 + 19 * 8 + 50 + 12 * 10)

    def test_an_animation_too_short_for_three_segments_is_not_read(self):
        lat = self.train((1, 40), (29, 8), (1, 100), (40, 8))
        self.assertIsNone(fb.animation_segments(T0, lat))
        row = fb.felt_lag([('stage_manager_away', T0)], lat, lambda t: t)[0]
        self.assertEqual((row['iterations'], row['measured']), (1, 0))
        self.assertNotIn('fps', row)

    def test_every_slot_filled_passes_and_skipped_slots_fail_their_segment(self):
        period = 1000 / 120
        smooth = self.train((1, 30), (60, period))
        tail = self.train((1, 30), (48, period), (12, 2 * period))   # the last 12 frames on every second slot
        row = lambda lat: fb.felt_lag([('mission_control_open', T0)], lat, lambda t: t)[2]
        self.assertEqual(row(smooth)['misses'], [])
        self.assertAlmostEqual(row(smooth)['fps']['middle'], 120, places=3)
        self.assertEqual(row(tail)['misses'], ['last 12 frames'])
        self.assertAlmostEqual(row(tail)['fps']['last'], 60, places=3)
        slow_start = self.train((1, 36), (60, period))
        self.assertEqual(row(slow_start)['misses'], ['start gap'])

    def test_recorded_stage_manager_latches(self):
        # Five Stage Manager "away" iterations per run. At fixed 120 Hz WindowServer fills every slot after the
        # first frames; on the variable-refresh mode it skips slots through the middle and the tail.
        runs = json.loads((TOOLS / 'tests/fixtures/felt-lag/stage-manager-away.json').read_text())['runs']
        read = lambda r: fb.felt_lag([('stage_manager_away', t) for t in r['inputs']], r['latches'], lambda t: t)[0]
        fixed, vrr = read(runs['fixed-120-routed']), read(runs['vrr-route-off'])
        self.assertEqual((fixed['measured'], vrr['measured']), (5, 5))
        self.assertEqual([round(fixed[k]) for k in ('start_gap_ms', 'start_gap_max_ms', 'span_ms')], [32, 35, 1090])
        self.assertEqual([round(fixed['fps'][k]) for k in ('first', 'middle', 'last')], [114, 120, 120])
        self.assertAlmostEqual(fixed['frames'], 130.2)
        self.assertEqual(fixed['misses'], [])
        self.assertEqual([round(vrr[k]) for k in ('start_gap_ms', 'start_gap_max_ms', 'span_ms')], [47, 62, 1148])
        self.assertEqual([round(vrr['fps'][k]) for k in ('first', 'middle', 'last')], [98, 83, 66])
        self.assertAlmostEqual(vrr['frames'], 94.4)
        self.assertEqual(vrr['misses'], ['first 8 frames', 'middle', 'last 12 frames', 'start gap'])


class IdleWindowTests(unittest.TestCase):
    """#754: arithmetic/observation semantics through the production reader, not format assertions."""
    @staticmethod
    def accel(marked=100, with_surface=40, resource=20, dirty=30, clean=10,
              row_marks=None, first_tick=100, evicted_ids=0, evicted_marks=0, sid=7):
        row_marks = with_surface - evicted_marks if row_marks is None else row_marks
        return ('+-o BigSurfAccel <class BigSurfAccel, id 0x100001, registered, matched, active, busy 0>\n'
                '  "BigSurfAccelFrameMarks" = "v=1 clock=mach_absolute_time transactions=%d skipped=5 marked=%d '
                'with_surface=%d without_surface=%d no_surface_resource=%d no_surface_no_resource_dirty=%d '
                'no_surface_no_resource_clean=%d dirty_zero=%d dirty_nonzero=0 dirty_or=0x0 '
                'first_tick=100 last_tick=1000 capacity=16 rows=1 evicted_ids=%d evicted_marks=%d saturated=0; '
                'surface_id=%d marks=%d first_tick=%d last_tick=1000; "\n'
                % (marked + 5, marked, with_surface, resource + dirty + clean, resource, dirty, clean, marked,
                   evicted_ids, evicted_marks, sid, row_marks, first_tick))

    @staticmethod
    def hwp(requested=128, seen=128, valid=1, failed=0, reads=10, mismatches=2):
        return ('cpu0_written=%x cpu0_seen_after=%x cpu0_seen_after_valid=%d '
                'cpu0_seen_after_read_failed=%d cpu0_post_reads=%d cpu0_epp_mismatches=%d\n'
                % (requested << 24 | 0x1234, seen << 24 | 0x5678, valid, failed, reads, mismatches))

    def snapshots(self):
        a = dict(hwp=self.hwp(), boost='state=running mode=balanced boost=1 hold_ms=50 open=0 '
                 'marks=1000 opens=20 closes=20 ipis=10 handled=10 targets=0', accel=self.accel())
        b = dict(hwp=self.hwp(reads=14), boost='state=running mode=balanced boost=1 hold_ms=50 open=0 '
                 'marks=1244 opens=22 closes=22 ipis=11 handled=11 targets=0',
                 accel=self.accel(220, 88, 44, 66, 22))
        for source, lo, hi in (('hwp', 1000, 1120), ('boost', 1001, 1123), ('accel', 1002, 1122)):
            a[source + '_meta'] = dict(boot_id='A-BOOT-UUID', uptime_s=lo)
            b[source + '_meta'] = dict(boot_id='A-BOOT-UUID', uptime_s=hi)
        return a, b

    def test_actual_spans_categories_and_separate_boost(self):
        r = fb.idle_reading(*self.snapshots())
        e = r['accel']['0x100001']
        self.assertEqual(e['delta']['marked'], 120)
        self.assertEqual(e['marks_per_s']['marked'], 1)
        self.assertEqual([e['marks_per_s'][k] for k in fb.IDLE_ORIGINS], [.4, .6, .2, .3, .1])
        self.assertEqual(e['surfaces'][0]['delta_marks'], 48)
        self.assertEqual(e['unassigned_with_surface_marks'], 0)
        self.assertEqual(r['boost']['marks_per_s'], 2)  # 244 / 122, not nominal 120
        self.assertEqual(r['hwp'][0]['delta'], dict(post_reads=4, epp_mismatches=0))
        self.assertEqual(r['hwp'][0]['end']['verdict'], 'pass')
        self.assertEqual(r['hwp'][0]['end']['requested_epp'], 128)
        self.assertEqual(r['hwp'][0]['end']['seen_after_epp'], 128)  # lower bits intentionally differ

    def test_endpoint_mismatch_separate_from_history(self):
        a, b = self.snapshots()
        a['hwp'] = self.hwp(seen=80)
        b['hwp'] = self.hwp(reads=14, mismatches=3)
        r = fb.idle_reading(a, b)['hwp'][0]
        self.assertEqual(r['start']['verdict'], 'fail')
        self.assertEqual(r['end']['verdict'], 'pass')
        self.assertEqual(r['delta']['epp_mismatches'], 1)

    def test_invalid_and_no_observation_are_not_passes(self):
        for args in (dict(valid=0), dict(failed=1), dict(reads=0, mismatches=0)):
            with self.subTest(args=args):
                a, b = self.snapshots()
                a['hwp'] = b['hwp'] = self.hwp(**args)
                r = fb.idle_reading(a, b)['hwp'][0]
                self.assertEqual(r['start']['verdict'], 'unavailable')
                self.assertEqual(r['end']['verdict'], 'unavailable')
                self.assertIsNone(r['end']['seen_after_epp'])

    def test_eviction_and_reappearing_id_have_no_invented_delta(self):
        for sid, first in ((7, 900), (8, 100)):
            a, b = self.snapshots()
            b['accel'] = self.accel(220, 88, 44, 66, 22, first_tick=first,
                                    evicted_ids=1, evicted_marks=40, sid=sid)
            e = fb.idle_reading(a, b)['accel']['0x100001']
            self.assertEqual(e['delta']['with_surface'], 48)
            self.assertEqual(e['unassigned_with_surface_marks'], 48)
            self.assertTrue(all(s['delta_marks'] is None for s in e['surfaces']))
            self.assertEqual(e['delta']['evicted_ids'], 1)

    def test_resets_wrap_and_snapshot_mismatch_rejected(self):
        for source, replacement in (
                ('hwp', self.hwp(reads=1)), ('hwp', self.hwp(mismatches=1)),
                ('boost', 'boost=1 marks=1 opens=20 closes=20 ipis=10 handled=10'),
                ('boost', 'state=running'), ('accel', self.accel(50, 20, 10, 15, 5)),
                ('accel', self.accel().replace('saturated=0', 'saturated=1')),
                ('accel', self.accel().replace('0x100001', '0x100002'))):
            with self.subTest(source=source, replacement=replacement):
                a, b = self.snapshots()
                b[source] = replacement
                with self.assertRaises(ValueError):
                    fb.idle_reading(a, b)
        for change in (dict(boot_id='OTHER'), dict(uptime_s=1000), dict(uptime_s=-1)):
            a, b = self.snapshots()
            b['hwp_meta'].update(change)
            with self.assertRaises(ValueError):
                fb.idle_reading(a, b)
        a, b = self.snapshots()
        for x in (a, b):
            x['boost_meta']['boot_id'] = 'OTHER'
        with self.assertRaises(ValueError):
            fb.idle_reading(a, b)

    def test_same_state_accounting_and_multiple_entries(self):
        a, b = self.snapshots()
        b['accel'] = b['accel'].replace('without_surface=132', 'without_surface=133')
        with self.assertRaises(ValueError):
            fb.idle_reading(a, b)
        a, b = self.snapshots()
        for x in (a, b):
            x['accel'] += x['accel'].replace('0x100001', '0x100002')
        self.assertEqual(len(fb.idle_reading(a, b)['accel']), 2)
        b['accel'] = b['accel'].replace('0x100002', '0x100003')
        with self.assertRaises(ValueError):
            fb.idle_reading(a, b)

    def test_same_boot_window_sample_name_candidates(self):
        cmds, _, _ = fb.read_plugin([
            'BigSurfEncode command=1 created=1003000000000 draws=1 samp_n=1 samp_over=0 samp=7@2880x1920:BGRA:Desktop pid=220',
            'BigSurfEncode command=2 created=900000000000 draws=1 samp_n=1 samp_over=0 samp=7@1x1:BGRA:Old pid=220'])
        r = fb.idle_reading(*self.snapshots(), cmds.values())
        self.assertEqual(r['accel']['0x100001']['surfaces'][0]['sampled_names'], ['2880x1920:BGRA:Desktop'])

    def test_cli_reads_real_form_captures_and_uses_source_metadata(self):
        with tempfile.TemporaryDirectory() as td:
            dirs = [Path(td) / 'start', Path(td) / 'end']
            for directory, snapshot in zip(dirs, self.snapshots()):
                directory.mkdir()
                for source in ('hwp', 'boost', 'accel'):
                    (directory / (source + '.txt')).write_text(snapshot[source])
                    (directory / (source + '.meta')).write_text('\n'.join(
                        f'{k}={v}' for k, v in snapshot[source + '_meta'].items()) + '\n')
            with contextlib.redirect_stdout(io.StringIO()):
                r = fb.main(['idle-window', '--start', str(dirs[0]), '--end', str(dirs[1])])
            self.assertEqual(r['boost']['marks_per_s'], 2)
            self.assertEqual(r['accel']['0x100001']['delta']['marked'], 120)


if __name__ == '__main__':
    unittest.main()
