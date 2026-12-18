"""Exact texel/quarter-weight sampling and captured-scene regression evidence."""
from fractions import Fraction
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_HALF_SAMPLING_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set half sampling evaluation directory')
class HalfSampling(unittest.TestCase):
    def test_exact_sample_rounding_intervals(self):
        root = Path(EVIDENCE) / 'native-half-sampling-v2'
        cases = json.loads((root / 'cases.json').read_text())['cases']
        lattice = [Fraction(struct.unpack('<e', struct.pack('<H', code))[0]) for code in range(0x3c02)]
        for mode in ('nearest', 'linear'):
            case = next(c for c in cases if c['id'] == f'half-sample-{mode}-precision')
            texture = case['textures'][0]
            data = (root / texture['input']).read_bytes()
            self.assertEqual([set(data[c::4]) for c in range(4)], [set(range(256))] * 4)
            expected = (root / case['expected']).read_bytes()
            self.assertEqual(len(expected), 64 * 8 * 4 * 2)
            for y in range(8):
                for x in range(64):
                    for c in range(4):
                        if mode == 'nearest':
                            exact = Fraction(data[(y * 64 + x) * 4 + c], 255)
                        else:
                            total = sum(data[((y * 2 + dy) * 128 + x * 2 + dx) * 4 + c]
                                        for dy in range(2) for dx in range(2))
                            exact = Fraction(total, 1020)
                        code = struct.unpack_from('<H', expected, ((y * 64 + x) * 4 + c) * 2)[0]
                        if exact in (0, 1):
                            self.assertEqual(lattice[code], exact)
                            continue
                        low = (lattice[code - 1] + lattice[code]) / 2
                        high = (lattice[code] + lattice[code + 1]) / 2
                        self.assertGreaterEqual(exact, low)
                        self.assertLessEqual(exact, high)
                        if exact in (low, high):
                            self.assertEqual(code % 2, 0)

    def test_backend_regressions(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 139), ('intel', 141)]:
            result = json.loads((root / f'{backend}-half-sampling-final/results.json').read_text())
            self.assertEqual(len(result['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in result['cases']))
            self.assertEqual({c['id'] for c in result['cases'] if not c['pass']},
                             {'float-strict-sign', 'half-strict-sign'})
        for scene, difference in [('text-scale-2x', 15), ('gradient', 2164), ('transform', 106), ('text-scale-1x', 0)]:
            result = json.loads((root / f'sampling-final-{scene}-cpu/results.json').read_text())
            self.assertEqual(result['different_bytes'], difference)
            self.assertEqual(result['pass'], difference == 0)
            self.assertTrue(all(r['exit'] == 0 for p in result['passes'] for r in p['report']['runs']))
        gradient = json.loads((root / 'sampling-final-gradient-cpu/results.json').read_text())
        self.assertEqual([p['report']['different_defined_bytes'] for p in gradient['passes']], [0, 67, 2164])

    def test_half_probe_isolates_conversion_and_filtering(self):
        root = Path(EVIDENCE) / 'text-half-probe'
        native = (root / 'native-0.rgba16').read_bytes()
        self.assertEqual(native, (root / 'native-1.rgba16').read_bytes())
        for backend, count in [('cpu', 2376), ('cpu-float', 1552), ('cpu-rne', 1956), ('cpu-final', 68)]:
            actual = (root / backend / 'ca-text-scale-2x-36.rgba16').read_bytes()
            self.assertEqual(len(actual), len(native))
            self.assertEqual(sum(actual[i:i + 2] != native[i:i + 2] for i in range(0, len(actual), 2)), count)
        truncated = (root / 'cpu-float/ca-text-scale-2x-36.rgba16').read_bytes()
        self.assertTrue(all(a[0] <= b[0] for a, b in zip(struct.iter_unpack('<e', truncated), struct.iter_unpack('<e', native))))


if __name__ == '__main__':
    unittest.main()
