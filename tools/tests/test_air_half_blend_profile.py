"""Shader source-over profile: coherent draws, full sweeps and scene regression."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_HALF_BLEND_PROFILE_EVIDENCE')
PROFILE = 'apple-g13-half-source-over'

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def half(x):
    return struct.unpack('<e', struct.pack('<e', x))[0]

@unittest.skipUnless(EVIDENCE, 'set half blend profile evidence root')
class HalfBlendProfile(unittest.TestCase):
    def test_exhaustive_native_equivalence(self):
        root = Path(EVIDENCE)
        for backend in ('cpu', 'intel'):
            directory = root / ('half-blend-profile-'+backend+'-final-v2')
            runs = json.loads((directory / 'results.json').read_text())['runs']
            self.assertEqual({r['id'] for r in runs}, {'blend-alpha-sweep-source', 'blend-alpha-sweep-blend', 'blend-color-sweep-color-low', 'blend-color-sweep-color-mid', 'blend-color-sweep-color-high'})
            pixels = 0
            for row in runs:
                self.assertEqual(row['exit'], 0);self.assertEqual(row['different_bytes'], 0)
                actual = directory / (row['id']+'.bin')
                self.assertEqual(sha(actual), row['output_sha256'])
                self.assertEqual(sha(directory / (row['id']+'.json')), row['spec_sha256'])
                group = 'blend-alpha-sweep' if row['id'].startswith('blend-alpha') else 'blend-color-sweep'
                reference = root / group / 'outputs' / (row['id'].removeprefix(group+'-')+'.bin')
                self.assertEqual(actual.read_bytes(), reference.read_bytes())
                if not row['id'].endswith('-source'):pixels += len(actual.read_bytes())//4
            self.assertEqual(pixels, 15729664)

    def test_saved_targets_and_scissor(self):
        root = Path(EVIDENCE);corpus = root / 'native-half-blend-profile-v2'
        cases = {c['id']: c for c in json.loads((corpus / 'cases.json').read_text())['cases']}
        for draws in (1, 2, 5):
            name = 'half-blend-profile-'+str(draws);case = cases[name]
            self.assertEqual(case['blend_profile'], PROFILE)
            colors = list(struct.iter_unpack('<4e', (corpus / case['buffers'][0]['input']).read_bytes()))
            expected = bytearray((corpus / case['initial_target']).read_bytes())
            for _ in range(draws):
                for y in range(1, 7):
                    for x in range(1, 62):
                        i = y*64+x;s = [max(0,min(1,v)) for v in colors[i]];factor = half(1-s[3])
                        expected[i*4:i*4+4] = bytes(max(0, min(255, round(half(s[c]+half(half(expected[i*4+c]/255)*factor))*255))) for c in range(4))
            for path in (corpus / case['expected'], corpus / 'outputs' / (name+'.bin'), root / 'cpu-half-blend-final-v2' / (name+'.bin'), root / 'intel-half-blend-final-v2' / ('direct-nir-'+name+'.bin')):
                self.assertEqual(path.read_bytes(), expected, str(path))

    def test_corpus_and_refused_modes(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 214), ('intel', 216)]:
            rows = json.loads((root / (backend+'-half-blend-final-v2/results.json')).read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})
            directory = root / (backend+'-half-blend-refusals-final-v2')
            rows = json.loads((directory / 'results.json').read_text())['cases']
            self.assertEqual({r['id'] for r in rows}, {'unknown-profile', 'straight-alpha', 'additive', 'half-attachment'})
            for row in rows:
                self.assertNotEqual(row['exit'], 0);self.assertFalse(row['output_exists'])
                self.assertIn('profile', row['stderr'])
                self.assertEqual(sha(directory / (row['id']+'.json')), row['spec_sha256'])

    def test_all_scenes_and_remaining_errors(self):
        root = Path(EVIDENCE)
        for backend, gradient, transform in [('cpu', 161, 106), ('intel', 148, 48)]:
            directory = root / ('scenes-both-profiles-'+backend+'-final-v2')
            rows = json.loads((directory / 'results.json').read_text())['runs']
            self.assertEqual(len(rows), 11)
            self.assertEqual({r['scene'] for r in rows if not r['pass']}, {'shadow', 'gradient', 'transform'})
            for row in rows:
                report = json.loads((directory / row['scene'] / 'results.json').read_text())
                self.assertEqual(report['blend_profile'], PROFILE)
                self.assertEqual(report['sampling_profile'], 'apple-g13-2d-unorm4')
                reports = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(r['exit'] == 0 for p in reports for r in p['runs']))
            for scene, count in [('gradient', gradient), ('transform', transform)]:
                self.assertEqual(json.loads((directory / scene / 'results.json').read_text())['different_bytes'], count)
            shadow = directory / 'shadow/encoder-4'
            self.assertEqual(json.loads((shadow / 'results.json').read_text())['different_defined_bytes'], 1)
            actual = (shadow / 'ca-rounded-shadow-5.bgra').read_bytes()
            reference = (root / 'shadow-prefix-isolation/prefix-5-initial-0.bgra').read_bytes()
            errors = [(x, y, c, actual[(y*256+x)*4+c], reference[(y*256+x)*4+c]) for y in range(128) for x in range(218) for c in range(4) if actual[(y*256+x)*4+c] != reference[(y*256+x)*4+c]]
            self.assertEqual(errors, [(19, 93, 3, 98, 99)])

if __name__ == '__main__':
    unittest.main()
