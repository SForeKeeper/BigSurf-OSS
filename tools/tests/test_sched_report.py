"""sched-report.py (#116 plan 4.3): the reduction run on small synthetic sessions with known answers.

The trace is `ktrace trace -t` text. P = CPUs 0-3, E = CPUs 4-7. Times in ms from T0 (ticks are ns).
Threads: K, K3 kernel_task; I0 I1 I3 I5 idle threads (they record MACH_IDLE); A B C D interactive (base_pri 47),
G background (base_pri 4) from MACH_SCHED_CHANGE_PRIORITY; U has no priority record (unclassified unless the
snapshot or the kext's ring names it).

  cpu0  A 0-40, idle 40-60          cpu4  B 0-10, G 10-30, B 30-60
  cpu1  idle 0-20, C 20-50, G 50-60 cpu5  idle 0-60
  cpu2  U 0-60                       cpu3  D 3-8, idle 8-31, D 31-35, idle 35-60
"""
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('sched_report', TOOLS / 'sched-report.py')
sr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sr)

MS = 1_000_000
T0 = 1_000_000_000
K, K3, I0, I1, I3, I5 = 0x10, 0x11, 0x20, 0x21, 0x23, 0x25
A, B, C, D, G, U = 0x100, 0x101, 0x102, 0x103, 0x104, 0x105
PROC = {K: ('kernel_task', 0), K3: ('kernel_task', 0), I0: ('kernel_task', 0), I1: ('kernel_task', 0),
        I3: ('kernel_task', 0), I5: ('kernel_task', 0), A: ('App', 100), B: ('App', 100), C: ('App', 100),
        D: ('App', 100), G: ('backupd', 101), U: ('other', 102)}


def ev(ms, name, a1, a2, a3, a4, thread, cpu):
    proc, pid = PROC[thread]
    return '%d  1.0  %s  %x  %x  %x  %x  %x  %d(AP) %s(%d)\n' % (T0 + int(ms * MS), name, a1, a2, a3, a4, thread,
                                                               cpu, proc, pid)


def sw(ms, cpu, old, new, pri):
    return ev(ms, 'MACH_SCHED', 0, new, 0, pri, old, cpu)


def wake(ms, tid, pri, by, cpu):
    return ev(ms, 'MACH_MKRUNNABLE', tid, pri, 0, 0, by, cpu)


def trace():
    t = [sw(0, 0, K, A, 47), sw(0, 1, K, I1, 0), sw(0, 4, K, B, 47), sw(0, 5, K, I5, 0), sw(0, 2, K, U, 31)]
    t += [ev(0, 'MACH_SCHED_CHANGE_PRIORITY', x, b, b, 0, K, 6) for x, b in ((A, 47), (B, 47), (C, 47), (D, 47), (G, 4))]
    t += [ev(1, 'MACH_IDLE', 0, 0, 0, 0, I1, 1), ev(1, 'MACH_IDLE', 0, 0, 0, 0, I5, 5),
          wake(2, D, 47, K, 6), ev(3, 'MACH_STKHANDOFF', 0, D, 0, 47, K3, 3),
          sw(8, 3, D, I3, 0), ev(9, 'MACH_IDLE', 0, 0, 0, 0, I3, 3),
          sw(10, 4, B, G, 4), wake(19, C, 47, A, 0), sw(20, 1, I1, C, 47), wake(25, B, 47, A, 0),
          sw(30, 4, G, B, 47), wake(30, D, 47, A, 0), sw(31, 3, I3, D, 47), sw(35, 3, D, I3, 0),
          sw(40, 0, A, I0, 0), ev(45, 'MACH_IDLE', 0, 0, 0, 0, I0, 0), wake(48, G, 4, C, 1),
          sw(50, 1, C, G, 4), ev(60, 'MACH_IDLE', 0, 0, 0, 0, I5, 5)]
    return t


class Session:
    def __init__(self, files):
        self.dir = tempfile.TemporaryDirectory()
        for name, text in files.items():
            with open(os.path.join(self.dir.name, name), 'w') as f:
                f.write(''.join(text) if isinstance(text, list) else text)

    def reduce(self):
        try:
            return sr.reduce(self.dir.name, tmpdir=self.dir.name)
        finally:
            self.dir.cleanup()


def snapshot(rows):
    return 'time_ns,cpu,state,current_pri,perfcontrol_class,urgency\n' + ''.join(
        '%d,%d,%d,%d,%d,0\n' % (T0 + ms * MS, cpu, state, pri, cls) for ms, cpu, state, pri, cls in rows)


