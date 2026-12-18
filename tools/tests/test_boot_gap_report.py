"""Boot gap UTC and monotonic launch correlation regressions (#705)."""
import importlib.util
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('boot_gap_report', ROOT / 'tools/boot-gap-report.py')
B = importlib.util.module_from_spec(spec)
spec.loader.exec_module(B)


class BootGapReportTests(unittest.TestCase):
    def test_r21_header_utc_is_independent_of_the_timezone_field(self):
        for tz_minutes in (0, 480, -480):
            with self.subTest(tz_minutes=tz_minutes), tempfile.TemporaryDirectory() as d:
                raw = struct.pack('<IIQQIiII', 1, 1, 242378397749, 1794916787, 549079, tz_minutes, 0, 1)
                path = Path(d) / 'h.ktrace'
                path.write_bytes(struct.pack('<IIQ', 0x55aa0300, 1, len(raw)) + raw)
                metadata = B.trace_metadata(path)
                self.assertEqual(metadata['timezone_minutes'], tz_minutes)
                self.assertAlmostEqual(metadata['wall_s'], 1794916787.549079, places=5)

    def test_a_boot_clock_step_does_not_shift_native_launch_or_hide_recorder_gap(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            (out / 'summary.json').write_text(json.dumps({'boots': [{'boot_uuid': 'same-boot'}]}))
            (out / 'trace.txt').write_text(
                '1000000000 0 MACH_WAIT 0 0 0 0 a 0 WindowServer(7)\n'
                '3000000000 0 MACH_WAIT 0 0 0 0 a 0 WindowServer(7)\n')
            (out / 'stall.log').write_text(
                'BSSTALL v1 t=29800.0 start boot=same-boot pid=1 now=1000000000 numer=1 denom=1\n'
                'BSSTALL v1 t=1001.1 flips state=available source=heads now=1100000000\n'
                'BSSTALL v1 t=1001.2 console now=1200000000 uid=88\n'
                'BSSTALL v1 t=1001.3 console now=1300000000 uid=501\n'
                'BSSTALL v1 t=1002.0 trigger id=5 input=1420000000 capture=cap-test-5\n'
                'BSSTALL v1 t=1002.1 gap id=5 input=1420000000 end=2100000000 how=flip end_total_us=540000\n'
                'BSSTALL v1 t=1003.0 tally now=3000000000 gaps=1\n')
            (out / 'launch-context.json').write_text(json.dumps({
                'boot_uuid': 'same-boot', 'boottime_sec': 1000, 'boottime_usec': 0,
                'helper_status': {'numer': 1, 'denom': 1}}))
            (out / 'launches.jsonl').write_text(json.dumps({
                'app': 'Safari', 'boottime_sec': 1000, 'boottime_usec': 0,
                'launch_wall': 29800, 'first_window_wall': 1002, 'window_seen': True,
                'launch_mach_s': 1.4, 'window_tick_before': 2100000000, 'window_tick_after': 2200000000}))
            with mock.patch.object(sys, 'argv', [
                    'report', '--summary', str(out / 'summary.json'), '--ktrace', str(out / 'trace.txt'),
                    '--recorder', d, '--launches', str(out / 'launches.jsonl'), '--end-s', '3',
                    '--out', str(out / 'report.json')]):
                B.main()
            report = B.load(out / 'report.json')
            self.assertEqual(report['login_s'], 1.3)
            self.assertEqual(len(report['gaps']), 1)
            self.assertEqual(report['gaps'][0]['stage'], '7: Flip arm (flip commit)')
            self.assertEqual(report['gaps'][0]['capture'], 'cap-test-5')
            launch = report['coverage']['launches'][0]
            self.assertTrue(launch['trace_clock_aligned'])
            self.assertTrue(launch['within_scheduler_event_span'])
            self.assertAlmostEqual(launch['duration_ms'], 800)
            self.assertGreater(report['coverage']['observed_clock_offset_span_s'], 28000)


if __name__ == '__main__':
    unittest.main()
