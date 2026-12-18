"""Exact division boundaries, exhaustive significands and captured shader inputs."""
import bisect
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_HALF_DIVISION_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set half division evidence directory')
class HalfDivision(unittest.TestCase):
    def test_boundary_oracle_and_corpus(self):
        root = Path(EVIDENCE)
        corpus = root / 'native-half-refined'
        # Search the exact binary16 lattice, independently of float division.
        lattice = [Fraction(struct.unpack('<e', struct.pack('<H', h))[0])
                   for h in range(0x7c00)] + [Fraction(65536)]
        values = struct.iter_unpack('<ff', (corpus / 'inputs/half-division-boundary-0.bin').read_bytes())
        expected = bytearray()
        for a, b in values:
            ratio = abs(Fraction(a) / Fraction(b))
            upper = bisect.bisect_left(lattice, ratio)
            if upper == len(lattice):
                bits = 0x7c00
            elif lattice[upper] == ratio or upper == 0:
                bits = upper
            else:
                lo, hi = ratio - lattice[upper - 1], lattice[upper] - ratio
                bits = upper if hi < lo or (hi == lo and upper % 2 == 0) else upper - 1
            if math.copysign(1, a) != math.copysign(1, b):
                bits |= 0x8000
            expected.extend(struct.pack('<f', struct.unpack('<e', struct.pack('<H', bits))[0]))
        self.assertEqual(len(expected), 80)
        self.assertEqual(expected, (corpus / 'inputs/half-division-boundary-expected.bin').read_bytes())
        for backend, count in [('cpu', 132), ('intel', 134)]:
            report = json.loads((root / f'{backend}-half-refined/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},
                             {'float-strict-sign', 'half-strict-sign'})
            case = next(c for c in report['cases'] if c['id'] == 'half-division-boundary')
            self.assertTrue(case['pass'])

    def test_exhaustive_significands(self):
        root = Path(EVIDENCE) / 'half-division-sweep'
        for backend in ('cpu-refined', 'intel-refined'):
            runs = json.loads((root / backend / 'runs.json').read_text())['runs']
            self.assertEqual({r['id'] for r in runs}, {'normal', 'normal-subnormal', 'underflow'})
            for run in runs:
                self.assertEqual(run['exit'], 0)
                actual = (root / backend / (run['id'] + '.bin')).read_bytes()
                self.assertEqual(len(actual), 1024 * 1024 * 4)
                self.assertEqual(hashlib.sha256(actual).hexdigest(), run['output_sha256'])
                self.assertEqual(actual, (root / (run['id'] + '-expected.bin')).read_bytes())
                self.assertEqual(actual, (root / 'outputs' / (run['id'] + '.bin')).read_bytes())

    def test_captured_strict_inputs(self):
        root = Path(EVIDENCE) / 'coverage-compute'
        for backend in ('cpu-refined', 'intel-refined'):
            runs = json.loads((root / backend / 'runs.json').read_text())['runs']
            self.assertEqual(len(runs), 12)
            self.assertTrue(all(r['exit'] == 0 for r in runs))
            strict = [r for r in runs if '-strict-' in r['id']]
            self.assertEqual(len(strict), 6)
            for run in strict:
                actual = (root / backend / (run['id'] + '.bin')).read_bytes()
                self.assertGreater(len(actual), 0)
                self.assertEqual(hashlib.sha256(actual).hexdigest(), run['output_sha256'])
                self.assertEqual(actual, (root / 'outputs' / (run['id'] + '.bin')).read_bytes())


if __name__ == '__main__':
    unittest.main()
