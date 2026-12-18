"""N3 acceptance evidence and resource-contract rejection checks (run on NUC)."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = os.environ.get('BIGSURF_N3_ROOT')


@unittest.skipUnless(ROOT, 'set BIGSURF_N3_ROOT on the NUC')
class IntelTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(ROOT)
        self.corpus = self.root/'corpus-extended'
        self.run = self.root/'final-run-2'
        self.build = json.loads((self.root/'build/build.json').read_text())

    def test_exact_compute_outputs_and_baselines(self):
        report = json.loads((self.run/'results.json').read_text())
        self.assertTrue(report['pass'])
        cases = json.loads((self.corpus/'cases.json').read_text())['cases']
        compute = {c['id']: c for c in cases if c['kind'] == 'compute'}
        self.assertEqual(set(compute), {r['id'] for r in report['cases'] if r['route'] == 'direct-nir'})
        self.assertEqual(len(compute)+2, len(report['cases']))
        for result in report['cases']:
            name = result['route']+'-'+result['id']
            with self.subTest(name=name):
                self.assertEqual(result['exit'], 0)
                self.assertTrue(result['pass'])
                stdout = (self.run/(name+'.stdout')).read_text()
                self.assertIn('vendor=8086 device_id=a780', stdout)
                actual = (self.run/(name+'.bin')).read_bytes()
                self.assertEqual(actual, (self.corpus/compute[result['id']]['expected']).read_bytes())
                self.assertEqual(actual, (self.corpus/'outputs'/(result['id']+'.bin')).read_bytes())
        for key in ('executable', 'driver'):
            self.assertEqual(hashlib.sha256(Path(self.build[key]).read_bytes()).hexdigest(), self.build[key+'_sha256'])

    def test_reject_missing_and_out_of_contract_buffers(self):
        case = json.loads((self.run/'direct-nir-integer-branch-guard.json').read_text())
        for buffers, diagnostic in (([], 'missing N3 buffer'),
                                    ([dict(case['buffers'][0], slot=8)], 'N3 buffer slot >= 8')):
            with self.subTest(diagnostic=diagnostic), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp)
                (path/'case.json').write_text(json.dumps(dict(case, buffers=buffers)))
                run = subprocess.run([self.build['executable'], str(self.corpus), str(path/'case.json'), str(path/'out.bin')],
                                     capture_output=True, text=True, timeout=30,
                                     env=dict(os.environ, VK_DRIVER_FILES=self.build['icd']))
                self.assertEqual(run.returncode, 2)
                self.assertIn(diagnostic, run.stderr)
                self.assertFalse((path/'out.bin').exists())


if __name__ == '__main__':
    unittest.main()
