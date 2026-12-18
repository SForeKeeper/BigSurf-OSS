"""Exhaustive short input and half truth-value fixtures, including legacy AIR."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import unittest

ROOT = Path(__file__).resolve().parents[2]
DERIVE = runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/derive_half_bool.py'))['derive_half_bool']
EVIDENCE = os.environ.get('BIGSURF_SHORT_BOOL_EVIDENCE')


class DerivationShape(unittest.TestCase):
    def test_rejects_missing_or_changed_source(self):
        source = ('define void @half_bits_bool_intrinsic() {\n'
                  '  %1 = fpext half %0 to float\n'
                  '  %2 = call i1 @air.convert.u.i1.f.f32(float %1)\n'
                  '  ret void\n}\n')
        result = DERIVE(source)
        self.assertIn('@air.convert.u.i1.f.f16(half %0)', result)
        self.assertIn('%1 = fpext half %0 to float', result)
        self.assertTrue(result.endswith('declare i1 @air.convert.u.i1.f.f16(half)\n'))
        for invalid in ['', source.replace('half_bits_bool_intrinsic', 'other'),
                        source.replace('float %1)', 'float %3)'), result]:
            with self.assertRaises(ValueError):
                DERIVE(invalid)


@unittest.skipUnless(EVIDENCE, 'set short/bool evidence root')
class ShortBool(unittest.TestCase):
    def test_independent_oracles_and_outputs(self):
        root = Path(EVIDENCE); corpus = root/'native-short-bool-v3'
        cases = {c['id']: c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for name in ['short2-clamp-sweep', 'ushort2-min-sweep', 'half-bits-bool-sweep', 'half-bits-bool-intrinsic']:
            case = cases[name];data = (corpus/case['buffers'][0]['input']).read_bytes()
            if name == 'short2-clamp-sweep':
                rows = list(struct.iter_unpack('<6h', data));self.assertEqual(len(rows), 65536*8)
                values = []
                for a, b, lo0, lo1, hi0, hi1 in rows:
                    for v, lo, hi in [(a, lo0, hi0), (b, lo1, hi1)]:
                        self.assertLessEqual(lo, hi)
                        values.append(lo if v < lo else hi if v > hi else v)
                expected = struct.pack('<'+'h'*len(values), *values)
            elif name == 'ushort2-min-sweep':
                rows = list(struct.iter_unpack('<4H', data));self.assertEqual(len(rows), 65536)
                for i in [0, 1, 32767, 32768, 65534, 65535]:
                    self.assertEqual(rows[i][:2], rows[i][2:])
                values = [v for a, b, x, y in rows for v in [a if a < x else x, b if b < y else y]]
                expected = struct.pack('<'+'H'*len(values), *values)
            else:
                self.assertEqual(data, struct.pack('<65536H', *range(65536)))
                expected = struct.pack('<65536I', *[0 if bits in (0, 0x8000) else 1 for bits in range(65536)])
            initial = (corpus/case['buffers'][1]['input']).read_bytes()
            self.assertNotEqual(initial, expected)
            self.assertEqual((corpus/case['expected']).read_bytes(), expected)
            for path in [corpus/'outputs'/(name+'.bin'), root/'cpu-short-bool-v3'/(name+'.bin'),
                         root/'intel-short-bool-v3'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(), expected)

    def test_derived_air_and_provenance(self):
        root = Path(EVIDENCE);corpus = root/'native-short-bool-v3'
        source = corpus/'air/half_bool_intrinsic-input.ll'
        derived = corpus/'air/half_bool_intrinsic-derived.ll'
        self.assertEqual(DERIVE(source.read_text()), derived.read_text())
        compiled = (corpus/'air/half_bool_intrinsic.ll').read_text()
        self.assertIn('call i1 @air.convert.u.i1.f.f16(', compiled)
        self.assertNotIn('call i1 @air.convert.u.i1.f.f32(', compiled)
        provenance = json.loads((corpus/'provenance.json').read_text())['derived_air']['half_bool_intrinsic']
        for path, key in [(source, 'input_sha256'), (derived, 'derived_sha256')]:
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), provenance[key])
        stage = json.loads((root/'short-bool-stage.json').read_text())
        for name, digest in stage['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)

    def test_full_regression_and_signature_coverage(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 229), ('intel', 231)]:
            rows = json.loads((root/(backend+'-short-bool-v3')/'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})
        matrix = json.loads((root/'matrix-short-bool/matrix.json').read_text())
        self.assertEqual(matrix['summary']['explicit_semantic_operations_by_backend'],
                         {'native': 172, 'cpu': 172, 'intel': 172})
        self.assertEqual(matrix['summary']['operations_without_explicit_semantic_case'], 54)
        for op, case in [('air.clamp.s.v2i16', 'short2-clamp-sweep'),
                         ('air.min.u.v2i16', 'ushort2-min-sweep'),
                         ('air.convert.u.i1.f.f16', 'half-bits-bool-intrinsic')]:
            row = matrix['operations']['air:'+op]
            self.assertIn(case, row['present_in_declared_cases'])
            self.assertIn(case, row['explicit_claims'])
            self.assertFalse(row['claimed_but_absent_from_air'])


if __name__ == '__main__':
    unittest.main()
