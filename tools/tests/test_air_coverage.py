"""Check coverage accounting against synthetic IR and independently known cases."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
CORPUS = ROOT/'userspace/SurfinAir/corpus'


def module(name):
    spec = importlib.util.spec_from_file_location(name, CORPUS/(name+'.py'))
    loaded = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(loaded)
    return loaded


sweep = module('specialization_sweep')
matrix = module('operation_matrix')
INSPECTOR = os.environ.get('BIGSURF_AIR_INSPECTOR')
LLVM_AS = os.environ.get('BIGSURF_LLVM_AS')
COMPILER = os.environ.get('BIGSURF_AIR_COMPILER')
INPUTS = os.environ.get('BIGSURF_AIR_CORPUS')


class CoverageTests(unittest.TestCase):
    def test_inventory_only_reports_operations_without_execution_credit(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); inspector = root/'inspector'; inspector.write_bytes(b'fixture inspector')
            (root/'input.air').write_bytes(b'fixture input')
            (root/'inventory.json').write_text(json.dumps([{'name': 'SkyLight', 'slices': [
                {'name': 'thin', 'file': 'library.metallib', 'functions': [
                    {'name': 'entry', 'file': 'input.air', 'sha256': matrix.sha(root/'input.air')}]}]}]))
            (root/'provenance.json').write_text(json.dumps({'os': {'ProductBuildVersion': 'fixture'}}))
            (root/'files.json').write_text(json.dumps({name: matrix.sha(root/name)
                for name in ('input.air', 'inventory.json', 'provenance.json')}))
            parsed = {'opcodes': {'ret': 1}, 'direct_callees': ['air.test'],
                      'air_metadata': {'air.function_constants': [['@flag', 'bool', 'flag', 1]]},
                      'indirect_calls': 0}
            argv = ['operation_matrix.py', '--inventory-only', '--corpus', str(root),
                    '--inspector', str(inspector), '--output', str(root/'result')]
            with mock.patch('sys.argv', argv), mock.patch.object(matrix.subprocess, 'run',
                    return_value=subprocess.CompletedProcess([], 0, json.dumps(parsed), '')) as run:
                matrix.main()
            self.assertEqual(run.call_count, 1)
            report = json.loads((root/'result/matrix.json').read_text())
            self.assertTrue(report['inventory_only'])
            self.assertEqual(report['acceptance'], 'incomplete')
            self.assertEqual(set(report['operations']), {'llvm:ret', 'air:air.test'})
            self.assertEqual(report['evidence'], {})
            self.assertEqual(report['summary']['explicit_semantic_operations_by_backend'], {})
            for row in report['operations'].values():
                self.assertEqual(row['passing_semantic_cases'], {})
                self.assertEqual(row['explicit_claims'], {})
            self.assertEqual(report['functions'][0]['function_constants'][0]['index'], 1)

    def test_operation_inventory_mode_cannot_silently_drop_execution_reports(self):
        common = ['operation_matrix.py', '--corpus', 'absent', '--inspector', 'absent', '--output', 'absent']
        for extra in ([], ['--inventory-only', '--cpu-results', 'report']):
            with self.subTest(extra=extra), mock.patch('sys.argv', common+extra), self.assertRaises(SystemExit) as error:
                matrix.main()
            self.assertEqual(error.exception.code, 2)

    def test_boolean_variants_are_complete_without_invented_nonboolean_values(self):
        def function(name, types, library='SkyLight'):
            return {'name': name, 'identity': name, 'library': library, 'file': name+'.air', 'sha256': name,
                    'function_constants': [{'name': f'c{i}', 'type': t, 'index': i} for i, t in enumerate(types)]}
        jobs, gaps = sweep.generate({'functions': [function('bools', ['bool', 'bool']), function('integers', ['uint'])]})
        masks = [j['constants'] for j in jobs if j['groups'] == ['skylight-boolean-stress']]
        self.assertEqual(masks, [{'0': 0, '1': 0}, {'0': 1, '1': 0}, {'0': 0, '1': 1}, {'0': 1, '1': 1}])
        self.assertEqual([g['function'] for g in gaps], ['integers'])
        self.assertEqual(len({j['key'] for j in jobs}), len(jobs))

    def test_shadow_selectors_preserve_exclusive_radius_and_rim_states(self):
        names = ['is_horizontal', 'is_radius_eq_0', 'is_radius_eq_12', 'is_radius_ge_12',
                 'is_rim_state_hard_square', 'is_rim_state_hard_round', 'is_rim_state_soft',
                 *[f'is_rim_radius_eq_{i}' for i in range(5)], 'is_rim_radius_uncommon']
        values = list(sweep.shadow_selectors(names))
        self.assertTrue(values)
        for row in values:
            self.assertEqual(set(row), set(names))
            self.assertLessEqual(row['is_radius_eq_0']+row['is_radius_eq_12'], 1)
            rims = sum(v for k, v in row.items() if k.startswith('is_rim_state_'))
            radii = sum(v for k, v in row.items() if k.startswith('is_rim_radius_'))
            self.assertLessEqual(rims, 1)
            self.assertEqual(rims, radii)
            if row['is_radius_eq_12']:
                self.assertEqual(row['is_radius_ge_12'], 1)

    def test_a_pass_flag_cannot_hide_changed_output(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp); (root/'outputs').mkdir()
            (root/'expected.bin').write_bytes(b'correct')
            (root/'outputs/case.bin').write_bytes(b'wrong')
            digest = matrix.sha(root/'expected.bin')
            (root/'validation.json').write_text(json.dumps({'cases': [
                {'id': 'case', 'pass': True, 'actual_sha256': digest, 'expected_sha256': digest}]}))
            with self.assertRaisesRegex(ValueError, 'output evidence mismatch'):
                matrix.execution_evidence(root, root, 'native', {'case': {'expected': 'expected.bin'}})

    @unittest.skipUnless(INSPECTOR and LLVM_AS, 'set inspector and llvm-as paths')
    def test_inspector_reports_actual_instructions_indirect_calls_and_constants(self):
        ir = '''@fc = internal global i1 false
define i32 @entry(i32 %x, ptr %fp) {
  %a = add i32 %x, 7
  %b = call i32 %fp(i32 %a)
  ret i32 %b
}
!air.function_constants = !{!0}
!0 = !{ptr @fc, !"bool", !"enabled", i32 9}
'''
        with tempfile.TemporaryDirectory() as tmp:
            air = Path(tmp)/'sample.bc'
            subprocess.run([LLVM_AS, '-o', air], input=ir, text=True, check=True, capture_output=True)
            run = subprocess.run([INSPECTOR, air, 'entry'], text=True, capture_output=True, check=True)
            result = json.loads(run.stdout)
            self.assertEqual(result['opcodes'], {'add': 1, 'call': 1, 'ret': 1})
            self.assertEqual(result['indirect_calls'], 1)
            self.assertEqual(result['air_metadata']['air.function_constants'], [['@fc', 'bool', 'enabled', 9]])
            self.assertEqual(result['opcode_result_types']['add:i32'], 1)
            bad = subprocess.run([INSPECTOR, air, 'absent'], capture_output=True, text=True)
            self.assertEqual(bad.returncode, 2)
            self.assertIn('entry not defined', bad.stderr)

    def test_failed_variants_are_never_classified_as_compiled(self):
        self.assertEqual(sweep.classify(2, 'constexpr sampler decoding'), 'constexpr-sampler')
        self.assertEqual(sweep.classify(-6, 'assertion'), 'crash-or-unexpected-exit')
        self.assertEqual(sweep.classify(124, ''), 'timeout')
        self.assertEqual(sweep.classify(2, 'new unsupported operation'), 'other-diagnostic')

    @unittest.skipUnless(COMPILER and INPUTS, 'set AIR compiler and corpus paths')
    def test_specialization_cli_accepts_values_and_rejects_malformed_constants(self):
        inventory = json.loads((Path(INPUTS)/'inventory.json').read_text())
        air = next(f['file'] for lib in inventory for s in lib['slices'] for f in s['functions'] if f['name'] == 'specialize')
        for values, code in [('{"0":0}', 0), ('{"0":7}', 0), ('{"0":"bad"}', 2), ('{"x":1}', 2), ('[]', 2)]:
            with self.subTest(values=values):
                result = subprocess.run([COMPILER, str(Path(INPUTS)/air), 'specialize', values],
                                        capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, code, result.stderr)


if __name__ == '__main__':
    unittest.main()
