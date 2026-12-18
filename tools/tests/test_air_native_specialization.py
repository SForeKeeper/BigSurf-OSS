"""Native admission requests must name the exact inventoried AIR and library."""
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    'native_specialization', ROOT / 'userspace/SurfinAir/corpus/native_specialization.py')
ADMISSION = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ADMISSION)


class AdmissionInputs(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / 'shader.air').write_bytes(b'exact AIR fixture')
        (self.root / 'library.metallib').write_bytes(b'exact native library fixture')
        self.target = {'file': 'shader.air', 'air_sha256': ADMISSION.sha(self.root / 'shader.air'),
                       'entry': 'fragment_main', 'constants': {'3': 1}}
        self.rekey(self.target)
        self.target.update(library='desktop', groups=['base'])
        self.inventory = [{'name': 'desktop', 'slices': [{
            'file': 'library.metallib', 'sha256': ADMISSION.sha(self.root / 'library.metallib'),
            'functions': [{'file': 'shader.air', 'name': 'fragment_main',
                           'sha256': self.target['air_sha256']}]}]}]
        self.save_inventory()

    @staticmethod
    def rekey(target):
        identity = {k: target[k] for k in ('file', 'air_sha256', 'entry', 'constants')}
        if 'resource_profile' in target:
            identity['resource_profile'] = target['resource_profile']
        target['key'] = hashlib.sha256(json.dumps(
            identity, sort_keys=True, separators=(',', ':')).encode()).hexdigest()

    def save_inventory(self):
        (self.root / 'inventory.json').write_text(json.dumps(self.inventory))
        (self.root / 'files.json').write_text(json.dumps({
            'inventory.json': ADMISSION.sha(self.root / 'inventory.json')}))

    def prepare(self, targets=None, base_only=False):
        return ADMISSION.prepare(self.root, {'targets': targets or [self.target]}, base_only)

    def test_exact_native_library_and_constants(self):
        request = self.prepare()
        self.assertEqual(request['targets'], [{
            'key': self.target['key'], 'entry': 'fragment_main', 'constants': {'3': 1},
            'library_path': str((self.root / 'library.metallib').resolve())}])
        self.assertEqual(request['libraries'], {
            str((self.root / 'library.metallib').resolve()): ADMISSION.sha(self.root / 'library.metallib')})

    def test_mutated_constants_and_profile_need_new_identity(self):
        for change in ({'constants': {'3': 0}}, {'resource_profile': {'tile_width': 8}}):
            target = dict(self.target, **change)
            with self.subTest(change=change):
                with self.assertRaisesRegex(ValueError, 'target key differs'):
                    self.prepare([target])
                self.rekey(target)
                self.assertEqual(len(self.prepare([target])['targets']), 1)

    def test_corrupted_artifacts_rejected(self):
        for name in ('inventory.json', 'shader.air', 'library.metallib'):
            with self.subTest(name=name):
                path = self.root / name
                original = path.read_bytes()
                path.write_bytes(original + b'corruption')
                with self.assertRaisesRegex(ValueError, 'integrity'):
                    self.prepare()
                path.write_bytes(original)

    def test_unknown_entry_or_library_rejected(self):
        for field in ('entry', 'library'):
            target = dict(self.target, **{field: 'unknown'})
            self.rekey(target)
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, 'absent'):
                self.prepare([target])

    def test_duplicate_target_rejected(self):
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            self.prepare([self.target, copy.deepcopy(self.target)])

    def test_ambiguous_library_rejected(self):
        alternative = copy.deepcopy(self.inventory[0]['slices'][0])
        alternative['file'] = 'other.metallib'
        self.inventory[0]['slices'].append(alternative)
        self.save_inventory()
        with self.assertRaisesRegex(ValueError, 'ambiguous'):
            self.prepare()

    def test_base_selection_preserves_denominator(self):
        stress = dict(self.target, constants={'3': 0}, groups=['stress'])
        self.rekey(stress)
        self.assertEqual(len(self.prepare([self.target, stress])['targets']), 2)
        self.assertEqual(len(self.prepare([self.target, stress], True)['targets']), 1)
        with self.assertRaisesRegex(ValueError, 'empty'):
            self.prepare([stress], True)


PIPELINE_EVIDENCE = os.environ.get('BIGSURF_NATIVE_PIPELINE_EVIDENCE')


@unittest.skipUnless(PIPELINE_EVIDENCE, 'set native pipeline evidence root')
class NativeImageblockPipelines(unittest.TestCase):
    def read_run(self, name):
        root = Path(PIPELINE_EVIDENCE) / name
        summary = json.loads((root / 'summary.json').read_text())
        request = json.loads((root / 'request.json').read_text())
        rows = [json.loads(line) for line in (root / 'results.jsonl').read_text().splitlines()]
        self.assertTrue(summary['evaluation_complete'])
        self.assertFalse(summary['runtime_selectability_established'])
        self.assertEqual(summary['request_sha256'], ADMISSION.sha(root / 'request.json'))
        self.assertEqual(summary['results_sha256'], ADMISSION.sha(root / 'results.jsonl'))
        self.assertEqual([r['key'] for r in rows], [r['key'] for r in request['targets']])
        self.assertEqual(summary['completed'], len(rows))
        return rows

    def test_compute_admission_preserves_all_imageblock_targets(self):
        rows = self.read_run('compute-run-final')
        self.assertEqual(len(rows), 46)
        accepted = [r for r in rows if r['classification'] == 'pipeline-admitted']
        rejected = [r for r in rows if r['classification'] == 'native-pipeline-rejected']
        self.assertEqual((len(accepted), len(rejected)), (33, 13))
        self.assertTrue(all(r['function_admitted'] and r['function_type'] == 3 for r in rows))
        for row in accepted:
            self.assertTrue(row['pipeline_created'])
            self.assertEqual(row['thread_execution_width'], 32)
            self.assertGreater(row['max_total_threads_per_threadgroup'], 0)
        self.assertTrue(all('implicit_imageblock' in r['diagnostic'] for r in rejected))

    def test_tile_descriptor_resolves_same_thirteen_compute_rejections(self):
        compute = self.read_run('compute-run-final')
        tile = self.read_run('tile-run')
        self.assertEqual({r['key'] for r in tile}, {r['key'] for r in compute if not r['pipeline_created']})
        self.assertEqual(len(tile), 13)
        for row in tile:
            self.assertEqual(row['classification'], 'pipeline-admitted')
            self.assertTrue(row['pipeline_created'])
            self.assertEqual(row['imageblock_sample_bytes'], 8)
            self.assertEqual(row['tile_probe_contract'], {'attachment0_format': 'rgba16float', 'samples': 1, 'threadgroup_matches_tile': False})

    def test_function_only_and_wrong_stage_controls(self):
        root = Path(PIPELINE_EVIDENCE)
        plain = [json.loads(x) for x in (root / 'function-control-results.jsonl').read_text().splitlines()]
        wrong = [json.loads(x) for x in (root / 'nonkernel-control-results.jsonl').read_text().splitlines()]
        self.assertEqual(len(plain), 1)
        self.assertEqual(plain[0]['classification'], 'admitted')
        self.assertNotIn('pipeline_created', plain[0])
        self.assertEqual(len(wrong), 1)
        self.assertEqual(wrong[0]['classification'], 'invalid-request')
        self.assertTrue(wrong[0]['function_admitted'])
        self.assertNotIn('pipeline_created', wrong[0])


if __name__ == '__main__':
    unittest.main()
