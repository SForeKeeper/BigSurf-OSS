"""Native prefix diagnostics preserve exact acceptance and artifact provenance."""
import hashlib
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
metrics=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/portable_ca.py'))['pixel_error_metrics']
PREFIX=os.environ.get('BIGSURF_CA_PREFIXES')
BUNDLE=os.environ.get('BIGSURF_CA_PREFIX_BUNDLE')
CPU=os.environ.get('BIGSURF_CA_PREFIX_CPU')
INTEL=os.environ.get('BIGSURF_CA_PREFIX_INTEL')

@unittest.skipUnless(PREFIX and BUNDLE and CPU and INTEL,'set native prefix and portable evidence')
class PrefixTests(unittest.TestCase):
    def test_all_draws_and_differences_are_reproducible(self):
        root=Path(PREFIX);bundle=Path(BUNDLE);report=json.loads((root/'results.json').read_text())
        self.assertTrue(report['execution_complete']);self.assertNotIn('pass',report)
        for name,digest in report['sources'].items():self.assertEqual(hashlib.sha256((ROOT/'userspace/SurfinAir/corpus'/name).read_bytes()).hexdigest(),digest)
        self.assertEqual(report['n3_acceptance'],'incomplete')
        self.assertEqual([d['draw'] for d in report['draws']],list(range(8,16)))
        self.assertEqual(report['executable_sha256'],hashlib.sha256((root/'replay-ca').read_bytes()).hexdigest())
        self.assertEqual(report['bundle_sha256'],hashlib.sha256((bundle/'files.json').read_bytes()).hexdigest())
        for backend,path in [('cpu',Path(CPU)),('intel',Path(INTEL))]:
            self.assertEqual(report['portable_reports'][backend],hashlib.sha256((path/'results.json').read_bytes()).hexdigest())
            for draw in report['draws']:
                with self.subTest(backend=backend,draw=draw['draw']):
                    name='encoder-'+str(draw['encoder']);manifest=json.loads((bundle/name/'manifest.json').read_text())
                    for file,digest in zip(draw['native_files'],draw['native_sha256']):
                        self.assertEqual(hashlib.sha256((root/file).read_bytes()).hexdigest(),digest)
                    native=(root/draw['native_files'][0]).read_bytes();actual=(path/name/(draw['case']+'.bgra')).read_bytes()
                    self.assertEqual(draw['errors'][backend],metrics(actual,native,manifest['allocation'],manifest['render_area']))
        self.assertEqual((root/report['draws'][-1]['native_files'][0]).read_bytes(),(bundle/'expected.bgra').read_bytes())

    def test_unknown_prefix_is_refused(self):
        root=Path(PREFIX);report=json.loads((root/'results.json').read_text())
        with tempfile.TemporaryDirectory() as tmp:
            target=Path(tmp)/'unexpected.bgra';command=report['draws'][0]['commands'][0][:]
            command[3]=str(target);command[-1]='999'
            result=subprocess.run(command,capture_output=True,text=True,timeout=30)
            self.assertNotEqual(result.returncode,0);self.assertIn('scene/prefix draw missing',result.stderr)
            self.assertFalse(target.exists())

if __name__=='__main__':unittest.main()
