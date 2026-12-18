"""Timing evidence retains matched outputs and distinguishes actual cache hits."""
import hashlib
import json
import os
from pathlib import Path
import re
import statistics
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_COMPUTE_TIMING_ROOT')
TIMING_DIRECTORY = os.environ.get('BIGSURF_COMPUTE_TIMING_DIRECTORY', 'compute-timing-fill')


@unittest.skipUnless(EVIDENCE, 'set BIGSURF_COMPUTE_TIMING_ROOT')
class ComputeTiming(unittest.TestCase):
    def test_samples_have_correctness_provenance(self):
        root = Path(EVIDENCE) / TIMING_DIRECTORY
        report = json.loads((root / 'results.json').read_text())
        self.assertEqual(report['samples_per_route'], 5)
        self.assertEqual(len(report['rows']), 15)
        outputs = set()
        for row in report['rows']:
            sample = root / f"sample-{row['sample']}"
            source = sample / 'results.json'
            correctness = json.loads(source.read_text())
            self.assertTrue(correctness['pass'])
            self.assertEqual(hashlib.sha256(source.read_bytes()).hexdigest(), row['correctness_report_sha256'])
            case = next(c for c in correctness['cases'] if c['route'] == row['route'])
            raw = (sample / (row['route'] + '-bigsurf-fill.bin')).read_bytes()
            digest = hashlib.sha256(raw).hexdigest()
            self.assertEqual(digest, row['actual_sha256'])
            self.assertEqual(digest, case['expected_sha256'])
            self.assertEqual(digest, case['native_sha256'])
            stdout = sample / (row['route'] + '-bigsurf-fill.stdout')
            self.assertEqual(hashlib.sha256(stdout.read_bytes()).hexdigest(), row['stdout_sha256'])
            measured = [json.loads(line[7:]) for line in stdout.read_text().splitlines() if line.startswith('timing=')]
            self.assertEqual(measured, [row['timing']])
            outputs.add(digest)
        self.assertEqual(len(outputs), 1)

    def test_cache_feedback_and_reported_medians(self):
        report = json.loads((Path(EVIDENCE) / TIMING_DIRECTORY / 'results.json').read_text())
        self.assertEqual(report['environment']['MESA_SHADER_CACHE_DISABLE'], 'true')
        for route, summary in report['median_ns'].items():
            rows = [r['timing'] for r in report['rows'] if r['route'] == route]
            self.assertEqual(len(rows), 5)
            for row in rows:
                self.assertEqual(row['first_feedback_flags'] & 3, 1)
                self.assertEqual(row['repeat_feedback_flags'] & 3, 3)
                self.assertGreater(row['timestamp_valid_bits'], 0)
                self.assertGreater(row['timestamp_period_ns'], 0)
            for field in ('frontend_prepare_ns', 'first_pipeline_ns', 'repeat_pipeline_ns', 'gpu_interval_ns'):
                self.assertTrue(all(r[field] > 0 for r in rows))
                self.assertEqual(summary[field], statistics.median(r[field] for r in rows))
            self.assertEqual(summary['repeat_application_cache_hits'], 5)

    def test_normal_execution_has_no_timing_queries_report(self):
        root = Path(EVIDENCE) / 'compute-timing-disabled'
        report = json.loads((root / 'results.json').read_text())
        self.assertTrue(report['pass'])
        self.assertEqual(len(report['cases']), 3)
        for case in report['cases']:
            self.assertNotIn('timing=', (root / (case['route'] + '-bigsurf-fill.stdout')).read_text())

    def test_matched_fill_bound_preserves_tail(self):
        root = Path(EVIDENCE) / 'compute-fill-bound'
        report = json.loads((root / 'results.json').read_text())
        case = json.loads((root / 'case.json').read_text())
        self.assertEqual(case['threads'], 65600)
        self.assertEqual(case['group'], 64)
        expected = b''.join(struct.pack('<I', 3*i+7) for i in range(65536)) + bytes([0xa5])*256
        self.assertEqual((root / 'expected.bin').read_bytes(), expected)
        self.assertEqual({r['route'] for r in report['rows']}, {'direct-nir', 'local-spirv', 'system-spirv'})
        for row in report['rows']:
            self.assertEqual(row['exit'], 0)
            self.assertTrue(row['pass'] and row['tail_unchanged'])
            self.assertEqual((root / (row['route'] + '.bin')).read_bytes(), expected)

    def test_codegen_records_all_routes_and_no_spills(self):
        root = Path(EVIDENCE) / 'compute-codegen-matched'
        report = json.loads((root / 'results.json').read_text())
        self.assertTrue(report['pass'])
        pattern = r'SIMD(\d+) shader: (\d+) instructions\. (\d+) loops\. (\d+) cycles\. (\d+):(\d+) spills:fills, (\d+) sends,.*GRF registers: (\d+)\..*Compacted (\d+) to (\d+) bytes'
        self.assertEqual(len(report['cases']), 3)
        for case in report['cases']:
            rows = re.findall(pattern, (root / (case['route'] + '-bigsurf-fill.stderr')).read_text())
            self.assertEqual(len(rows), 1)
            simd, instructions, loops, cycles, spills, fills, sends, grf, before, after = map(int, rows[0])
            self.assertEqual((simd, loops, spills, fills, sends, grf), (16, 0, 0, 0, 2, 128))
            self.assertEqual(instructions, 29 if case['route'] == 'direct-nir' else 28)
            self.assertGreater(cycles, 0)  # Compiler estimate, not a hardware cycle measurement.
            self.assertGreater(before, after)


if __name__ == '__main__':
    unittest.main()
