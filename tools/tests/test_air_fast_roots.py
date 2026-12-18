"""Fast root oracle boundaries, lane distribution, and executed evidence."""
from decimal import Decimal, localcontext
import json
import os
from pathlib import Path
import runpy
import struct
import unittest

ROOT = Path(__file__).resolve().parents[2]
MATH = runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/fast_roots.py'))
EVIDENCE = os.environ.get('BIGSURF_FAST_ROOT_EVIDENCE')


class FastRootOracle(unittest.TestCase):
    def test_grid_and_lane_independence(self):
        grid = MATH['grid']()
        bits = [struct.unpack('<I', struct.pack('<f', x))[0] for x in grid]
        self.assertEqual(len(grid), 25654)
        self.assertEqual({b >> 23 for b in bits}, set(range(1, 255)))
        self.assertEqual(len(set(bits)), len(bits))
        for width in (1, 2, 3):
            order = MATH['indices'](width)
            for lane in range(width):
                self.assertEqual(set(order[lane::width]), set(range(len(grid))))
            if width > 1:
                self.assertTrue(all(len(set(order[i:i+width])) == width for i in range(0, len(order), width)))

    def test_rounding_ties_and_interval(self):
        with localcontext() as context:
            context.prec = 80
            one = Decimal(1)
            step = Decimal(2)**-23
            self.assertEqual(MATH['round_float'](one+step/2), 1.0)
            self.assertEqual(MATH['round_float'](one+3*step/2), float(one+2*step))
            i = MATH['grid']().index(4.0)
            r = MATH['oracle']('rsqrt')[i]
            self.assertEqual(r[0], Decimal('0.5'))
            self.assertEqual(r[1], Decimal('0.5')-2*Decimal(2)**-24)
            self.assertEqual(r[2], Decimal('0.5')+2*Decimal(2)**-24)
            s = MATH['oracle']('sqrt')[i]
            self.assertEqual(s[0], Decimal(2))
            self.assertLessEqual(s[1], s[0])
            self.assertGreaterEqual(s[2], s[0])

    def test_comparator_rejects_corrupt_output_and_reference(self):
        case = dict(id='fast-rsqrt-normal-v1', fast_root_operation='rsqrt', fast_root_width=1)
        rows = MATH['oracle']('rsqrt')
        correct = b''.join(struct.pack('<f', r[3]) for r in rows)
        compare = MATH['compare_fast_roots']
        self.assertTrue(compare(case, correct, correct))
        for value in (float('nan'), float('inf'), 0.0, -1.0, rows[0][3]*1.01):
            broken = struct.pack('<f', value)+correct[4:]
            self.assertFalse(compare(case, broken, correct))
            self.assertFalse(compare(case, correct, broken))
        with self.assertRaises(ValueError):
            compare(dict(case, id='unrelated-case'), correct, correct)

    @unittest.skipUnless(EVIDENCE, 'set fast root evidence root')
    def test_execution_and_operation_evidence(self):
        root = Path(EVIDENCE)
        corpus = root/'native-fast-roots'
        cases = json.loads((corpus/'cases.json').read_text())['cases']
        matrix = json.loads((root/'matrix-fast-roots/matrix.json').read_text())
        for operation, width in [('rsqrt', 1), ('sqrt', 1), ('sqrt', 2), ('sqrt', 3)]:
            name = f'fast-{operation}-normal-v{width}'
            case = next(c for c in cases if c['id'] == name)
            expected = (corpus/case['expected']).read_bytes()
            source = next(b for b in case['buffers'] if b['slot'] == 0)
            self.assertEqual((corpus/source['input']).read_bytes(),
                             b''.join(struct.pack('<f', x) for x in MATH['inputs'](width)))
            for path in [corpus/'outputs'/(name+'.bin'), root/'cpu-fast-roots'/(name+'.bin'),
                         root/'intel-fast-roots'/('direct-nir-'+name+'.bin')]:
                self.assertTrue(MATH['compare_fast_roots'](case, path.read_bytes(), expected), str(path))
            suffix = 'f32' if width == 1 else f'v{width}f32'
            row = matrix['operations'][f'air:air.fast_{operation}.{suffix}']
            for backend in ['native', 'cpu', 'intel']:
                self.assertIn(name, row['passing_semantic_cases'][backend])
        for backend, count, key in [('cpu', 270, 'cpu_sha256'), ('intel', 272, 'build_sha256')]:
            report = json.loads((root/(backend+'-fast-roots')/'results.json').read_text())
            prior = json.loads((root/(backend+'-aggregates')/'results.json').read_text())
            self.assertEqual(report[key], prior[key])
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in report['cases']))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']},
                             {'float-strict-sign', 'half-strict-sign'})
            self.assertIn('fast_roots.py', report['comparison_helpers_sha256'])
