"""Independent storage conversions and explicit AIR rounding regressions."""
from bisect import bisect_right
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_STORAGE_FORMAT_EVIDENCE')
HALVES = tuple(struct.unpack('<e', struct.pack('<H', bits))[0] for bits in range(0x7c00))


def nearest_half(value):
    try:
        return struct.unpack('<e', struct.pack('<e', value))[0]
    except OverflowError:
        return math.copysign(math.inf, value)


def truncate_half(value):
    if math.isinf(value):return value
    return math.copysign(HALVES[bisect_right(HALVES, abs(value))-1], value)


@unittest.skipUnless(EVIDENCE, 'set storage format evidence root')
class StorageFormats(unittest.TestCase):
    def test_independent_conversion_and_canary_oracle(self):
        root = Path(EVIDENCE);corpus = root/'native-image-formats-v3'
        cases = [c for c in json.loads((corpus/'cases.json').read_text())['cases'] if c['id'].startswith('image-format-')]
        self.assertEqual(len(cases), 36)
        for case in cases:
            fmt = case['storage_image']['format'];mode = case['storage_rounding_profile']
            source_half = '-half-' in case['id']
            buffers = {b['slot']: (corpus/b['input']).read_bytes() for b in case['buffers']}
            controls = list(struct.iter_unpack('<4I',buffers[2]))
            self.assertEqual(sum(c[3] for c in controls),768)
            expected = bytearray((corpus/case['storage_image']['input']).read_bytes())
            bpp = {'rgba8unorm':4,'rgba16float':8,'rgba32float':16}[fmt]
            self.assertEqual(len(expected),1024*bpp)
            for (x,y,lod,enabled),color in zip(controls,struct.iter_unpack('<4f',buffers[0])):
                self.assertEqual(lod,0)
                if not enabled:continue
                values = [nearest_half(v) if source_half else v for v in color]
                if fmt=='rgba8unorm':
                    encoded = bytes(0 if v<=0 else 255 if v>=1 else round(Fraction(v)*255) for v in values)
                elif fmt=='rgba16float':
                    convert = nearest_half if mode=='rte' else truncate_half
                    encoded = struct.pack('<4e',*(convert(v) for v in values))
                else:encoded = struct.pack('<4f',*values)
                offset = (y*32+x)*bpp;expected[offset:offset+bpp]=encoded
            for path in [corpus/case['expected'],corpus/'outputs'/(case['id']+'.bin'),
                         root/'cpu-image-formats'/(case['id']+'.bin'),root/'intel-image-formats'/('direct-nir-'+case['id']+'.bin')]:
                self.assertEqual(path.read_bytes(),expected,str(path))

    def test_explicit_mode_failure_and_fix(self):
        root = Path(EVIDENCE);corpus = root/'native-image-formats-v3'
        baseline = json.loads((root/'image-rte-baseline-results.json').read_text())
        expected = (corpus/'outputs/image-format-rgba16float-float-u32-rte.bin').read_bytes()
        native = (corpus/'outputs/image-format-rgba16float-float-u32-native.bin').read_bytes()
        rtz = (corpus/'outputs/image-format-rgba16float-float-u32-rtz.bin').read_bytes()
        self.assertEqual(native,rtz)
        self.assertNotEqual(expected,rtz)
        for backend in ['cpu','intel']:
            self.assertEqual(baseline[backend]['mismatched_half_words'],1149)
            before = (root/('image-rte-baseline-'+backend+'.bin')).read_bytes()
            self.assertEqual(sum(a!=b for a,b in zip(struct.iter_unpack('<H',before),struct.iter_unpack('<H',expected))),1149)
            report = json.loads((root/('image-format-negative-'+backend)/'result.json').read_text())
            self.assertEqual(report['exit'],2);self.assertFalse(report['output_exists'])
            self.assertIn('explicit texture write rounding requires the bound storage format',report['stderr'])
        provenance = json.loads((corpus/'provenance.json').read_text())
        for mode in ['rte','rtz']:
            self.assertIn('-ftexture-write-rounding-mode='+mode,provenance['library_compiler_flags']['image_writes_'+mode])
            ir = (corpus/'air'/('image_writes_'+mode+'.ll')).read_text()
            self.assertIn('air.write_texture_2d.'+mode+'.v4f32',ir)
            self.assertIn('air.write_texture_2d.'+mode+'.i16.v4f16',ir)

    def test_complete_runs_and_scene_regressions(self):
        root = Path(EVIDENCE)
        for backend,count in [('cpu',315),('intel',317)]:
            rows = json.loads((root/(backend+'-image-formats')/'results.json').read_text())['cases']
            self.assertEqual(len(rows),count)
            self.assertTrue(all(r['exit']==0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']},{'float-strict-sign','half-strict-sign'})
            directory = root/('scenes-image-formats-'+backend)
            scenes = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(scenes),11)
            for scene in scenes:
                report = json.loads((directory/scene['scene']/'results.json').read_text())
                self.assertTrue(report['pass'])
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes']==0 for p in passes))
            report = json.loads((root/('perspective-'+backend+'-image-formats')/'results.json').read_text())
            self.assertFalse(report['pass']);self.assertEqual(report['different_bytes'],2)
            self.assertTrue(all(r['exit']==0 for p in report['passes'] for r in p['report']['runs']))
