"""Counterfactual blend isolation: provenance and unchanged source red errors."""
import json
import os
from pathlib import Path
import runpy
import shutil
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[2]
PROBE=os.environ.get('BIGSURF_BLEND_PROBE')
analyze=runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/probe_blend_ca.py'))['analyze']

@unittest.skipUnless(PROBE,'set transform blend probe directory')
class BlendProbe(unittest.TestCase):
    def test_only_blend_changes_and_source_errors_persist(self):
        root=Path(PROBE);provenance=json.loads((root/'provenance.json').read_text())
        self.assertTrue(provenance['diagnostic_only'])
        original=json.loads((root.parent/'ca-transforms-scroll-v2/capture/capture.json').read_text())
        modified=json.loads((root/'derived/capture/capture.json').read_text())
        for change in provenance['changes']:
            original['pipelines'][change['pipeline']]['attachments'][0]['blend']=False
        self.assertEqual(original,modified)
        report=json.loads((root/'comparison.json').read_text());self.assertTrue(report['diagnostic_only'])
        self.assertEqual(set(report['backends']),{'cpu','intel'})
        manifest=json.loads((root/'bundle/manifest.json').read_text());last=manifest['passes'][-1]
        case=json.loads((root/'bundle'/last/'manifest.json').read_text())['cases'][-1]
        native=(root/'native-0.bgra').read_bytes()
        captured=(root.parent/'ca-transforms-scroll-v2/capture/transformed.bgra').read_bytes()
        self.assertEqual(native[2::4],captured[2::4])
        for backend in ('cpu','intel'):
            actual=(root/backend/last/(case['id']+'.bgra')).read_bytes()
            baseline=(root.parent/f'ca-v2-transformed-{backend}'/last/(case['id']+'.bgra')).read_bytes()
            self.assertEqual(actual[2::4],baseline[2::4])
            errors=report['backends'][backend]['errors']['channels']
            self.assertGreater(errors['R']['different_bytes'],0)
            self.assertEqual(errors['R'],errors['A'])
            self.assertEqual(errors['B']['different_bytes'],0);self.assertEqual(errors['G']['different_bytes'],0)

    def test_changed_native_output_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            copied=Path(directory)/'probe'
            shutil.copytree(PROBE,copied,ignore=shutil.ignore_patterns('derived','fragment.ll'))
            path=copied/'native-0.bgra';data=bytearray(path.read_bytes());data[0]^=1;path.write_bytes(data)
            with self.assertRaisesRegex(ValueError,'native output changed'):analyze(copied)

if __name__=='__main__':unittest.main()
