"""Half math accuracy gates, independent input coverage, and retained scene gates."""
import hashlib
import json
import math
import os
from pathlib import Path
import runpy
import struct
import unittest

ROOT = Path(__file__).resolve().parents[2]
HELPER = runpy.run_path(str(ROOT/'userspace/SurfinAir/corpus/half_transcendental.py'))
EVIDENCE = os.environ.get('BIGSURF_HALF_TRANSCENDENTAL_EVIDENCE')


class HalfMathOracle(unittest.TestCase):
    def test_input_domains_and_exact_log2_powers(self):
        log_inputs = HELPER['inputs']('log2')
        self.assertEqual([struct.unpack('<H', struct.pack('<e', v))[0] for v in log_inputs],
                         list(range(0x400, 0x7c00)))
        values = HELPER['inputs']('exp')
        self.assertEqual(len(values), 37378)
        self.assertEqual((min(values), max(values)), (-9, 11))
        self.assertEqual(sum(v == 0 for v in values), 2)
        for value, (real, _, _) in zip(log_inputs, HELPER['oracle']('log2')):
            if math.frexp(value)[0] == .5:
                self.assertEqual(real, math.frexp(value)[1]-1)

    def test_accuracy_boundary_and_nonhalf_rejection(self):
        case = {'id': 'half-log2-normal-domain', 'half_math_operation': 'log2'}
        rows = HELPER['oracle']('log2')
        expected = b''.join(struct.pack('<f', row[2]) for row in rows)
        check = HELPER['compare_half_math']
        self.assertTrue(check(case, expected, expected))
        index = HELPER['inputs']('log2').index(4.0)  # log2(4) = 2, ULP = 2^-9.
        for value, accepted in [(2+2**-9, True), (2+2**-8, False),
                                (2+2**-12, False), (math.nan, False), (math.inf, False)]:
            actual = bytearray(expected)
            struct.pack_into('<f', actual, index*4, value)
            self.assertEqual(check(case, actual, expected), accepted)
        actual = bytearray(expected)
        struct.pack_into('<f', actual, HELPER['inputs']('log2').index(1.0)*4, -0.0)
        self.assertFalse(check(case, actual, expected))
        self.assertFalse(check(case, expected[:-4], expected))
        with self.assertRaises(ValueError):
            check(dict(case, id='desktop-scene'), expected, expected)


@unittest.skipUnless(EVIDENCE, 'set half transcendental evidence root')
class HalfMathExecution(unittest.TestCase):
    def test_actual_native_and_portable_outputs(self):
        root = Path(EVIDENCE)
        corpus = root/'native-half-transcendental-v2'
        cases = {c['id']: c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for operation in ('exp', 'log', 'log2'):
            name = 'half-'+operation+'-normal-domain'
            case = cases[name]
            self.assertEqual(case['threads'] % case['group'], 0)
            input_data = (corpus/case['buffers'][0]['input']).read_bytes()
            self.assertEqual(input_data, b''.join(struct.pack('<f', v) for v in HELPER['inputs'](operation)))
            expected = (corpus/case['expected']).read_bytes()
            for path in [corpus/'outputs'/(name+'.bin'), root/'cpu-half-transcendental-v2'/(name+'.bin'),
                         root/'intel-half-transcendental-v2'/('direct-nir-'+name+'.bin')]:
                self.assertTrue(HELPER['compare_half_math'](case, path.read_bytes(), expected), str(path))
        for backend, count in [('cpu', 251), ('intel', 253)]:
            report = json.loads((root/(backend+'-half-transcendental-v2')/'results.json').read_text())
            self.assertEqual(len(report['cases']), count)
            for row in report['cases']:
                if row.get('comparison') == 'half_transcendental_accuracy':
                    prefix = 'direct-nir-' if backend == 'intel' else ''
                    actual = (root/(backend+'-half-transcendental-v2')/(prefix+row['id']+'.bin')).read_bytes()
                    native = (corpus/'outputs'/(row['id']+'.bin')).read_bytes()
                    self.assertEqual(row['native_bytes_equal'], actual == native)
                    self.assertTrue(row['pass'])
            self.assertTrue(all(c['exit'] == 0 and c['matches_oracle'] for c in report['cases']))
            self.assertEqual({c['id'] for c in report['cases'] if not c['pass']},
                             {'float-strict-sign', 'half-strict-sign'})
            digest = hashlib.sha256((ROOT/'userspace/SurfinAir/corpus/half_transcendental.py').read_bytes()).hexdigest()
            self.assertEqual(report['comparison_helpers_sha256']['half_transcendental.py'], digest)

    def test_captured_scenes_and_remaining_precision_gap(self):
        root = Path(EVIDENCE)
        for backend in ['cpu', 'intel']:
            directory = root/('scenes-half-transcendental-'+backend)
            scenes = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(scenes), 11)
            for scene in scenes:
                report = json.loads((directory/scene['scene']/'results.json').read_text())
                self.assertTrue(report['pass'])
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes'] == 0 for p in passes))
            report = json.loads((root/('perspective-'+backend+'-half-transcendental')/'results.json').read_text())
            self.assertFalse(report['pass'])
            self.assertEqual(report['different_bytes'], 2)
            self.assertTrue(all(r['exit'] == 0 for p in report['passes'] for r in p['report']['runs']))

    def test_provenance(self):
        root = Path(EVIDENCE)
        report = json.loads((root/'half-transcendental-stage.json').read_text())
        self.assertFalse(report['n3_acceptance'])
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
