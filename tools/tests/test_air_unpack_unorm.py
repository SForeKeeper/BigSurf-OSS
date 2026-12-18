"""Packed color lane isolation and exact normalized rounding."""
from fractions import Fraction
import json
import os
import runpy
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_UNPACK_EVIDENCE')


class AccuracyContract(unittest.TestCase):
    def test_documented_bound_and_scope(self):
        compare = runpy.run_path(str(Path(__file__).resolve().parents[2] /
                                    'userspace/SurfinAir/corpus/compare.py'))['compare']
        case = dict(id='unpack-unorm-float', comparison='unorm8_float_accuracy')
        for byte in range(1, 255):
            expected = struct.pack('<4f', *([byte / 255] * 4))
            bits = struct.unpack_from('<I', expected)[0]
            for direction in (-1, 1):
                inside = struct.pack('<I', bits + direction) * 4
                outside = struct.pack('<I', bits + 2 * direction) * 4
                self.assertTrue(compare(case, inside, expected))
                self.assertFalse(compare(case, outside, expected))
                self.assertFalse(compare({}, inside, expected))
        for endpoint in (0.0, 1.0):
            expected = struct.pack('<4f', *([endpoint] * 4))
            self.assertTrue(compare(case, expected, expected))
            bits = struct.unpack_from('<I', expected)[0]
            self.assertFalse(compare(case, struct.pack('<I', bits + 1) * 4, expected))
        expected = struct.pack('<4f', 0, 1 / 255, 128 / 255, 1)
        self.assertFalse(compare(case, expected[4:] + expected[:4], expected))
        self.assertFalse(compare(case, struct.pack('<4f', *([float('nan')] * 4)), expected))
        with self.assertRaises(ValueError):
            compare(dict(case, id='some-scene'), expected, expected)


@unittest.skipUnless(EVIDENCE, 'set unpack evaluation directory')
class UnpackUnorm(unittest.TestCase):
    def test_channel_domain_and_exact_rounding(self):
        root = Path(EVIDENCE) / 'native-unpack-bounded'
        for precision, float_fmt, integer_fmt in [('half', 'e', 'H'), ('float', 'f', 'I')]:
            name = 'unpack-unorm-' + precision
            words = [v[0] for v in struct.iter_unpack('<I', (root / f'inputs/{name}-0.bin').read_bytes())]
            values = [v[0] for v in struct.iter_unpack('<f', (root / f'inputs/{name}-expected.bin').read_bytes())]
            self.assertEqual(len(words), 1280)
            self.assertEqual(len(values), len(words) * 4)
            for lane in range(4):
                self.assertEqual({(w >> (8 * lane)) & 255 for w in words}, set(range(256)))
                for byte in range(256):
                    word = words[lane * 256 + byte]
                    self.assertEqual((word >> (8 * lane)) & 255, byte)
                    for neighbor in set(range(4)) - {lane}:
                        self.assertEqual((word >> (8 * neighbor)) & 255, (17, 83, 149, 251)[neighbor])
            for index, value in enumerate(values):
                byte = (words[index // 4] >> (8 * (index % 4))) & 255
                if byte in (0, 255):
                    self.assertEqual(value, byte // 255)
                    continue
                bits = struct.unpack('<' + integer_fmt, struct.pack('<' + float_fmt, value))[0]
                def decoded(code):
                    return Fraction(struct.unpack('<' + float_fmt, struct.pack('<' + integer_fmt, code))[0])
                self.assertEqual(Fraction(value), decoded(bits))
                lower = (decoded(bits - 1) + decoded(bits)) / 2
                upper = (decoded(bits) + decoded(bits + 1)) / 2
                exact = Fraction(byte, 255)
                self.assertGreaterEqual(exact, lower)
                self.assertLessEqual(exact, upper)
                if exact in (lower, upper):
                    self.assertEqual(bits % 2, 0)

    def test_backend_results_and_claims(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 137), ('intel', 139)]:
            report = json.loads((root / f'{backend}-unpack-bounded/results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},
                             {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-unpack/matrix.json').read_text())
        for precision, bits in [('half', 16), ('float', 32)]:
            for backend in ('native', 'cpu', 'intel'):
                self.assertIn('unpack-unorm-' + precision,
                              matrix['operations'][f'air:air.unpack.unorm4x8.v4f{bits}']['passing_semantic_cases'][backend])


if __name__ == '__main__':
    unittest.main()