class Reduction(unittest.TestCase):
    def test_on_core_time_per_cluster_and_the_m2_m3_rules(self):
        r = Session({'ktrace.txt': trace()}).reduce()
        on = r['on_core']
        self.assertAlmostEqual(on['interactive']['P_s'], 79e-3)      # A 40 + C 30 + D 9
        self.assertAlmostEqual(on['interactive']['E_s'], 40e-3)      # B
        self.assertAlmostEqual(on['background']['P_s'], 10e-3)
        self.assertAlmostEqual(on['background']['E_s'], 20e-3)
        # B's E time counts only while a P core was idle or ran a lower class: 0-10, 30-31, 35-60
        self.assertAlmostEqual(r['M2']['interactive']['share_P'], 79 / (79 + 36))
        self.assertAlmostEqual(r['M2']['interactive']['counted_s'], 115e-3)
        # G's P time counts while an E core (cpu5) was idle
        self.assertAlmostEqual(r['M3']['background_utility']['share_E'], 20 / 30)
        self.assertEqual(r['window']['seconds'], 0.06)

    def test_only_threads_that_block_within_10_ms_enter_the_stage3_subset(self):
        r = Session({'ktrace.txt': trace()}).reduce()
        sub = r['M2']['interactive_blocking_10ms']
        self.assertEqual((sub['threads'], sub['of_threads']), (1, 4))   # D: bursts 5 and 4 ms
        self.assertEqual(sub['share_P'], 1.0)
        self.assertAlmostEqual(sub['counted_s'], 9e-3)

    def test_wakeup_latency_distribution_per_class(self):
        m1 = Session({'ktrace.txt': trace()}).reduce()['M1']
        i = m1['interactive']                                          # D 1, C 1, B 5, D 1 ms
        self.assertEqual((i['wakeups'], i['threads']), (4, 3))
        self.assertEqual((i['p50_us'], i['p95_us'], i['p99_us']), (1000.0, 5000.0, 5000.0))
        self.assertEqual((m1['background']['wakeups'], m1['background']['p99_us']), (1, 2000.0))
        self.assertEqual(m1['unclosed_waits'], 0)

    def test_cross_cluster_moves(self):
        m4 = Session({'ktrace.txt': trace()}).reduce()['M4']
        self.assertAlmostEqual(m4['moves_per_s'], 1 / 0.06)             # G: E at 10, P at 50
        self.assertEqual(m4['top'][0]['tid'], G)
        self.assertEqual(m4['threads_above_limit'], 0)
        self.assertEqual(m4['threads'], 6)                              # idle threads are not threads that ran
        self.assertFalse(m4['forced_leaves']['measured'])

    def test_unclassified_time_is_reported(self):
        c = Session({'ktrace.txt': trace()}).reduce()['classification']
        self.assertAlmostEqual(c['unclassified_share'], 60 / 209)
        self.assertAlmostEqual(c['by_source']['base_pri'], 149 / 209)

    def test_snapshot_names_the_class_of_the_thread_it_saw_running(self):
        snap = snapshot([(5, 2, 6, 31, 4),       # U at its sched_pri: perfcontrol BACKGROUND
                         (5, 0, 6, 99, 7)])      # pri differs from A's: another thread, not joined
        r = Session({'ktrace.txt': trace(), 'snapshot.csv': snap}).reduce()
        self.assertEqual(r['classification']['snapshot'], {'samples_running': 2, 'joined': 1})
        self.assertEqual(r['classification']['unclassified_share'], 0)
        self.assertAlmostEqual(r['M3']['background_utility']['share_E'], 20 / 90)
        # U (background) on cpu2 leaves a P core to interactive work the whole time: all of B's E time counts
        self.assertAlmostEqual(r['M2']['interactive']['share_P'], 79 / 119)

    def test_kext_ring_class_wins_and_gives_m6_p99(self):
        rings = ('cpu,seq,time_us,tid,kind,class,mode,a_cpu,b_cpu,sched_pri,flags,ticks\n'
                 '2,1,10,%d,place,utility,balanced,2,5,31,0,500\n'
                 '0,2,11,%d,place,interactive,balanced,4,0,47,0,300\n# cpu=0 lost=0\n' % (U, A))
        stats0 = ('hook: installed=1 enable=enforce calls=1000 shadow_calls=0 enforce_calls=100 self_off=0 trace=1/16\n'
                  'shadow (stock result vs policy): decisions=0\n'
                  '  time per decision: mean 0 ns max 0 ns; stock choose_processor_smt mean 0 ns\n'
                  'enforce (returned result vs policy): decisions=100\n'
                  '  time per decision: mean 200 ns max 900 ns; hand-over + choose_processor_smt mean 400 ns\n')
        stats1 = stats0.replace('calls=1000', 'calls=5000').replace('decisions=100', 'decisions=300').replace(
            'mean 200 ns max 900', 'mean 300 ns max 1200').replace('mean 400 ns', 'mean 500 ns')
        r = Session({'ktrace.txt': trace(), 'trace-balanced.csv': rings, 'stats-end.txt': stats1,
                     'stats-start.txt': stats0}).reduce()
        self.assertAlmostEqual(r['classification']['by_source']['kext trace'], (60 + 40) / 209)   # U and A
        self.assertAlmostEqual(r['M3']['per_class']['utility']['share_E'], 0.0)
        e = r['M6']['phases']['enforce']
        self.assertEqual(e['window_decisions'], 200)
        self.assertAlmostEqual(e['window_mean_ns'], (300 * 300 - 200 * 100) / 200)
        self.assertAlmostEqual(e['window_stock_mean_ns'], (500 * 300 - 400 * 100) / 200)
        self.assertEqual((r['M6']['ring']['p99'], r['M6']['ring']['unit']), (500, 'TSC ticks'))
        self.assertNotIn('shadow', r['M6']['phases'])
        k = r['kext_records']['rows']['place/utility']
        self.assertEqual((k['records'], k['a_on_P'], k['b_on_P']), (1, 1.0, 0.0))

    def test_stage2_stats_and_rings(self):
        rings = ('# cpu=0 first=1 end=3 lost=1\nseq,time_us,tid,class,mode,stock_cpu,policy_cpu,sched_pri,flags,ns\n'
                 '1,10,5,background,balanced,1,4,4,0,250\n2,11,5,background,balanced,5,5,4,0,700\n')
        stats = ('shadow: installed=1 enable=shadow calls=10 shadow_calls=8 pass rt=0 snapshot=0 class=1\n'
                 '  time per decision: mean 270 ns max 5474 ns over 1947 decisions\n')
        r = Session({'trace-cpu0.csv': rings, 'stats-shadow-10.txt': stats}).reduce()
        s = r['M6']['phases']['shadow']
        self.assertEqual((s['boot_decisions'], s['boot_mean_ns'], s['boot_max_ns']), (1947, 270.0, 5474.0))
        self.assertNotIn('window_mean_ns', s)
        self.assertEqual(r['M6']['ring']['unit'], 'ns')
        self.assertEqual(r['kext_records']['rows']['shadow/background']['a_on_P'], 0.5)

    def test_power(self):
        unit = 0xa0e03                                              # 1/16384 J
        energy = ''.join('time_ns=%d msr606=%#x msr611=%#x\n' % (T0 + i * 1_000_000_000, unit,
                                                                  (0xfffe0000 + i * 5 * 16384) % (1 << 32))
                         for i in range(4))                          # wraps between samples 1 and 2
        power = ('1794444547\n"ExternalConnected" = No\n"Voltage" = 12000\n"Amperage" = 18446744073709550616\n'
                 '1794444548\n"ExternalConnected" = Yes\n"Voltage" = 12500\n"Amperage" = 500\n')
        m5 = Session({'energy.txt': energy, 'power-front.txt': power}).reduce()['M5']
        self.assertAlmostEqual(m5['package']['watts'], 5.0)
        self.assertEqual((m5['battery']['watts'], m5['battery']['samples'], m5['battery']['on_ac_samples']),
                         (12.0, 1, 1))

    def test_missing_inputs_are_not_measured_and_named(self):
        r = Session({'power-front.txt': '1794444547\n"LSDisplayName"="TextEdit"\n'}).reduce()
        for k in ('M1', 'M2', 'M3', 'M4'):
            self.assertFalse(r[k]['measured'])
            self.assertIn('trace.ktrace', r[k]['missing'])
        self.assertIn('energy.txt', r['M5']['package']['missing'])
        self.assertIn('Voltage', r['M5']['battery']['missing'])
        self.assertIn('stats', r['M6']['missing'])
        self.assertIn('not measured', sr.markdown(r))

    def test_compare_differences(self):
        a = Session({'ktrace.txt': trace()}).reduce()
        b = Session({'ktrace.txt': trace(), 'snapshot.csv': snapshot([(5, 2, 6, 31, 4)])}).reduce()
        _text, diff = sr.compare(a, b)
        row = diff['rows']['M2 interactive on P']
        self.assertEqual(row['B-A'], '%+.1f pp' % (100 * (79 / 119 - 79 / 115)))
        self.assertEqual(diff['rows']['M1 interactive p50/p95/p99 us']['B-A'], '+0.0 / +0.0 / +0.0')
        json.dumps(diff)


