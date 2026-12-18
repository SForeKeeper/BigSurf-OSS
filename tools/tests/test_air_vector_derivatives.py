"""Fine vector derivatives checked with integer quad calculations."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_VECTOR_DERIVATIVE_EVIDENCE')


def rounded_integer(value):
    """Binary16 rounds integers in [2048,4096) to nearest even multiples of two."""
    if abs(value) < 2048:
        return value
    q, r = divmod(abs(value), 2)
    return (-1 if value < 0 else 1) * 2 * (q + (r != 0 and q % 2 != 0))


@unittest.skipUnless(EVIDENCE, 'set vector derivative evaluation directory')
class VectorDerivatives(unittest.TestCase):
    def test_independent_integer_quad_oracle(self):
        root = Path(EVIDENCE) / 'native-quad-vectors-v2'
        half_changed = 0
        for precision in ('float', 'half'):
            for operation in ('derivatives', 'width'):
                name = f'vector-{operation}-{precision}'
                rows = list(struct.iter_unpack('<4e', (root / f'inputs/{name}-expected.bin').read_bytes()))
                self.assertEqual(len(rows), 512)
                for y in range(8):
                    for x in range(64):
                        dx0 = 2 * (x & ~1) + 1
                        dy0 = -2 * (y & ~1) - 1
                        if precision == 'half':
                            dx = rounded_integer(((x & ~1) + 1) ** 2 - y * y) - rounded_integer((x & ~1) ** 2 - y * y)
                            dy = rounded_integer(x * x - ((y & ~1) + 1) ** 2) - rounded_integer(x * x - (y & ~1) ** 2)
                            half_changed += (dx, dy) != (dx0, dy0)
                            dx0, dy0 = dx, dy
                        expected = (dx0, y - 32, dy0, x) if operation == 'derivatives' else (abs(dx0) + abs(dy0), 32 - y + x, 0, 1)
                        self.assertEqual(rows[y * 64 + x], expected)
        self.assertGreater(half_changed, 0)

    def test_quad_neighbors_and_scissored_helpers(self):
        root = Path(EVIDENCE) / 'native-quad-vectors-v2'
        for precision in ('float', 'half'):
            for mask, clipped in [(1, False), (2, False), (3, False), (3, True)]:
                name = f'quad-vector-{precision}-{mask}' + ('-clipped' if clipped else '')
                expected = bytearray(64 * 8 * 8)
                for top in range(0, 8, 2):
                    for left in range(0, 64, 2):
                        quad = []
                        for dy, dx in [(0, 0), (0, 1), (1, 0), (1, 1)]:
                            x, y = left + dx, top + dy
                            if precision == 'float':
                                values = [3 * x + 5 * y, x * x - y * y, 0, 1]
                            else:
                                values = [x, y, x * x - y * y, -0.0 if x == 0 else x * (y - 32)]
                            quad.append(struct.pack('<4e', *values))
                        for lane, (dy, dx) in enumerate([(0, 0), (0, 1), (1, 0), (1, 1)]):
                            x, y = left + dx, top + dy
                            value = quad[lane ^ mask]
                            if clipped and not (1 <= x < 62 and 1 <= y < 6):
                                value = struct.pack('<4e', -2, 3, 4, 5)
                            expected[(y * 64 + x) * 8:(y * 64 + x + 1) * 8] = value
                self.assertEqual(expected, (root / f'inputs/{name}-expected.bin').read_bytes())

    def test_backend_execution_and_explicit_signatures(self):
        root = Path(EVIDENCE)
        names = {f'vector-{op}-{p}' for op in ('derivatives', 'width') for p in ('float', 'half')}
        names |= {f'quad-vector-{p}-{mask}{suffix}' for p in ('float', 'half') for mask, suffix in [(1, ''), (2, ''), (3, ''), (3, '-clipped')]}
        for backend, count in [('cpu', 151), ('intel', 153)]:
            report = json.loads((root / ('cpu-quad-final/results.json' if backend == 'cpu' else 'intel-quad-swap/results.json')).read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            selected = [c for c in report['cases'] if c['id'] in names]
            self.assertEqual({c['id'] for c in selected}, names)
            self.assertTrue(all(c['pass'] for c in selected))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root / 'matrix-quad-final/matrix.json').read_text())
        for op, case in [('dfdx.v2f32', 'vector-derivatives-float'), ('dfdy.v2f32', 'vector-derivatives-float'),
                         ('fwidth.v2f16', 'vector-width-half'), ('fwidth.v2f32', 'vector-width-float'),
                         ('quad_shuffle_xor.v2f32', 'quad-vector-float-3-clipped'),
                         ('quad_shuffle_xor.v4f16', 'quad-vector-half-3-clipped')]:
            for backend in ('native', 'cpu', 'intel'):
                self.assertIn(case, matrix['operations']['air:air.' + op]['passing_semantic_cases'][backend])


if __name__ == '__main__':
    unittest.main()
