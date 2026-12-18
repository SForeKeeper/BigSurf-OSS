"""Verify the measured shadow filter cause while retaining the scene failure."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

EVIDENCE = os.environ.get('BIGSURF_SHADOW_FILTER_EVIDENCE')

@unittest.skipUnless(EVIDENCE, 'set shadow filter evidence root')
class ShadowFilter(unittest.TestCase):
    def test_filter_and_opacity_reconstruction(self):
        root = Path(EVIDENCE)
        analyzer = Path(__file__).resolve().parents[2] / 'userspace/SurfinAir/corpus/analyze_shadow_filter.py'
        subprocess.run([sys.executable, '-I', str(analyzer), '--evaluation', str(root)], check=True)
        report = json.loads((root / 'shadow-coordinate-probe-per/filter-analysis.json').read_text())
        for backend in ('native', 'cpu', 'intel'):
            row = report[backend]
            self.assertEqual(row['pixels'], 25956)
            self.assertEqual(row['model_errors']['sample_times_alpha'], 0)
            expected = {'continuous': 3772, 'quantized256': 3772, 'fixed4': 0} if backend == 'native' else {'continuous': 0, 'quantized256': 0, 'fixed4': 3772}
            for model, errors in expected.items():
                self.assertEqual(row['model_errors'][model], errors)

    def test_constant_texture_isolation(self):
        root = Path(EVIDENCE) / 'shadow-texture-isolation'
        cases = json.loads((root / 'results.json').read_text())['cases']
        self.assertEqual({(c['slot'], c['value']) for c in cases}, {(s, v) for s in (3, 9) for v in (0, 128, 255)})
        for case in cases:
            self.assertEqual(case['native_initial_differences'], 0)
            self.assertEqual(case['different_channels'], [0, 0, 0, 0 if case['slot'] == 3 else 3600])
            directory = root / f"slot{case['slot']}-{case['value']}"
            for run in case['native_runs']:
                self.assertEqual(run['exit'], 0)
                self.assertEqual(hashlib.sha256((directory / Path(run['argv'][3]).name).read_bytes()).hexdigest(), run['sha256'])

if __name__ == '__main__':
    unittest.main()
