"""Captured coverage reproduction and interpolation diagnostics."""
import hashlib
import json
import os
from pathlib import Path
import unittest

PROBE=os.environ.get('BIGSURF_COVERAGE_PROBE')

@unittest.skipUnless(PROBE,'set coverage probe directory')
class CoverageProbe(unittest.TestCase):
    def test_integrity_and_reconstructed_capture(self):
        root=Path(PROBE);report=json.loads((root/'analysis.json').read_text())
        for name,digest in json.loads((root/'files.json').read_text()).items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(),digest,name)
        self.assertTrue(report['diagnostic_only'])
        self.assertEqual(set(report['backends']),{'native','cpu','intel'})
        for name,backend in report['backends'].items():
            self.assertTrue(backend['reproduced_captured_shader'],name)
            self.assertEqual(backend['covered_pixels'],8554)
            self.assertEqual(backend['channels']['uv'][2]['different'],0)
            self.assertEqual(backend['channels']['uv'][3]['different'],0)
        provenance=json.loads((root/'provenance.json').read_text())
        self.assertEqual(provenance['maintained_probe_sha256'],provenance['compiled_probe_sha256'])

    def test_input_and_formula_disagreements_are_distinct(self):
        report=json.loads((Path(PROBE)/'analysis.json').read_text())['backends']
        for backend in ('cpu','intel'):
            self.assertGreater(report[backend]['channels']['uv'][0]['different'],0)
            self.assertGreater(report[backend]['channels']['uv'][1]['different'],0)
        for backend in ('native','cpu'):
            self.assertEqual(report[backend]['formula_different'],0)
            self.assertEqual(report[backend]['formula_maximum_error'],0)
        self.assertEqual(report['intel']['formula_different'],58)
        self.assertEqual(report['intel']['formula_maximum_error'],2**-11)

if __name__=='__main__':unittest.main()
