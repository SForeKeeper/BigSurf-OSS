"""Apple UNORM reference profile: exact samples, contract refusals and scenes."""
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_UNORM_PROFILE_EVIDENCE')
PROFILE = 'apple-g13-2d-unorm4'

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def decoded(data):
    return [struct.unpack('<f', bytes(map(int, pixel)))[0] for pixel in struct.iter_unpack('<4e', data)]

@unittest.skipUnless(EVIDENCE, 'set UNORM profile evaluation root')
class UnormSamplingProfile(unittest.TestCase):
    def test_independent_boundary_oracle(self):
        root = Path(EVIDENCE)
        corpus = root / 'native-unorm-profile-v2'
        cases = {c['id']: c for c in json.loads((corpus / 'cases.json').read_text())['cases']}
        for kind in ('half', 'float'):
            name = 'unorm-profile-' + kind
            case = cases[name]
            self.assertEqual(case['sampling_profile'], PROFILE)
            texels = (corpus / case['textures'][0]['input']).read_bytes()
            coordinates = list(struct.iter_unpack('<2f', (corpus / case['buffers'][0]['input']).read_bytes()))
            self.assertEqual(len(coordinates), 512)
            expected = bytearray()
            for u, v in coordinates:
                px, py = Fraction(u)*4-Fraction(1, 2), Fraction(v)*4-Fraction(1, 2)
                bx, by = math.floor(px), math.floor(py)
                wx, wy = (Fraction(math.floor((p-b)*256+Fraction(1, 2)), 256) for p, b in ((px, bx), (py, by)))
                colors = []
                for channel in range(4):
                    value = sum(Fraction(texels[(max(0, min(3, by+y))*4+max(0, min(3, bx+x)))*4+channel]) * (wx if x else 1-wx) * (wy if y else 1-wy) for y in (0, 1) for x in (0, 1))
                    colors.append(float(Fraction(math.floor(value*16+Fraction(1, 2)), 4080)))
                expected.extend(struct.pack('<4e', *colors) if kind == 'half' else struct.pack('<4e', *struct.pack('<f', colors[0])))
            for path in (corpus / case['expected'], corpus / 'outputs' / (name+'.bin'), root / 'cpu-unorm-profile-v2' / (name+'.bin'), root / 'intel-unorm-profile-v2' / ('direct-nir-'+name+'.bin')):
                self.assertEqual(path.read_bytes(), expected, str(path))

    def test_weight_sweep_and_distinct_corner_patterns(self):
        root = Path(EVIDENCE)
        weights = json.loads((root / 'filter-weight-validation/weights.json').read_text())
        corners = [(0, 255, 255, 0), (13, 71, 149, 239), (255, 0, 1, 254), (19, 19, 19, 19)]
        for backend in ('cpu', 'intel'):
            directory = root / ('unorm-profile-probes-'+backend+'-refined')
            runs = json.loads((directory / 'results.json').read_text())['runs']
            self.assertEqual(len(runs), 6)
            for run in runs:
                name = run['id'];path = directory / (name+'.bin')
                self.assertEqual(run['exit'], 0)
                self.assertEqual(run['different_bytes'], 0)
                self.assertEqual(sha(path), run['output_sha256'])
                self.assertEqual(sha(directory / (name+'.json')), run['spec_sha256'])
                actual = decoded(path.read_bytes());self.assertEqual(len(actual), 33024)
                expected = []
                if name.startswith('filter-weight-v2'):
                    for i in range(33024):
                        weight = (min(i, 32768)+64)//128
                        expected.append(((weight*255+8)//16)/4080)
                else:
                    c = corners[int(name.removeprefix('filter-weight-validation-').split('-')[0])]
                    for x, y in weights:
                        a, b = (x+64)//128, (y+64)//128
                        numerator = c[0]*(256-a)*(256-b)+c[1]*a*(256-b)+c[2]*(256-a)*b+c[3]*a*b
                        expected.append(((numerator+2048)//4096)/4080)
                self.assertEqual(actual, [struct.unpack('<f', struct.pack('<f', v))[0] for v in expected])

    def test_corpus_and_refusals(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 211), ('intel', 213)]:
            rows = json.loads((root / (backend+'-unorm-profile-v2/results.json')).read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})
            directory = root / (backend+'-unorm-profile-refusals')
            cases = json.loads((directory / 'results.json').read_text())['cases']
            self.assertEqual({r['id'] for r in cases}, {'unknown-profile', 'mip-filter', 'mip-resource', 'pixel-coordinates'})
            for row in cases:
                self.assertNotEqual(row['exit'], 0);self.assertFalse(row['output_exists'])
                self.assertIn('profile', row['stderr'])
                self.assertEqual(sha(directory / (row['id']+'.json')), row['spec_sha256'])

    def test_scene_verdicts_preserve_remaining_failures(self):
        root = Path(EVIDENCE)
        for backend in ('cpu', 'intel'):
            directory = root / ('scenes-unorm-profile-'+backend)
            summary = json.loads((directory / 'results.json').read_text())['runs']
            self.assertEqual(len(summary), 11)
            self.assertEqual({r['scene'] for r in summary if not r['pass']}, {'shadow', 'gradient', 'transform'})
            for row in summary:
                report = json.loads((directory / row['scene'] / 'results.json').read_text())
                self.assertEqual(report['sampling_profile'], PROFILE)
                passes = [x['report'] for x in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(r['exit'] == 0 for p in passes for r in p['runs']))
            shadow = directory / 'shadow/encoder-4'
            report = json.loads((shadow / 'results.json').read_text())
            self.assertEqual(report['different_defined_bytes'], 3)
            actual = (shadow / 'ca-rounded-shadow-4.bgra').read_bytes()
            native = (root / 'shadow-prefix-isolation/prefix-4-initial-0.bgra').read_bytes()
            for y in range(126):
                self.assertEqual(actual[y*1024:y*1024+206*4], native[y*1024:y*1024+206*4])

if __name__ == '__main__':
    unittest.main()
