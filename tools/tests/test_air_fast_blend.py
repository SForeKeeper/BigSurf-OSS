"""AIR fast-math metadata controls the measured native blend contraction."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_FAST_BLEND_EVIDENCE')
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
def half(x):
    return struct.unpack('<e', struct.pack('<e', x))[0]

@unittest.skipUnless(EVIDENCE, 'set fast blend evidence root')
class FastBlend(unittest.TestCase):
    def test_native_models_and_curve(self):
        root = Path(EVIDENCE)
        for name, digest in json.loads((root / 'blend-fast-precision-evidence.json').read_text())['artifacts'].items():
            self.assertEqual(sha(root / name), digest)
        strict = json.loads((root / 'blend-alpha-sweep/native-analysis.json').read_text())
        fast = json.loads((root / 'blend-fast-alpha-sweep/native-analysis.json').read_text())
        self.assertEqual(strict['model_errors']['half-separated'], 0)
        self.assertEqual(strict['model_errors']['half-fused'], 45295)
        self.assertEqual(fast['model_errors']['half-fused'], 0)
        self.assertEqual(fast['model_errors']['half-separated'], 45295)
        for kind in ('alpha', 'color'):
            a = root / ('blend-'+kind+'-sweep');b = root / ('blend-fast-'+kind+'-sweep')
            self.assertEqual((a / 'probe.metal').read_bytes(), (b / 'probe.metal').read_bytes())
            commands = json.loads((b / 'commands.json').read_text())
            self.assertTrue(all(c['exit'] == 0 for c in commands))
            self.assertIn('-ffast-math', commands[0]['argv'])
        for row in json.loads((root / 'blend-fast-color-sweep/analysis.json').read_text()).values():
            self.assertEqual(row['model_errors']['half-fused'], 0)
        rows = json.loads((root / 'shadow-alpha-curve/model-analysis.json').read_text())
        self.assertEqual(len(rows), 4)
        self.assertTrue(all(r['model_errors']['fused'] == 0 for r in rows))
        self.assertEqual(rows[0]['model_errors']['separate'], 2)
        self.assertEqual(json.loads((root / 'blend-fast-shadow-reconstruction.json').read_text())['model_errors'], [])

    def test_backend_sweeps_and_corpus(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 217), ('intel', 219)]:
            pixels = 0
            for mode in ('strict', 'fast'):
                directory = root / (mode+'-blend-'+backend)
                runs = json.loads((directory / 'results.json').read_text())['runs']
                self.assertEqual(len(runs), 5)
                for row in runs:
                    self.assertEqual(row['exit'], 0);self.assertEqual(row['different_bytes'], 0)
                    path = directory / (row['id']+'.bin')
                    self.assertEqual(sha(path), row['output_sha256'])
                    self.assertEqual(sha(directory / (row['id']+'.json')), row['spec_sha256'])
                    group = Path(row['argv'][1]).name
                    reference = root / group / 'outputs' / (row['id'].removeprefix(group+'-')+'.bin')
                    self.assertEqual(path.read_bytes(), reference.read_bytes())
                    if not row['id'].endswith('-source'):pixels += path.stat().st_size//4
            self.assertEqual(pixels, 31459328)
            rows = json.loads((root / (backend+'-fast-blend/results.json')).read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})

    def test_fast_and_strict_saved_target_oracles(self):
        root = Path(EVIDENCE);corpus = root / 'native-fast-blend'
        cases = {c['id']: c for c in json.loads((corpus / 'cases.json').read_text())['cases']}
        for fast in (False, True):
            for draws in (1, 2, 5):
                name = ('fast-half-blend-profile-' if fast else 'half-blend-profile-')+str(draws);case = cases[name]
                colors = list(struct.iter_unpack('<4e', (corpus / case['buffers'][0]['input']).read_bytes()))
                expected = bytearray((corpus / case['initial_target']).read_bytes())
                for _ in range(draws):
                    for y in range(1, 7):
                        for x in range(1, 62):
                            i = y*64+x;source = [max(0, min(1, v)) for v in colors[i]];factor = half(1-source[3])
                            for c in range(4):
                                product = half(expected[i*4+c]/255)*factor
                                expected[i*4+c] = max(0, min(255, round(half(source[c]+(product if fast else half(product)))*255)))
                for path in (corpus / case['expected'], corpus / 'outputs' / (name+'.bin'), root / 'cpu-fast-blend' / (name+'.bin'), root / 'intel-fast-blend' / ('direct-nir-'+name+'.bin')):
                    self.assertEqual(path.read_bytes(), expected, str(path))

    def test_shadow_pass_and_remaining_scene_failures(self):
        root = Path(EVIDENCE)
        for backend, gradient, transform in [('cpu', 30, 106), ('intel', 14, 48)]:
            directory = root / ('scenes-fast-blend-'+backend)
            rows = json.loads((directory / 'results.json').read_text())['runs']
            self.assertEqual(len(rows), 11)
            self.assertEqual({r['scene'] for r in rows if not r['pass']}, {'gradient', 'transform'})
            for row in rows:
                report = json.loads((directory / row['scene'] / 'results.json').read_text())
                reports = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(r['exit'] == 0 for p in reports for r in p['runs']))
            shadow = json.loads((directory / 'shadow/results.json').read_text())
            self.assertTrue(shadow['pass']);self.assertEqual(shadow['different_bytes'], 0)
            self.assertTrue(all(p['report']['different_defined_bytes'] == 0 for p in shadow['passes']))
            for scene, count in [('gradient', gradient), ('transform', transform)]:
                self.assertEqual(json.loads((directory / scene / 'results.json').read_text())['different_bytes'], count)

if __name__ == '__main__':
    unittest.main()
