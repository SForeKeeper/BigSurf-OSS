"""Native/CPU/Intel half-row sampling profile and captured-scene regressions."""
import hashlib
import json
import os
from pathlib import Path
import unittest

EVIDENCE = os.environ.get('BIGSURF_HALF_ROW_EVIDENCE')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


@unittest.skipUnless(EVIDENCE, 'set half-row evidence root')
class HalfRowProfile(unittest.TestCase):
    def test_native_sampling_probes(self):
        root = Path(EVIDENCE)
        stage = json.loads((root / 'half-row-stage.json').read_text())
        for path, digest in stage['artifacts'].items():
            self.assertEqual(sha(root/path), digest)
        for backend in ('cpu', 'intel'):
            samples = 0
            for native, portable, count in [
                ('gradient-half-filter', 'gradient-half-filter-profile', 4),
                ('gradient-half-filter-negative', 'gradient-half-filter-negative-profile', 4),
                ('gradient-half-filter-column', 'gradient-half-filter-column', 4),
                ('half-row-boundaries', 'half-row-boundaries', 12),
            ]:
                commands = json.loads((root/native/'commands.json').read_text())
                self.assertTrue(commands and all(c['exit'] == 0 for c in commands))
                runs = json.loads((root/portable/backend/'runs.json').read_text())['runs']
                self.assertEqual(len(runs), count)
                for run in runs:
                    self.assertEqual(run['exit'], 0)
                    path = root/portable/backend/(run['id']+'.bin')
                    self.assertEqual(sha(path), run['output_sha256'])
                    self.assertEqual(path.read_bytes(), (root/native/'outputs'/path.name).read_bytes())
                    spec = json.loads((root/portable/(run['id']+'.json')).read_text())
                    self.assertEqual(spec['sampling_profile'], 'apple-g13-linear')
                    samples += path.stat().st_size//8
            self.assertEqual(samples, 792576)

    def test_scene_graphs(self):
        root = Path(EVIDENCE)
        for backend, remaining in [('cpu', 106), ('intel', 48)]:
            directory = root/('scenes-half-row-'+backend)
            rows = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(rows), 11)
            self.assertEqual({r['scene'] for r in rows if not r['pass']}, {'transform'})
            for row in rows:
                report = json.loads((directory/row['scene']/'results.json').read_text())
                self.assertEqual(report['sampling_profile'], 'apple-g13-linear')
                self.assertEqual(report['different_bytes'], remaining if row['scene'] == 'transform' else 0)
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(r['exit'] == 0 for p in passes for r in p['runs']))
                if row['scene'] in ('gradient', 'shadow'):
                    self.assertTrue(all(p['different_defined_bytes'] == 0 for p in passes))

    def test_corpus_regression(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 217), ('intel', 219)]:
            rows = json.loads((root/(backend+'-half-row-regression')/'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})


if __name__ == '__main__':
    unittest.main()
