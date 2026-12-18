"""Exhaustive half roots checked against exact squared rounding intervals."""
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_HALF_ROOTS_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set half roots evaluation directory')
class HalfRoots(unittest.TestCase):
    def test_exact_rounding_intervals(self):
        root = Path(EVIDENCE) / 'native-half-roots'
        lattice = [Fraction(struct.unpack('<e', struct.pack('<H', bits))[0])
                   for bits in range(0x7c00)]
        for operation in ('sqrt', 'rsqrt'):
            name = f'half1-{operation}-exhaustive'
            values = list(struct.iter_unpack('<f', (root / f'inputs/{name}-0.bin').read_bytes()))
            answers = list(struct.iter_unpack('<f', (root / f'inputs/{name}-expected.bin').read_bytes()))
            self.assertEqual(len(values), 0x7c00 + 4)
            self.assertEqual(len(values), len(answers))
            for index, ((value,), (answer,)) in enumerate(zip(values, answers)):
                if index < 0x7c00:
                    self.assertEqual(struct.pack('<e', value), struct.pack('<H', index))
                if value == 0 or math.isinf(value):
                    expected = value if operation == 'sqrt' else math.copysign(math.inf, value) if value == 0 else 0.0
                    self.assertEqual(struct.pack('<f', answer), struct.pack('<f', expected))
                    continue
                bits = struct.unpack('<H', struct.pack('<e', answer))[0]
                self.assertEqual(float(lattice[bits]), answer)
                lower = (lattice[bits - 1] + lattice[bits]) / 2
                upper = (lattice[bits] + lattice[bits + 1]) / 2
                squared = Fraction(value) if operation == 'sqrt' else 1 / Fraction(value)
                self.assertGreaterEqual(squared, lower * lower)
                self.assertLessEqual(squared, upper * upper)
                if squared in (lower * lower, upper * upper):
                    self.assertEqual(bits % 2, 0)
        scalar = list(struct.iter_unpack('<f', (root / 'inputs/half1-sqrt-exhaustive-expected.bin').read_bytes()))
        vector = (root / 'inputs/half3-sqrt-exhaustive-expected.bin').read_bytes()
        self.assertEqual(vector, b''.join(struct.pack('<f', scalar[(row + lane) % len(scalar)][0])
                                        for row in range(len(scalar)) for lane in range(3)))

    def test_backend_execution_and_operation_coverage(self):
        root = Path(EVIDENCE)
        names = {'half1-sqrt-exhaustive', 'half3-sqrt-exhaustive', 'half1-rsqrt-exhaustive'}
        for backend, count in [('cpu', 135), ('intel', 137)]:
            report = json.loads((root / f'{backend}-half-roots-fixed/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            selected = [c for c in report['cases'] if c['id'] in names]
            self.assertEqual({c['id'] for c in selected}, names)
            self.assertTrue(all(c['pass'] for c in selected))
        matrix = json.loads((root / 'matrix-half-roots/matrix.json').read_text())
        for op, case in [('sqrt.f16', 'half1-sqrt-exhaustive'),
                         ('sqrt.v3f16', 'half3-sqrt-exhaustive'),
                         ('rsqrt.f16', 'half1-rsqrt-exhaustive')]:
            for backend in ('native', 'cpu', 'intel'):
                self.assertIn(case, matrix['operations']['air:air.' + op]['passing_semantic_cases'][backend])


if __name__ == '__main__':
    unittest.main()
