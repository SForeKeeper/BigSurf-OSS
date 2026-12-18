"""Compile-time definedness and raw integer predicates with optional resource bindings."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_OPTIONAL_CONSTANTS_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set optional constant evidence root')
class OptionalConstants(unittest.TestCase):
    def test_values_and_actual_resource_presence(self):
        root = Path(EVIDENCE)
        corpus = root/'native-optional-constants-v3'
        cases = {c['id']: c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for kind, slot, high, maximum, missing, disabled in [
                ('word', '5', 0x80000000, 0xffffffff, 0x100, 0x200),
                ('byte', '6', 128, 255, 0x300, 0x400)]:
            for label, value in [('unset', None), ('zero', 0), ('one', 1), ('high', high), ('max', maximum)]:
                name = f'optional-constant-{kind}-{label}'
                case = cases[name]
                self.assertEqual(case['constants'], {} if value is None else {slot: value})
                buffers = {b['slot']: b for b in case['buffers']}
                self.assertEqual(set(buffers), {0, 1} if value else {1})
                if value:
                    inputs = struct.iter_unpack('<I', (corpus/buffers[0]['input']).read_bytes())
                    expected = b''.join(struct.pack('<I', (x+value) % 2**32) for (x,) in inputs)
                else:
                    base = missing if value is None else disabled
                    expected = struct.pack('<16I', *range(base, base+16))
                self.assertEqual((corpus/case['expected']).read_bytes(), expected)
                for path in [corpus/'outputs'/(name+'.bin'), root/'cpu-optional-constants'/(name+'.bin'),
                             root/'intel-optional-constants'/('direct-nir-'+name+'.bin')]:
                    self.assertEqual(path.read_bytes(), expected)

    def test_full_execution_and_operation_join(self):
        root = Path(EVIDENCE)
        matrix = json.loads((root/'matrix-optional-constants/matrix.json').read_text())
        for backend, count in [('cpu', 261), ('intel', 263)]:
            report = json.loads((root/(backend+'-optional-constants')/'results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},
                             {'float-strict-sign', 'half-strict-sign'})
        for kind, width in [('word', 32), ('byte', 8)]:
            names = {f'optional-constant-{kind}-{label}' for label in ['unset', 'zero', 'one', 'high', 'max']}
            for key in ['air:air.is_function_constant_defined', f'air:air.normalize_function_constant_predicate.i{width}']:
                row = matrix['operations'][key]
                for backend in ['native', 'cpu', 'intel']:
                    self.assertTrue(names.issubset(row['passing_semantic_cases'][backend]))

    def test_unchanged_compiler_and_scene_evidence(self):
        root = Path(EVIDENCE)
        current_cpu = json.loads((root/'cpu-optional-constants/results.json').read_text())
        for backend in ['cpu', 'intel']:
            scenes = json.loads((root/('scenes-half-transcendental-'+backend)/'results.json').read_text())
            self.assertEqual(len(scenes['runs']), 11)
            self.assertTrue(all(row['pass'] and row['exit'] == 0 for row in scenes['runs']))
            perspective = json.loads((root/('perspective-'+backend+'-half-transcendental')/'results.json').read_text())
            self.assertFalse(perspective['pass'])
            self.assertEqual(perspective['different_bytes'], 2)
            if backend == 'cpu':
                self.assertEqual(scenes['executable_sha256'], current_cpu['cpu_sha256'])
            else:
                build_path = root/'intel-optional-build.json'
                build = json.loads(build_path.read_text())
                execution = json.loads((root/'intel-optional-constants/results.json').read_text())
                self.assertEqual(execution['build_sha256'], hashlib.sha256(build_path.read_bytes()).hexdigest())
                self.assertEqual(scenes['executable_sha256'], build['executable_sha256'])
                self.assertEqual(build['executable_sha256'], json.loads((root/'optional-constants-stage.json').read_text())['intel_executable_sha256'])

    def test_provenance(self):
        root = Path(EVIDENCE)
        report = json.loads((root/'optional-constants-stage.json').read_text())
        self.assertFalse(report['n3_acceptance'])
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
