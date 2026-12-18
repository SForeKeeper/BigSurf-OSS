"""Unsigned texture resource formats and full returned-bit preservation."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE = os.environ.get('BIGSURF_UINT_TEXTURE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set unsigned texture evidence root')
class UnsignedTexture(unittest.TestCase):
    def test_full_bits_and_zero_extension(self):
        root=Path(EVIDENCE);corpus=root/'native-uint-texture'
        cases={c['id']:c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for bits in (8,16,32):
            name=f'texture-read-uint-{bits}';case=cases[name];texture=case['textures'][0]
            self.assertEqual((texture['width'],texture['height'],texture['slot'],texture['format']), (17,11,3,f'rgba{bits}uint'))
            source=(corpus/texture['input']).read_bytes();size=bits//8
            self.assertEqual(len(source),17*11*4*size)
            # Recover each channel's original bytes directly; no floating oracle.
            expected=bytearray()
            for texel in range(17*11):
                channels=[source[(texel*4+c)*size:(texel*4+c+1)*size]+bytes(4-size) for c in range(4)]
                for byte in range(4):
                    expected.extend(channel[byte] for channel in channels)
            self.assertEqual((corpus/case['expected']).read_bytes(),expected)
            for output in [corpus/'outputs'/(name+'.bin'), root/'cpu-uint-texture'/(name+'.bin'),
                           root/'intel-uint-texture'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(output.read_bytes(),expected)
            self.assertNotEqual(expected,bytes(len(expected)))

    def test_regression_and_signature(self):
        root=Path(EVIDENCE)
        for backend,count in [('cpu',234),('intel',236)]:
            rows=json.loads((root/(backend+'-uint-texture')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})
            scenes=json.loads((root/('scenes-uint-texture-'+backend)/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),11)
            self.assertTrue(all(r['exit']==0 and r['pass'] and r['has_report'] for r in scenes))
        matrix=json.loads((root/'matrix-uint-texture/matrix.json').read_text())
        self.assertEqual(matrix['summary']['explicit_semantic_operations_by_backend'],{'native':177,'cpu':177,'intel':177})
        self.assertEqual(matrix['summary']['operations_without_explicit_semantic_case'],49)
        row=matrix['operations']['air:air.read_texture_2d.u.v4i32']
        self.assertEqual(set(row['present_in_declared_cases']),{f'texture-read-uint-{b}' for b in (8,16,32)})
        self.assertFalse(row['claimed_but_absent_from_air'])

    def test_provenance(self):
        root=Path(EVIDENCE);stage=json.loads((root/'uint-texture-stage.json').read_text())
        for name,digest in stage['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(),digest)


if __name__=='__main__':
    unittest.main()
