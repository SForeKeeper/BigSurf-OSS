"""Current specialization diagnostics and explicit standard-library context."""
import collections
import hashlib
import json
import os
from pathlib import Path
import runpy
import unittest
ROOT=os.environ.get('BIGSURF_CURRENT_SWEEP_ROOT')
CLASSIFY=runpy.run_path(str(Path(__file__).resolve().parents[2]/'userspace/SurfinAir/corpus/specialization_sweep.py'))['classify']

@unittest.skipUnless(ROOT,'set current sweep evaluation root')
class CurrentSweep(unittest.TestCase):
    def test_all_generated_sources_build_unchanged(self):
        root=Path(ROOT)
        old=json.loads((root/'template-variants/manifest.json').read_text())
        new=json.loads((root/'template-variants-stdlib/manifest.json').read_text())
        self.assertEqual(len(new['variants']),179);self.assertTrue(new['pass'])
        self.assertIn('metal_stdlib',new['standard_library_context'])
        previous={r['variant']:r for r in old['variants']}
        for row in new['variants']:
            self.assertTrue(row['pass']);self.assertEqual(row['source_sha256'],previous[row['variant']]['source_sha256'])
            source=root/'template-variants-stdlib/sources'/(row['variant']+'.metal')
            self.assertEqual(hashlib.sha256(source.read_bytes()).hexdigest(),row['source_sha256'])
            argv=row['commands'][0]['argv'];self.assertEqual(argv[argv.index('-include')+1],'metal_stdlib')
        embedded=next(r for r in new['variants'] if r['variant']=='skylight-template-5')
        self.assertEqual({f['name'] for f in embedded['functions']},{'vertex_main','fragment_main'})
        self.assertFalse(previous['skylight-template-5']['pass'])

    def test_all_generated_air_compiles(self):
        root=Path(ROOT);r=json.loads((root/'templates-current-stdlib/results.json').read_text())
        self.assertEqual((r['variants'],r['unique_functions'],r['compiled_unique_functions']),(179,155,155))
        self.assertEqual(r['missing_air_variants'],[]);self.assertEqual(r['exit_counts'],{'0':155})
        self.assertTrue(all(f['compiled'] and f['exit']==0 for f in r['functions']))
        sweep=json.loads((root/'specialization-current-unprofiled/summary.json').read_text())
        self.assertEqual(r['compiler_sha256'],sweep['compiler_sha256'])

    def test_unprofiled_sweep_retains_all_diagnostics(self):
        root=Path(ROOT)/'specialization-current-unprofiled'
        summary=json.loads((root/'summary.json').read_text());self.assertTrue(summary['evaluation_complete'])
        with (root/'results.jsonl').open() as stream:
            rows=[json.loads(line) for line in stream]
        self.assertEqual(len(rows),32771);self.assertEqual(summary['total'],len(rows))
        counts=collections.Counter(CLASSIFY(r['exit'],r['stderr']) for r in rows)
        self.assertEqual(counts,{'compiled':32696,'imageblock':46,'unset-constant':18,'framebuffer-fetch':11})
        imageblocks=collections.Counter(r['stderr'].strip() for r in rows if 'imageblock' in r['stderr'])
        self.assertEqual(imageblocks,{'imageblock requires positive geometry within 64 KiB':33,'implicit imageblock requires compute half4 attachment0 RGBA16Float backing':13})
        manifest=json.loads((root/'targets.json').read_text());self.assertIsNone(manifest['resource_profiles_sha256'])
        self.assertTrue(all('resource_profile' not in j for j in manifest['targets']))

if __name__=='__main__':unittest.main()
