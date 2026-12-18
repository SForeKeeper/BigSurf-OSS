"""Field F6/F10 (#877, #887): telemetry reducers of tools/field_reduce.py (multi-day .jsonl/.jsonl.gz rotation,
--since windowing, segment splits, RAPL pkg/core/gt/psys #907, hibernation/shutdown stops, stalls/lates, policy arms),
`bigsurf.py field export --since 30d`, and all four summary tables of tools/field-report.py.
python3 -I tools/tests/test_field_telemetry.py"""
import gzip
import importlib.util
import json
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import field_reduce as fr  # noqa: E402


def load(name, rel):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


field = load('bigsurf_field_tool_t', 'tools/field.py')
report = load('bigsurf_field_report', 'tools/field-report.py')

T0 = 1795300000


def series(t0, seconds, period, ac, disp, mwh0, drain_mw, pkg_mw=5000, c0=300, pkg_c=60, uj0=0,
           core_mw=None, gt_mw=None, psys_mw=None, **extra):
    """Samples every `period` s with the charge falling at `drain_mw`, V x I matching it, and cumulative RAPL uJ
    counters rising at the configured domain mW rates."""
    out = []
    for i in range(int(seconds // period) + 1):
        t = t0 + i * period
        mwh = mwh0 - drain_mw * (t - t0) / 3600
        line = {'t': t, 'up': t - T0 + 100, 'ac': ac, 'disp': disp, 'mwh': round(mwh), 'full_mwh': 44000,
                'soc': round(mwh / 440), 'mv': 7600, 'ma': -round(drain_mw / 7.6) if ac == 0 else 500,
                'pkg_uj': uj0 + pkg_mw * 1000 * (t - t0), 'c0': [c0, c0], 'mhz': [1800, 1600], 'pkg_c': pkg_c,
                'core_c': pkg_c + 2, 'trips': 0, 'bl': 60, 'hz': 120.0}
        if core_mw is not None:
            line['core_uj'] = uj0 + core_mw * 1000 * (t - t0)
        if gt_mw is not None:
            line['gt_uj'] = uj0 + gt_mw * 1000 * (t - t0)
        if psys_mw is not None:
            line['psys_uj'] = uj0 + psys_mw * 1000 * (t - t0)
        line.update(extra)
        out.append(line)
    return out


class Segments(unittest.TestCase):
    def test_split_by_power_display_gap_and_boot(self):
        lines = [{'ev': 'boot', 't': T0, 'boot': 'AAAA0000', 'absent': ['app', 'wifi_ps']}]
        lines += series(T0, 1800, 30, 0, 1, 40000, 6000)
        on2 = series(T0 + 1920, 1800, 30, 0, 1, 37000, 6000)   # 120 s without a sample: over two periods
        lines += on2
        lines.append({'ev': 'display', 't': T0 + 3730, 'on': 0})
        lines += series(T0 + 3730, 7200, 300, 0, 0, 34000, 400)
        lines.append({'ev': 'power', 't': T0 + 11000, 'ac': 1})
        lines += series(T0 + 11000, 600, 30, 1, 1, 33000, -20000)
        segs, gaps = fr.segments(lines)
        self.assertEqual([(s['ac'], s['disp']) for s in segs], [(0, 1), (0, 1), (0, 0), (1, 1)])
        self.assertEqual(len(gaps), 1)
        self.assertEqual(gaps[0]['gap_s'], 120)
        self.assertTrue(all(s['boot'] == 'AAAA0000' for s in segs))
        # 300 s apart with the display off is the period, not a gap
        self.assertFalse(any(g['period_s'] == 300 for g in gaps))

    def test_split_by_usage_class_and_policy_mode(self):
        lines = [{'ev': 'boot', 't': T0, 'boot': 'AAAA0000'}]
        # 300s periodic sched_mode carry-forward must not split mid-segment
        s1 = series(T0, 600, 30, 0, 1, 40000, 6000, app='browser', bl=20, hz=120.0)
        for i, x in enumerate(s1):
            if i in (0, 10, 20):
                x['sched_mode'] = 'observe'
        lines += s1
        # app change splits segment
        lines += series(T0 + 630, 600, 30, 0, 1, 38950, 8000, app='editor', bl=20, hz=120.0)
        # refresh change splits segment
        lines.append({'ev': 'mode', 't': T0 + 1260, 'what': 'refresh', 'from': '120.0', 'to': '60.0'})
        lines += series(T0 + 1260, 600, 30, 0, 1, 37600, 5000, app='editor', bl=20, hz=60.0)
        # brightness bucket change splits segment
        lines += series(T0 + 1890, 600, 30, 0, 1, 36700, 7000, app='editor', bl=85, hz=60.0)
        # policy mode switch splits segment
        lines.append({'ev': 'mode', 't': T0 + 2520, 'what': 'sched', 'from': 'observe', 'to': 'hook'})
        lines += series(T0 + 2520, 600, 30, 0, 1, 35500, 5500, app='editor', bl=85, hz=60.0, sched_mode='hook')
        segs, gaps = fr.segments(lines)
        self.assertEqual(gaps, [])
        self.assertEqual(len(segs), 5)
        aggs = [fr.aggregate(s) for s in segs]
        self.assertEqual([a['app'] for a in aggs], ['browser', 'editor', 'editor', 'editor', 'editor'])
        self.assertEqual([a['hz'] for a in aggs], [120.0, 120.0, 60.0, 60.0, 60.0])
        self.assertEqual([report.bl_bucket(a['bl']) for a in aggs],
                         ['0-25 %', '0-25 %', '0-25 %', '75-100 %', '75-100 %'])
        self.assertEqual([a['sched_mode'] for a in aggs], ['observe', 'observe', 'observe', 'observe', 'hook'])

    def test_aggregate_drain_rapl_domains_and_integral(self):
        segs, _ = fr.segments(series(T0, 3600, 30, 0, 1, 40000, 10000, pkg_mw=5000, core_mw=2500,
                                     gt_mw=1200, psys_mw=8200, c0=40, pkg_c=91, trips=2))
        a = fr.aggregate(segs[0])
        self.assertAlmostEqual(a['drain_mw'], 10000, delta=20)
        self.assertAlmostEqual(a['vi_mw'], 10000, delta=20)
        self.assertLess(abs(a['vi_vs_charge_pct']), 1)          # #877: V x I integrates to the charge drop
        self.assertAlmostEqual(a['pkg_mw'], 5000, places=3)
        self.assertAlmostEqual(a['core_mw'], 2500, places=3)
        self.assertAlmostEqual(a['gt_mw'], 1200, places=3)
        self.assertAlmostEqual(a['psys_mw'], 8200, places=3)
        self.assertAlmostEqual(a['pkg_mwh'], 5000, places=3)
        self.assertAlmostEqual(a['psys_mwh'], 8200, places=3)
        self.assertAlmostEqual(a['c0_pct'], 4.0)
        self.assertEqual(a['pkg_c_max'], 91)
        self.assertEqual(a['near_cap_s'], 121 * 30)             # every sample within 5 C of the 95 C cap
        self.assertEqual(a['trips'], 0)
        self.assertEqual(a['hz'], 120.0)

    def test_missing_battery_reading_is_not_an_empty_battery(self):
        lines = series(T0, 600, 30, 0, 1, 40000, 6000)
        for l in lines[5:10]:
            for k in ('mwh', 'soc', 'mv', 'ma'):
                l.pop(k)                                        # a failed poll: the fields are absent (#713)
        a = fr.aggregate(fr.segments(lines)[0][0])
        self.assertAlmostEqual(a['drain_mw'], 6000, delta=20)

    def test_energy_counter_reset_is_not_negative_power(self):
        lines = series(T0, 600, 30, 0, 1, 40000, 6000, core_mw=2000, gt_mw=900, psys_mw=7500)
        for k in ('pkg_uj', 'core_uj', 'gt_uj', 'psys_uj'):
            lines[-1][k] = 10                                   # the recorder restarted: counters start again
        a = fr.aggregate(fr.segments(lines)[0][0])
        self.assertAlmostEqual(a['pkg_mw'], 5000, places=3)
        self.assertAlmostEqual(a['core_mw'], 2000, places=3)
        self.assertAlmostEqual(a['gt_mw'], 900, places=3)
        self.assertAlmostEqual(a['psys_mw'], 7500, places=3)

    def test_ntp_backward_step_never_yields_negative_duration(self):
        lines = series(T0 + 28800, 300, 30, 0, 1, 40000, 6000)
        lines += series(T0 + 330, 300, 30, 0, 1, 39500, 6000)   # NTP stepped clock back 8h
        segs, _ = fr.segments(lines)
        self.assertEqual(len(segs), 2)
        self.assertTrue(all(fr.aggregate(s)['dur_s'] >= 0 for s in segs))

    def test_hibernation_and_shutdown_gap_attribution(self):
        # Same boot: display off -> 8 h S4 hibernation (hib 0->1, wake event) -> wake on battery -> clean shutdown -> reboot
        lines = [{'ev': 'boot', 't': T0, 'boot': 'AAAA0000'}]
        lines += series(T0, 600, 300, 0, 0, 40000, 300, hib=0)
        # 8 hours hibernated: wall t jumps 28800 s while up advances 10 s and hib increments 0 -> 1
        lines.append({'ev': 'wake', 't': T0 + 29400, 'up': 710, 'waketime': T0 + 29399})
        lines += series(T0 + 29400, 300, 30, 0, 1, 39600, 6000, hib=1)   # 400 mWh lost during 8 h hibernation = 50 mW
        # Clean shutdown for 4 hours: 100 mWh lost = 25 mW
        lines.append({'ev': 'exit', 't': T0 + 29710, 'clean': 1})
        lines.append({'ev': 'boot', 't': T0 + 44100, 'boot': 'BBBB1111', 'prev': 'AAAA0000', 'prev_clean': 1})
        lines += series(T0 + 44100, 300, 30, 0, 1, 39000, 6000, hib=0)
        # Daemon restart within same boot (restart=1): must not count as a shutdown
        lines.append({'ev': 'boot', 't': T0 + 44410, 'boot': 'BBBB1111', 'restart': 1})
        lines += series(T0 + 44415, 60, 30, 0, 1, 38950, 6000, hib=0)

        exp = fr.export(lines)
        self.assertEqual(exp['gaps'], [])   # hibernation gap attributed to hibernations, not unexplained gaps
        self.assertEqual(len(exp['hibernations']), 1)
        h = exp['hibernations'][0]
        self.assertEqual(h['off_s'], 28800)
        self.assertEqual(h['hib_delta'], 1)
        self.assertAlmostEqual(h['drain_mw'], (39950 - 39600) / 8.0, delta=0.1)

        shuts = [s for s in exp['shutdowns'] if not s['restart']]
        self.assertEqual(len(shuts), 1)
        self.assertEqual(shuts[0]['off_s'], 14400)
        self.assertAlmostEqual(shuts[0]['drain_mw'], (39100 - 39000) / 4.0, delta=0.1)

    def test_shutdown_drain(self):
        lines = series(T0, 300, 30, 0, 1, 30000, 6000)
        lines.append({'ev': 'exit', 't': T0 + 310, 'clean': 1})
        lines.append({'ev': 'boot', 't': T0 + 7500, 'boot': 'BBBB1111', 'prev': 'AAAA0000', 'prev_clean': 1})
        lines += series(T0 + 7510, 60, 30, 0, 1, 29300, 6000)
        stops = fr.shutdowns(lines)
        self.assertEqual(len(stops), 1)
        s = stops[0]
        self.assertEqual(s['off_s'], 7210)
        self.assertEqual(s['clean'], 1)
        self.assertAlmostEqual(s['drain_mw'], (30000 - 500 - 29300) / (7210 / 3600), delta=1)

    def test_torn_line_truncated_gz_and_duplicate_day_dedup(self):
        d = Path(tempfile.mkdtemp())
        try:
            (d / '2026-11-19.jsonl').write_text('{"t":1}\n{"t":')
            with gzip.open(d / '2026-11-18.jsonl.gz', 'wt') as f:
                f.write('{"t":0}\n')
            # Both .jsonl and .jsonl.gz exist for 2026-11-17 (interrupted rotation): keep only one
            (d / '2026-11-17.jsonl').write_text('{"t":-1}\n')
            with gzip.open(d / '2026-11-17.jsonl.gz', 'wt') as f:
                f.write('{"t":-1}\n')
            # Truncated gzip file keeps prefix lines written before the torn block
            gz_path = d / '2026-11-20.jsonl.gz'
            with gzip.open(gz_path, 'wt') as f:
                f.write(''.join(json.dumps({'t': 10 + i, 'pad': 'x' * 200}) + '\n' for i in range(50)))
            raw_gz = gz_path.read_bytes()
            gz_path.write_bytes(raw_gz[:-10])
            (d / 'notes.txt').write_text('x')
            paths = fr.telemetry_files(d)
            self.assertEqual([p.name for p in paths],
                             ['2026-11-17.jsonl', '2026-11-18.jsonl.gz', '2026-11-19.jsonl', '2026-11-20.jsonl.gz'])
            ts = [l['t'] for l in fr.read_telemetry(paths)]
            self.assertEqual(ts[:3], [-1, 0, 1])
            self.assertGreater(len(ts), 10)
            self.assertEqual([p.name for p in fr.telemetry_files(d, '2026-11-19')],
                             ['2026-11-19.jsonl', '2026-11-20.jsonl.gz'])
        finally:
            shutil.rmtree(d)


class Export(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.tdir = self.tmp / 'telemetry'
        self.tdir.mkdir()
        day1 = ([{'ev': 'boot', 't': T0, 'boot': 'AAAA0000', 'absent': ['app']}]
                + series(T0, 3600, 30, 0, 1, 40000, 8000, core_mw=2400, gt_mw=800, psys_mw=7800))
        d1, d2 = (time.strftime('%Y-%m-%d', time.localtime(T0 + k * 86400)) for k in (0, 1))
        with gzip.open(self.tdir / f'{d1}.jsonl.gz', 'wt') as f:
            f.write(''.join(json.dumps(l) + '\n' for l in day1))
        day2 = series(T0 + 86400, 3600, 300, 0, 0, 30000, 300) + [{'ev': 'rusage', 't': T0 + 90000, 'pct_core': 0.12}]
        (self.tdir / f'{d2}.jsonl').write_text(''.join(json.dumps(l) + '\n' for l in day2))

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_export_and_tables(self):
        out = self.tmp / 'export-1'
        self.assertEqual(field.export_telemetry(30, self.tdir, out, now=T0 + 2 * 86400), 0)
        data = json.loads((out / 'export.json').read_text())
        self.assertEqual(len(data['segments']), 2)
        self.assertEqual(data['absent'], ['app'])
        self.assertEqual(data['rusage_max_pct'], 0.12)
        self.assertEqual(field.export_telemetry(30, self.tdir, out, now=T0 + 2 * 86400), 2)   # never over a run
        # since 1.5 days: only the second day's samples
        out2 = self.tmp / 'export-2'
        self.assertEqual(field.export_telemetry(1.5, self.tdir, out2, now=T0 + 2 * 86400), 0)
        self.assertEqual(len(json.loads((out2 / 'export.json').read_text())['segments']), 1)

        drain = {r['state'][:2]: r for r in report.drain_rows(data['segments'])}
        self.assertAlmostEqual(drain[('on', 'active')]['drain_mw'], 8000, delta=20)
        self.assertAlmostEqual(drain[('on', 'active')]['core_mw'], 2400, places=2)
        self.assertAlmostEqual(drain[('on', 'active')]['gt_mw'], 800, places=2)
        self.assertAlmostEqual(drain[('on', 'active')]['psys_mw'], 7800, places=2)
        self.assertAlmostEqual(drain[('on', 'active')]['full_hours'], 44000 / 8000, delta=0.05)
        self.assertAlmostEqual(drain[('off', '-')]['drain_mw'], 300, delta=5)
        idle = {r['state']: r for r in report.idle_rows(data['segments'], data['shutdowns'], data['hibernations'])}
        self.assertAlmostEqual(idle['display off']['drain_mw'], 300, delta=5)
        self.assertEqual(idle['display on and idle']['segments'], 0)    # c0 30 %: active, not idle
        thermal = {r['state']: r for r in report.thermal_rows(data['segments'])}
        self.assertEqual(thermal[('battery', 'on')]['headroom_c'], 95 - 62)
        self.assertEqual(thermal[('battery', 'on')]['near_cap_min'], 0)

    def test_since_30d_cli_multiday_rotation_and_midnight_continuity(self):
        # Build a 35-day rotated fixture: days 0..33 gzipped, day 34 plain .jsonl, anchored to real current time so
        # `bigsurf.py field export --since 30d` exercises live wall-clock windowing on the development Mac.
        now = int(time.time())
        tdir = self.tmp / 'rot35' / 'telemetry'
        tdir.mkdir(parents=True)
        day_lines = {}
        # Day -34 (outside 30d window): 2 hours active
        old_t = now - 34 * 86400
        old_day = time.strftime('%Y-%m-%d', time.localtime(old_t))
        day_lines.setdefault(old_day, []).append({'ev': 'boot', 't': old_t, 'boot': 'OLD00001', 'absent': ['app', 'core_uj']})
        day_lines[old_day] += series(old_t, 7200, 30, 0, 1, 42000, 9000, pkg_mw=5000, sched_mode='observe')

        # Boot starts 31 days ago (before since_t) and stays running into day -29 so boot context carries across since_t
        pre_t = now - 31 * 86400
        pre_day = time.strftime('%Y-%m-%d', time.localtime(pre_t))
        day_lines.setdefault(pre_day, []).append({'ev': 'boot', 't': pre_t, 'boot': 'KEEP0001', 'absent': ['wifi_ps']})
        day_lines[pre_day] += series(pre_t, 1800, 30, 0, 1, 41000, 7000, sched_mode='observe', app='browser')

        # Continuous midnight-crossing segment between yesterday (.jsonl.gz) and today (.jsonl)
        # Choose a local midnight within the last 2 days
        lt = time.localtime(now)
        today_mid = now - (lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec)
        yest_day = time.strftime('%Y-%m-%d', time.localtime(today_mid - 3600))
        today_day = time.strftime('%Y-%m-%d', time.localtime(today_mid + 60))
        # Arm A yesterday: 2h active ending at 23:55, then midnight crossing 23:58 -> 00:05
        a_start = today_mid - 7200 - 120
        day_lines.setdefault(yest_day, []).append({'ev': 'boot', 't': a_start, 'boot': 'ARMB0001', 'absent': ['wifi_ps']})
        seg_yest = series(a_start, 7200, 30, 0, 1, 40000, 8000, pkg_mw=5200, core_mw=2600, gt_mw=900, psys_mw=8100,
                          sched_mode='observe', app='browser')
        # Add midnight crossing part: 23:59:00..23:59:30 in yest, 00:00:00..00:10:00 in today (continuous!)
        cross_all = series(today_mid - 60, 660, 30, 0, 1, 24000, 6000, pkg_mw=4000, core_mw=2000, gt_mw=600, psys_mw=6200,
                           sched_mode='hook', app='editor')
        day_lines[yest_day] += seg_yest + [x for x in cross_all if x['t'] < today_mid]
        day_lines.setdefault(today_day, []).extend([x for x in cross_all if x['t'] >= today_mid])

        for day, ls in day_lines.items():
            text = ''.join(json.dumps(l) + '\n' for l in ls)
            if day == today_day:
                (tdir / f'{day}.jsonl').write_text(text)
            else:
                with gzip.open(tdir / f'{day}.jsonl.gz', 'wt') as f:
                    f.write(text)

        out = self.tmp / 'cli-export'
        cmd = [sys.executable, '-I', str(ROOT / 'tools/bigsurf.py'), 'field', 'export',
               '--since', '30d', '--telemetry-dir', str(tdir), '--output', str(out)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        data = json.loads((out / 'export.json').read_text())
        self.assertEqual(data['since_days'], 30)
        # Old day (-34d) and pre-window (-31d) excluded; only yest + midnight-crossing today (2 segments, NOT split at midnight)
        self.assertEqual(len(data['segments']), 2)
        self.assertEqual(data['segments'][1]['boot'], 'ARMB0001')
        self.assertEqual(data['segments'][1]['dur_s'], 660)   # midnight crossing stayed one segment
        self.assertEqual(data['segments'][1]['days'], [yest_day, today_day])
        self.assertEqual(data['absent'], ['wifi_ps'])

        # Run tools/field-report.py CLI on the export directory and verify all 4 tables render
        rep = subprocess.run([sys.executable, '-I', str(ROOT / 'tools/field-report.py'), str(out)],
                             capture_output=True, text=True)
        self.assertEqual(rep.returncode, 0, rep.stdout + rep.stderr)
        for heading in ('Table 1:', 'Table 2:', 'Table 3:', 'Table 4:',
                        'display on and idle', 'display off', 'hibernated', 'across shutdown'):
            self.assertIn(heading, rep.stdout)

    def test_pulled_field_dir_stall_log_and_arms(self):
        # Pulled field directory with telemetry/, stall/stall.log, and arms.json
        fdir = self.tmp / 'pulled-field'
        tdir = fdir / 'telemetry'
        sdir = fdir / 'stall'
        tdir.mkdir(parents=True)
        sdir.mkdir(parents=True)
        day = time.strftime('%Y-%m-%d', time.localtime(T0))
        lines = [{'ev': 'boot', 't': T0, 'boot': 'AAAA1111'}]
        lines += series(T0, 1800, 30, 0, 1, 40000, 7000, pkg_mw=4500, psys_mw=7200, late=1, trips=0)
        lines[-1]['trips'] = 1
        lines.append({'ev': 'boot', 't': T0 + 2000, 'boot': 'BBBB2222'})
        lines += series(T0 + 2000, 1800, 30, 0, 1, 36000, 6000, pkg_mw=3900, psys_mw=6200, late=0, trips=0)
        (tdir / f'{day}.jsonl').write_text(''.join(json.dumps(l) + '\n' for l in lines))
        (fdir / 'arms.json').write_text(json.dumps({'boots': {'AAAA1111': 'arm-A', 'BBBB2222': 'arm-B'}}))

        # stall.log with 2 real everyday stalls in AAAA1111, 1 forced capture (must be excluded), 1 stall in BBBB2222
        boot_a = 'AAAA1111-0000-0000-0000-000000000000'
        boot_b = 'BBBB2222-0000-0000-0000-000000000000'
        stall_lines = [
            f'BSSTALL v1 t={T0} start pid=1 boot={boot_a} boottime={T0 - 10} numer=1 denom=1 now=10000000000 '
            f'threshold_ms=500 poll_ms=50 min_inputs=2 span_ms=100 captures=5 run={T0}',
            f'BSSTALL v1 t={T0 + 5} flips state=available now=15000000000 recorded=100 source=heads',
            f'BSSTALL v1 t={T0 + 10} console now=20000000000 uid=501',
            f'BSSTALL v1 t={T0 + 100} gap id=1 input=100000000000 newest=100200000000 inputs=4 end=100700000000 '
            f'end_total_us=5000 gap_ms=700.0 lost=0 triggered=0 how=flip power=4 displays=1 slot=0',
            f'BSSTALL v1 t={T0 + 200} gap id=2 input=200000000000 newest=200200000000 inputs=3 end=200600000000 '
            f'end_total_us=5000 gap_ms=600.0 lost=0 triggered=0 how=flip power=4 displays=1 slot=0',
            f'BSSTALL v1 t={T0 + 300} gap id=3 input=300000000000 newest=300000000000 inputs=1 end=300600000000 '
            f'end_total_us=5000 gap_ms=600.0 lost=0 triggered=1 how=forced ended=flip power=4 displays=1 slot=0',
            f'BSSTALL v1 t={T0 + 2000} start pid=2 boot={boot_b} boottime={T0 + 1990} numer=1 denom=1 now=10000000000 '
            f'threshold_ms=500 poll_ms=50 min_inputs=2 span_ms=100 captures=5 run={T0 + 2000}',
            f'BSSTALL v1 t={T0 + 2005} flips state=available now=15000000000 recorded=100 source=heads',
            f'BSSTALL v1 t={T0 + 2010} console now=20000000000 uid=501',
            f'BSSTALL v1 t={T0 + 2100} gap id=1 input=100000000000 newest=100200000000 inputs=4 end=100700000000 '
            f'end_total_us=5000 gap_ms=700.0 lost=0 triggered=0 how=flip power=4 displays=1 slot=0',
        ]
        (sdir / 'stall.log').write_text('\n'.join(stall_lines) + '\n')

        out = self.tmp / 'pulled-export'
        # Pass the parent pulled field directory directly to --telemetry-dir
        self.assertEqual(field.export_telemetry('30d', fdir, out, now=T0 + 3 * 86400), 0)
        data = json.loads((out / 'export.json').read_text())
        arms = {r['arm']: r for r in report.arm_rows(data['segments'])}
        self.assertEqual(arms['arm-A']['stalls'], 2)
        self.assertEqual(arms['arm-A']['lates'], 61)
        self.assertEqual(arms['arm-A']['trips'], 1)
        self.assertEqual(arms['arm-B']['stalls'], 1)
        self.assertEqual(arms['arm-B']['lates'], 0)
        self.assertEqual(arms['arm-B']['trips'], 0)

    def test_parse_since_durations(self):
        self.assertEqual(field.parse_since('30d'), 30)
        self.assertEqual(field.parse_since('30'), 30)
        self.assertAlmostEqual(field.parse_since('12h'), 0.5)
        self.assertAlmostEqual(field.parse_since('360m'), 0.25)
        self.assertAlmostEqual(field.parse_since('43200s'), 0.5)
        for bad in ('0d', '-5d', 'abc', ''):
            with self.assertRaises(ValueError):
                field.parse_since(bad)

    def test_prewindow_context_and_cli_arms_mapping(self):
        # Boot starts before since_t; samples after since_t inherit boot, sched_mode and absent; --arms DAY=ARM splits across days.
        tdir = self.tmp / 'arms-tdir'
        tdir.mkdir()
        now = T0 + 2 * 86400
        d0, d1 = (time.strftime('%Y-%m-%d', time.localtime(T0 + k * 86400)) for k in (0, 1))
        day0 = ([{'ev': 'boot', 't': T0, 'boot': 'CTX00001', 'absent': ['wifi_ps']}]
                + series(T0, 600, 30, 0, 1, 42000, 7000, sched_mode='observe'))
        # Continuous across since_t = T0 + 86400 (1 day back) and into d1
        day1 = series(T0 + 86400 + 60, 1800, 30, 0, 1, 38000, 6000, core_mw=2000, gt_mw=500, psys_mw=6800)
        (tdir / f'{d0}.jsonl').write_text(''.join(json.dumps(l) + '\n' for l in day0))
        (tdir / f'{d1}.jsonl').write_text(''.join(json.dumps(l) + '\n' for l in day1))
        out = self.tmp / 'arms-out'
        rc = field.export_telemetry('1d', tdir, out, now=now, arms=f'{d0}=arm-before,{d1}=arm-after')
        self.assertEqual(rc, 0)
        data = json.loads((out / 'export.json').read_text())
        self.assertEqual(len(data['segments']), 1)
        self.assertEqual(data['segments'][0]['boot'], 'CTX00001')
        self.assertEqual(data['segments'][0]['arm'], 'arm-after')
        self.assertEqual(data['segments'][0]['sched_mode'], 'observe')
        self.assertEqual(data['absent'], ['wifi_ps'])


class Tables(unittest.TestCase):
    def test_idle_classification_and_buckets(self):
        idle = fr.aggregate(fr.segments(series(T0, 1800, 30, 0, 1, 40000, 3000, c0=20, bl=10))[0][0])
        self.assertEqual(report.usage_state(idle), ('on', 'idle', '0-25 %', '120 Hz', 'absent'))
        busy = fr.aggregate(fr.segments(series(T0, 1800, 30, 0, 1, 40000, 9000, c0=400, bl=100, app='browser'))[0][0])
        self.assertEqual(report.usage_state(busy), ('on', 'active', '75-100 %', '120 Hz', 'browser'))
        rows = {r['state']: r for r in report.idle_rows([idle, busy], [])}
        self.assertAlmostEqual(rows['display on and idle']['drain_mw'], 3000, delta=10)
        self.assertIsNone(rows['hibernated']['drain_mw'])
        self.assertIsNone(rows['across shutdown']['drain_mw'])

    def test_ac_segments_are_not_battery_drain(self):
        ac = fr.aggregate(fr.segments(series(T0, 600, 30, 1, 1, 30000, -20000))[0][0])
        self.assertEqual(report.drain_rows([ac]), [])
        self.assertEqual(report.thermal_rows([ac])[0]['state'], ('AC', 'on'))

    def test_table2_four_idle_rows_and_ac_stop_exclusion(self):
        lines = [{'ev': 'boot', 't': T0, 'boot': 'B1'}]
        # 1h display on and idle @ 3000 mW
        lines += series(T0, 3600, 30, 0, 1, 40000, 3000, c0=20, hib=0)
        # 2h display off @ 400 mW
        lines.append({'ev': 'display', 't': T0 + 3630, 'on': 0})
        lines += series(T0 + 3630, 7200, 300, 0, 0, 37000, 400, hib=0)
        # 10h hibernated on battery @ 40 mW
        lines.append({'ev': 'wake', 't': T0 + 46830, 'up': 100, 'waketime': T0 + 46829})
        lines += series(T0 + 46830, 300, 30, 0, 1, 35800, 6000, c0=300, hib=1)
        # 5h shutdown on battery @ 20 mW
        lines.append({'ev': 'exit', 't': T0 + 47140, 'clean': 1})
        lines.append({'ev': 'boot', 't': T0 + 65130, 'boot': 'B2', 'prev': 'B1', 'prev_clean': 1})
        lines += series(T0 + 65130, 300, 30, 0, 1, 35200, 6000, c0=300, hib=0)
        # 4h shutdown on AC (charging +2000 mWh): must not pollute on-battery shutdown row
        lines.append({'ev': 'exit', 't': T0 + 65440, 'clean': 1})
        lines.append({'ev': 'boot', 't': T0 + 79830, 'boot': 'B3', 'prev': 'B2', 'prev_clean': 1})
        lines += series(T0 + 79830, 300, 30, 1, 1, 37000, -10000, c0=300, hib=0)

        exp = fr.export(lines)
        idle = {r['state']: r for r in report.idle_rows(exp['segments'], exp['shutdowns'], exp['hibernations'])}
        self.assertEqual(list(idle), ['display on and idle', 'display off', 'hibernated', 'across shutdown'])
        self.assertAlmostEqual(idle['display on and idle']['hours'], 1.0, places=3)
        self.assertAlmostEqual(idle['display on and idle']['drain_mw'], 3000, delta=20)
        self.assertAlmostEqual(idle['display off']['hours'], 2.0, places=3)
        self.assertAlmostEqual(idle['display off']['drain_mw'], 400, delta=5)
        self.assertAlmostEqual(idle['hibernated']['hours'], 10.0, places=3)
        self.assertAlmostEqual(idle['hibernated']['drain_mw'], 40, delta=1)
        self.assertAlmostEqual(idle['across shutdown']['hours'], 5.0, places=3)
        self.assertAlmostEqual(idle['across shutdown']['drain_mw'], 20, delta=1)

    def test_table3_policy_ab_and_active_energy_accounting(self):
        # Arm A across 2 days: 1h active on AC (pkg 9000, psys 12000) + 1h active on battery (drain 8000, pkg 6000,
        # psys 9000) + 2h idle on battery (pkg 1000, psys 2000). Active energy/h must not be diluted by the 2h idle.
        lines = [{'ev': 'boot', 't': T0, 'boot': 'A1'}]
        lines += series(T0, 3600, 30, 1, 1, 30000, -10000, pkg_mw=9000, core_mw=5000, gt_mw=1500, psys_mw=12000,
                        c0=400, arm='A', stalls=1, late=2)
        lines.append({'ev': 'power', 't': T0 + 3630, 'ac': 0})
        lines += series(T0 + 3630, 3600, 30, 0, 1, 40000, 8000, pkg_mw=6000, core_mw=3000, gt_mw=1000, psys_mw=9000,
                        c0=300, arm='A', stalls=0, hid_late=1)
        # Day 2 for Arm A: 2h idle
        lines += series(T0 + 86400, 7200, 30, 0, 1, 32000, 2000, pkg_mw=1000, core_mw=400, gt_mw=100, psys_mw=2000,
                        c0=20, arm='A', stalls=0, late=0)
        # Arm B on Day 3: 1h active on battery (drain 6000, pkg 4000, psys 7000) + 2 cap trips
        lines.append({'ev': 'boot', 't': T0 + 2 * 86400, 'boot': 'B1'})
        b_series = series(T0 + 2 * 86400, 3600, 30, 0, 1, 40000, 6000, pkg_mw=4000, core_mw=2000, gt_mw=500, psys_mw=7000,
                          c0=350, arm='B', stalls=0, late=1, trips=0)
        b_series[-2]['trips'] = 1
        b_series[-1]['trips'] = 2
        lines += b_series

        exp = fr.export(lines)
        arms = {r['arm']: r for r in report.arm_rows(exp['segments'])}
        a, b = arms['A'], arms['B']
        self.assertEqual(a['days'], 2)
        self.assertAlmostEqual(a['hours'], 4.0, places=3)
        self.assertAlmostEqual(a['active_hours'], 2.0, places=3)
        self.assertAlmostEqual(a['drain_mwh_per_h'], 8000, delta=20)      # battery active only
        self.assertAlmostEqual(a['pkg_mwh_per_h'], 7500, delta=5)         # mean of 9000 (1h AC) and 6000 (1h bat)
        self.assertAlmostEqual(a['core_mwh_per_h'], 4000, delta=5)
        self.assertAlmostEqual(a['gt_mwh_per_h'], 1250, delta=5)
        self.assertAlmostEqual(a['psys_mwh_per_h'], 10500, delta=5)
        self.assertEqual(a['stalls'], 121)                                # 121 samples with stalls=1
        self.assertEqual(a['lates'], 2 * 121 + 121)                       # 2*121 frame lates + 121 hid_late
        self.assertEqual(a['trips'], 0)

        self.assertEqual(b['days'], 1)
        self.assertAlmostEqual(b['hours'], 1.0, places=3)
        self.assertAlmostEqual(b['active_hours'], 1.0, places=3)
        self.assertAlmostEqual(b['pkg_mwh_per_h'], 4000, delta=5)
        self.assertEqual(b['stalls'], 0)
        self.assertEqual(b['lates'], 121)
        self.assertEqual(b['trips'], 2)

        # Every table row accounts for total hours consistently
        self.assertAlmostEqual(sum(r['hours'] for r in report.arm_rows(exp['segments'])),
                               sum(s['dur_s'] for s in exp['segments']) / 3600, places=6)

    def test_table4_thermal_headroom_pooled_p95_and_hours(self):
        # Segment 1: 190 samples at 55 C (0.5h? let's do 30s period -> 5670s); Segment 2: 10 samples at 92 C (core 94 C)
        # Combined N=200: 190 at 55 C + 10 at 92 C -> index int(0.95*200)=190 -> exact pooled p95 is 92 C!
        # Whereas Segment 1 (191 at 55) + Segment 2 (9 at 92) -> N=200, index 190 -> pooled p95 is 55 C (NOT 92 C from max(p95))!
        s1 = fr.aggregate(fr.segments(series(T0, 190 * 30, 30, 1, 1, 30000, -10000, pkg_c=55))[0][0])
        s2_raw = series(T0 + 10000, 8 * 30, 30, 1, 1, 30000, -10000, pkg_c=92)
        for x in s2_raw:
            x['core_c'] = 94
        s2 = fr.aggregate(fr.segments(s2_raw)[0][0])
        row = report.thermal_rows([s1, s2], cap_c=95)[0]
        self.assertEqual(row['pkg_c_max'], 92)
        self.assertEqual(row['core_c_max'], 94)
        self.assertEqual(row['pkg_c_p95'], 55.0)
        self.assertEqual(row['headroom_c'], 95 - 94)
        self.assertEqual(row['headroom_p95_c'], 95 - 55)
        self.assertAlmostEqual(row['near_cap_min'], 9 * 30 / 60, places=3)
        self.assertAlmostEqual(row['hours'], (190 * 30 + 8 * 30) / 3600, places=4)

    def test_hours_accounting_across_all_four_tables(self):
        lines = [{'ev': 'boot', 't': T0, 'boot': 'H1'}]
        lines += series(T0, 3600, 30, 0, 1, 40000, 8000, c0=300, bl=80, hz=120.0, app='browser', sched_mode='observe')
        lines.append({'ev': 'display', 't': T0 + 3630, 'on': 0})
        lines += series(T0 + 3630, 3600, 300, 0, 0, 32000, 400, c0=10, sched_mode='observe')
        lines.append({'ev': 'power', 't': T0 + 7260, 'ac': 1})
        lines += series(T0 + 7260, 1800, 30, 1, 1, 31600, -15000, c0=400, bl=50, hz=60.0, app='editor', sched_mode='hook')
        exp = fr.export(lines)

        t1 = report.drain_rows(exp['segments'])
        t2 = report.idle_rows(exp['segments'], exp['shutdowns'], exp['hibernations'])
        t3 = report.arm_rows(exp['segments'])
        t4 = report.thermal_rows(exp['segments'])

        total_h = sum(s['dur_s'] for s in exp['segments']) / 3600
        bat_h = sum(s['dur_s'] for s in exp['segments'] if s['ac'] == 0) / 3600
        self.assertAlmostEqual(sum(r['hours'] for r in t1), bat_h, places=6)
        self.assertAlmostEqual(sum(r['hours'] for r in t3), total_h, places=6)
        self.assertAlmostEqual(sum(r['hours'] for r in t4), total_h, places=6)
        self.assertAlmostEqual(next(r['hours'] for r in t2 if r['state'] == 'display off'), 1.0, places=4)

    def test_everyday_boot_without_c0_and_event_stall_late_counts(self):
        # Everyday boot without -bsp-telemetry: c0/pkg_c/core_c absent, #907 RAPL present, stall/late via events
        s_a = series(T0, 1800, 30, 0, 1, 40000, 8000, pkg_mw=5000, core_mw=2200, gt_mw=700, psys_mw=7600, arm='A')
        s_b = series(T0 + 2000, 1800, 30, 0, 1, 36000, 6000, pkg_mw=4000, core_mw=1800, gt_mw=500, psys_mw=6200, arm='B')
        for x in s_a + s_b:
            for k in ('c0', 'mhz', 'pkg_c', 'core_c'):
                x.pop(k)
        lines = [{'ev': 'boot', 't': T0, 'boot': 'EV01'}] + s_a[:5]
        lines.append({'ev': 'stall', 't': T0 + 130, 'count': 2})
        lines.append({'ev': 'late', 't': T0 + 140, 'count': 4})
        lines += s_a[5:]
        lines.append({'ev': 'boot', 't': T0 + 1990, 'boot': 'EV02'})
        lines += s_b
        exp = fr.export(lines)
        arms = {r['arm']: r for r in report.arm_rows(exp['segments'])}
        self.assertAlmostEqual(arms['A']['active_hours'], 0.5, places=3)
        self.assertAlmostEqual(arms['A']['psys_mwh_per_h'], 7600, delta=5)
        self.assertEqual(arms['A']['stalls'], 2)
        self.assertEqual(arms['A']['lates'], 4)
        self.assertEqual(arms['B']['stalls'], 0)
        self.assertEqual(arms['B']['lates'], 0)
        therm = report.thermal_rows(exp['segments'])[0]
        self.assertIsNone(therm['headroom_c'])
        self.assertAlmostEqual(therm['hours'], 1.0, places=3)


if __name__ == '__main__':
    unittest.main()
