"""Three-input maximum: integer ordering oracle and backend regression evidence."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_MAX3_EVIDENCE')


def maximum_bits(row, width):
    sign = 1 << (width-1)
    mask = (1 << width)-1
    infinity = 0x7c00 if width == 16 else 0x7f800000
    numeric = [v for v in row if (v & (sign-1)) <= infinity]
    if not numeric:
        return 0x7e00 if width == 16 else 0x7fc00000
    # IEEE magnitudes ascend for positives and descend for negatives.
    value = sorted(numeric, key=lambda v: (~v & mask) if v & sign else v | sign)[-1]
    return 0 if value & (sign-1) == 0 else value


class Oracle(unittest.TestCase):
    def test_boundaries(self):
        for row, expected in [((0x7e01, 0xbc00, 0x3c00), 0x3c00),
                              ((0x7e01, 0xfe02, 0x7c01), 0x7e00),
                              ((0xfc00, 0x8001, 0x8000), 0),
                              ((0xfc00, 0xfbff, 0xbc00), 0xbc00),
                              ((0x7c00, 0x7e01, 0x7bff), 0x7c00)]:
            self.assertEqual(maximum_bits(row, 16), expected)


@unittest.skipUnless(EVIDENCE, 'set max3 evidence root')
class Max3Evidence(unittest.TestCase):
    def test_inputs_oracles_and_all_three_backends(self):
        root = Path(EVIDENCE); corpus = root/'native-max3'
        cases = {c['id']: c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for name, width, count, fmt in [('half-max3-grid', 16, 198336, 'H'),
                                       ('float-fast-max3-grid', 32, 66048, 'I')]:
            case = cases[name]
            rows = list(struct.iter_unpack('<3'+fmt, (corpus/case['buffers'][0]['input']).read_bytes()))
            self.assertEqual(len(rows), count)
            if width == 16:
                for operand in range(3):
                    self.assertEqual([rows[3*i+operand][operand] for i in range(65536)], list(range(65536)))
            else:
                self.assertTrue(all((v & 0x7fffffff) == 0 or 0x800000 <= (v & 0x7fffffff) < 0x7f800000 for row in rows for v in row))
            expected = b''.join(struct.pack('<'+fmt, maximum_bits(row,width)) for row in rows)
            self.assertEqual((corpus/case['expected']).read_bytes(), expected)
            self.assertNotEqual((corpus/case['buffers'][1]['input']).read_bytes(), expected)
            for output in [corpus/'outputs'/(name+'.bin'), root/'cpu-max3-bit'/(name+'.bin'),
                           root/'intel-max3-bit'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(output.read_bytes(), expected)

    def test_corpus_matrix_and_scenes(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu',231), ('intel',233)]:
            rows = json.loads((root/(backend+'-max3-bit')/'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign','half-strict-sign'})
            suffix = 'cpu-v2' if backend == 'cpu' else 'intel'
            scenes = json.loads((root/('scenes-max3-bit-'+suffix)/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),11)
            self.assertTrue(all(r['exit'] == 0 and r['pass'] and r['has_report'] for r in scenes))
        matrix = json.loads((root/'matrix-max3/matrix.json').read_text())
        self.assertEqual(matrix['summary']['explicit_semantic_operations_by_backend'], {'native':176,'cpu':176,'intel':176})
        self.assertEqual(matrix['summary']['operations_without_explicit_semantic_case'],50)
        for op in ['air:air.fmax3.f16','air:air.fast_fmax3.f32','llvm:select','llvm:bitcast']:
            row = matrix['operations'][op]
            self.assertTrue(row['present_in_declared_cases'])
            self.assertFalse(row['claimed_but_absent_from_air'])

    def test_provenance(self):
        root = Path(EVIDENCE)
        stage = json.loads((root/'max3-stage.json').read_text())
        for path, digest in stage['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/path).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
