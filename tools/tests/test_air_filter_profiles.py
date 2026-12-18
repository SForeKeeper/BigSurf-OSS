"""Controlled weight sweep and separate 2D filter-model validation."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE = os.environ.get('BIGSURF_FILTER_PROFILE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set filter profile evaluation directory')
class FilterProfiles(unittest.TestCase):
    def test_complete_execution_and_provenance(self):
        root = Path(EVIDENCE)
        for name, count in [('filter-weight-v2', 4), ('filter-weight-validation', 8)]:
            directory = root / name
            provenance = json.loads((directory / 'provenance.json').read_text())
            self.assertTrue(provenance['diagnostic_only'])
            self.assertEqual(provenance['source_sha256'], provenance['compiled_source_sha256'])
            for path, digest in json.loads((directory / 'files.json').read_text()).items():
                self.assertEqual(hashlib.sha256((directory / path).read_bytes()).hexdigest(), digest)
            native = json.loads((directory / 'native.json').read_text())['cases']
            self.assertEqual(len(native), count)
            self.assertTrue(all(c['completed'] and c['bytes'] == 33024 * 8 for c in native))
            for backend in ('cpu', 'intel'):
                runs = json.loads((directory / backend / 'runs.json').read_text())['runs']
                self.assertEqual({r['id'] for r in runs}, {c['id'] for c in native})
                self.assertTrue(all(r['exit'] == 0 for r in runs))

    def test_axis_sweep_and_separate_2d_validation(self):
        root = Path(EVIDENCE)
        report = json.loads((root / 'filter-profiles-analysis.json').read_text())
        self.assertTrue(report['diagnostic_only'])
        for backend, cases in report['sweep'].items():
            self.assertEqual(len(cases), 4)
            for case in cases.values():
                self.assertEqual(case['samples'], 33024)
                self.assertEqual(case['model_differences'], 0)
                self.assertEqual(case['unique_values'], 32769 if backend == 'cpu' else 257)
            for fmt in ('rgba8unorm', 'rgba16float'):
                self.assertEqual(cases['x-' + fmt], cases['y-' + fmt])
        validation = report['validation']
        for index in range(4):
            native = validation['native'][f'{index}-rgba8unorm']
            self.assertEqual(native['model_differences']['quantized_fixed4'], 0)
            intel = validation['intel'][f'{index}-rgba16float']
            self.assertEqual(intel['model_differences']['quantized_exact'], 0)
        # Distinctive patterns reject the simpler model; constants alone cannot.
        self.assertGreater(validation['native']['0-rgba8unorm']['model_differences']['quantized_exact'], 30000)
        self.assertEqual([validation['native'][f'{i}-rgba16float']['model_differences']['quantized_half_rne']
                          for i in range(4)], [17, 567, 55, 0])
        self.assertLess(max(c['maximum_ideal_error'] for c in validation['cpu'].values()), 1.4e-7)
        scene = json.loads((root / 'sampling-final-text-scale-2x-cpu/results.json').read_text())
        self.assertFalse(scene['pass'])
        self.assertEqual(scene['different_bytes'], 15)


if __name__ == '__main__':
    unittest.main()
