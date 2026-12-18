"""Vector subgroup reductions, half shuffle/fill and runtime width mapping."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_SUBGROUP_VECTOR_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set subgroup vector evidence root')
class SubgroupVectors(unittest.TestCase):
    def test_exact_outputs_and_oracles(self):
        root = Path(EVIDENCE)
        expected = {'subgroup-sum2': struct.pack('<2f', 0, 1)*64,
                    'subgroup-sum3': struct.pack('<3f', 0, 1, 1)*64,
                    'subgroup-fill-half4': bytes(64*16*4),
                    'subgroup-fill-half4-windows': bytes(64*16*4)}
        cases = {c['id']: c for c in json.loads((root/'native-subgroup-vectors-v3/cases.json').read_text())['cases']}
        for name, oracle in expected.items():
            case = cases[name]
            self.assertEqual((case['threads'], case['group']), (64, 64))
            initial = (root/'native-subgroup-vectors-v3'/case['buffers'][1]['input']).read_bytes()
            self.assertEqual(initial, struct.pack('<I', 0xdeadbeef)*(len(oracle)//4))
            self.assertEqual((root/'native-subgroup-vectors-v3'/case['expected']).read_bytes(), oracle)
            for path in [root/'native-subgroup-vectors-v3/outputs'/(name+'.bin'),
                         root/'cpu-subgroup-vectors-v3'/(name+'.bin'),
                         root/'intel-subgroup-vectors-v3'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(), oracle)
        # Distinct lane/component payloads make incorrect wrap/window sources visible.
        case = cases['subgroup-fill-half4']
        source = root/'native-subgroup-vectors-v3'/case['buffers'][0]['input']
        values = struct.unpack('<512e', source.read_bytes())
        self.assertEqual(list(values), [(i*7+c*11)%127-63 for i in range(128) for c in range(4)])

    def test_full_corpus_and_coverage(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 225), ('intel', 227)]:
            rows = json.loads((root/(backend+'-subgroup-vectors-v3')/'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root/'matrix-subgroup-vectors-v3/matrix.json').read_text())
        self.assertEqual(matrix['summary']['explicit_semantic_operations_by_backend'],
                         {'native': 169, 'cpu': 169, 'intel': 169})
        self.assertEqual(matrix['summary']['operations_without_explicit_semantic_case'], 57)
        for op, case in [('air.simd_sum.v2f32', 'subgroup-sum2'),
                         ('air.simd_sum.v3f32', 'subgroup-sum3'),
                         ('air.simd_shuffle_and_fill_down.v4f16', 'subgroup-fill-half4'),
                         ('air.get_simdgroup_size.i16', 'subgroup-fill-half4')]:
            row = matrix['operations']['air:'+op]
            self.assertIn(case, row['present_in_declared_cases'])
            self.assertIn(case, row['explicit_claims'])
            self.assertFalse(row['claimed_but_absent_from_air'])

    def test_provenance(self):
        root = Path(EVIDENCE)
        stage = json.loads((root/'subgroup-vectors-stage.json').read_text())
        for name, digest in stage['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