class ChosenCore(unittest.TestCase):
    """#463 S4a: a wake-up of T pairs with T's next placement in time order across the rings; that placement's
    hint (a_cpu, last processor) is where the wake-up ran. Times sit across the 32-bit microsecond wrap."""
    T, BASE = 962, (1 << 32) - 300
    HEADER = 'cpu,seq,time_us,tid,kind,class,mode,a_cpu,b_cpu,sched_pri,flags,ticks\n'

    def rec(self, x, cpu, hint, chosen, tid=None, kind='place'):
        return '%d,%d,%d,%d,%s,interactive,balanced,%d,%d,79,0,100\n' % (
            cpu, x, (self.BASE + x) % (1 << 32), tid or self.T, kind, hint, chosen)

    def rings(self):
        d = tempfile.mkdtemp()
        a, b = Path(d, 'rings-a.csv'), Path(d, 'rings-b.csv')
        # ring b holds the CPU1/CPU4 records and is read first; file order is not time order
        b.write_text(self.HEADER + self.rec(400, 4, 5, 5) + self.rec(200, 1, 0, 1) + self.rec(250, 1, 7, 4, tid=77)
                     + '# cpu=1 lost=0\n# cpu=4 lost=2\n')
        a.write_text(self.HEADER + self.rec(100, 0, 0, 0) + self.rec(50, 0, 0, 0) + self.rec(300, 0, 2, 2)
                     + self.rec(350, 0, 9, 2, kind='leave') + self.rec(500, 2, -1, 3) + self.rec(600, 3, 3, 1)
                     + '# cpu=0 lost=0\n')
        return [b, a]

    def test_pairs_across_rings_and_the_wrap(self):
        wakes, lost = sr.ring_wakes(self.rings(), self.T)
        self.assertEqual([w[0] - wakes[0][0] for w in wakes], [0, 50, 150, 250, 350, 450, 550])
        self.assertEqual(lost, {0: 0, 1: 0, 4: 2})
        x = sr.chosen_core(wakes)[None]
        # 50->100 hint 0 hit, 100->200 hint 0 hit, 200 chose 1 ran 2, 300 chose 2 (its hint) ran 5,
        # 400 chose 5 (its hint) next hint -1: unknown, not a miss (the kernel drops the hint when the last pset
        # has no idle core); 500 chose 3 ran 3; 600 has no pair
        self.assertEqual((x['wakes'], x['unknown'], x['on_chosen'], x['misses']), (6, 1, 3, 2))
        self.assertEqual((x['miss_other_p'], x['miss_e']), (1, 1))
        self.assertEqual((x['miss_after_p_choice'], x['miss_p_to_other_p'], x['miss_p_to_e']), (2, 1, 1))
        self.assertEqual(x['miss_prev_pick'], 1)
        self.assertEqual(round(x['on_chosen_pct'], 1), 60.0)
        self.assertEqual((x['top_cpu'], round(x['top_pct'], 1)), (0, 40.0))

    def test_ktrace_switch_ins_say_where_each_wake_up_ran(self):
        wakes, _ = sr.ring_wakes(self.rings(), self.T)
        w0 = wakes[0][0]
        d = tempfile.mkdtemp()
        kt = Path(d, 'ktrace.txt')
        # T's switch-ins (ns ticks; ring times are those ticks in us): after the 400 wake-up on CPU5 (its chosen
        # core, though the next hint is -1), after 500 none (unknown); another thread's switch-in is ignored.
        base_ns = (self.BASE + 0) * 1000
        def si(x, cpu, tid):
            return '%d  1.0  MACH_SCHED  0  %x  0  4f  %x  %d(AP) WindowServer(215)\n' % ((base_ns + x * 1000) % (1 << 64), tid, 0x10, cpu)
        kt.write_text(si(60, 0, self.T) + si(110, 0, self.T) + si(210, 2, self.T) + si(310, 5, self.T)
                      + si(405, 6, 77) + si(410, 5, self.T))
        ins = sr.ktrace_switch_ins(kt, self.T, w0)
        self.assertEqual([c for _, c in ins], [0, 0, 2, 5, 5])
        x = sr.chosen_core(wakes, None, ins)[None]
        self.assertEqual((x['wakes'], x['unknown'], x['on_chosen'], x['misses']), (6, 1, 3, 2))
        self.assertEqual((x['miss_other_p'], x['miss_e']), (1, 1))
        self.assertEqual(x['ran'], {'0': 2, '2': 1, '5': 2})

    def test_windows_select_by_wake_time(self):
        ref = self.BASE + 50
        wakes, _ = sr.ring_wakes(self.rings(), self.T, ref)
        res = sr.chosen_core(wakes, [('drag', ref, ref + 150), ('drag', ref + 140, ref + 160), ('sweep', ref + 450, ref + 500)])
        self.assertEqual((res['drag']['wakes'], res['drag']['on_chosen'], res['drag']['miss_other_p']), (3, 2, 1))
        self.assertEqual((res['sweep']['wakes'], res['sweep']['on_chosen']), (1, 1))


if __name__ == '__main__':
    unittest.main()
