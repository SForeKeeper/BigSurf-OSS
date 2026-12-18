"""Filtering diagnostic evidence and negative numerical/provenance checks."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
probe=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/filter_precision.py'))
EVIDENCE=os.environ.get('BIGSURF_FILTER_PRECISION')

@unittest.skipUnless(EVIDENCE,'set BIGSURF_FILTER_PRECISION to three-backend probe evidence')
class FilterPrecisionTests(unittest.TestCase):
    def analyze(self,root):
        with contextlib.redirect_stdout(io.StringIO()):return probe['analyze'](root)

    def test_three_backend_ramp(self):
        result=self.analyze(Path(EVIDENCE))
        self.assertTrue(result['pass']);self.assertTrue(result['one_unorm_step_across_tested_backends'])
        self.assertEqual(len(result['records']),6);self.assertEqual(len(result['pairs']),6)
        self.assertEqual({r['backend'] for r in result['records']},{'native','cpu','intel'})

    def test_corrupt_and_nonfinite_outputs(self):
        for mode in ('nonfinite','wrong-pixels','short','provenance','missing-intel'):
            with self.subTest(mode=mode),tempfile.TemporaryDirectory() as tmp:
                root=Path(tmp)/'probe';shutil.copytree(EVIDENCE,root)
                target=root/'outputs/rgba16float.bin';data=bytearray(target.read_bytes())
                if mode=='nonfinite':data[4096:4098]=struct.pack('<e',float('nan'))
                elif mode=='wrong-pixels':data[0]=255
                elif mode=='short':data.pop()
                elif mode=='provenance':(root/'cpu-rgba16float.bin').write_bytes(b'wrong')
                else:
                    p=root/'intel-run.json';record=json.loads(p.read_text());record['runs'].pop();p.write_text(json.dumps(record))
                target.write_bytes(data)
                if mode in ('short','provenance','missing-intel'):
                    with self.assertRaises(ValueError):self.analyze(root)
                else:
                    result=self.analyze(root)
                    self.assertFalse(result['pass']);self.assertFalse(result['one_unorm_step_across_tested_backends'])

if __name__=='__main__':unittest.main()
