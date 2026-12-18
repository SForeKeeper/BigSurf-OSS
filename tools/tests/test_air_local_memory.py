"""Private memcpy extents/lifetimes, native zero guard, and desktop compilation."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_LOCAL_MEMORY_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set local memory evidence root')
class LocalMemory(unittest.TestCase):
    def test_exact_copy_extent_and_independent_source(self):
        root = Path(EVIDENCE)
        corpus = root/'native-local-memory-v2'
        cases = json.loads((corpus/'cases.json').read_text())['cases']
        for case in [c for c in cases if c['id'].startswith('local-copy')]:
            buffers = {b['slot']: corpus/b['input'] for b in case['buffers']}
            words = [x[0] for x in struct.iter_unpack('<I', buffers[0].read_bytes())]
            expected = []
            for row in range(case['threads']):
                if case['id'] == 'local-copy-148':
                    original = words[row*37:(row+1)*37]
                    copied = original.copy()
                    changed = [v ^ ((0x9e3779b9*(j+row+1)) & 0xffffffff) for j, v in enumerate(original)]
                    for j in range(37):
                        k = (7*j+row) % 37
                        expected.extend((copied[k], changed[k]))
                else:
                    original = bytearray(v & 255 for v in words[row*32:(row+1)*32])
                    count = struct.unpack_from('<I', buffers[2].read_bytes(), row*4)[0] if 2 in buffers else 17
                    self.assertLessEqual(count, 17)
                    copied = bytearray([0xa5]*32)
                    copied[3:3+count] = original[1:1+count]
                    for j in range(32):
                        expected.extend((copied[j], original[j] ^ ((17*j+row+1) & 255)))
            raw = struct.pack('<'+'I'*len(expected), *expected)
            self.assertEqual((corpus/case['expected']).read_bytes(), raw)
            for path in [corpus/'outputs'/(case['id']+'.bin'), root/'cpu-local-memory-v2'/(case['id']+'.bin'),
                         root/'intel-local-memory-v2'/('direct-nir-'+case['id']+'.bin')]:
                self.assertEqual(path.read_bytes(), raw)

    def test_unguarded_zero_and_native_recovery_evidence(self):
        root = Path(EVIDENCE)
        baseline = json.loads((root/'local-memory-cpu-baseline/results.json').read_text())
        self.assertEqual(len(baseline), 3)
        self.assertTrue(all(r['exit'] == 2 and 'llvm.memcpy' in r['stderr'] for r in baseline))
        fixed = json.loads((root/'local-memory-cpu-fixed/results.json').read_text())
        self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in fixed))
        old = root/'native-local-memory'
        case = next(c for c in json.loads((old/'cases.json').read_text())['cases'] if c['id']=='local-copy-tail-dynamic')
        expected = (old/case['expected']).read_bytes()
        self.assertEqual((root/'local-memory-cpu-fixed/local-copy-tail-dynamic.bin').read_bytes(), expected)
        self.assertEqual((root/'local-memory-unguarded-intel.bin').read_bytes(), expected)
        self.assertIn('timed out after 240 seconds', (root/'native-local-memory.log').read_text())
        for directory in ['native-local-memory-canary', 'native-local-memory-guard']:
            report = json.loads((root/directory/'result.json').read_text())
            self.assertEqual(report['exit'], 0)
            self.assertTrue(report['matches_oracle'])

    def test_full_corpus_and_real_desktop_compile(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 264), ('intel', 266)]:
            rows = json.loads((root/(backend+'-local-memory-v2')/'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})
        compiled = json.loads((root/'local-copy-desktop-compile.json').read_text())['runs']
        self.assertEqual({r['name'] for r in compiled}, {'path_stroke_curve_vert_lpf', 'path_stroke_curve_vert_lph'})
        for row in compiled:
            self.assertEqual(row['exit'], 0)
            self.assertIn('stage=0', row['stdout'])
            self.assertEqual(hashlib.sha256((root/'native-local-memory-v2'/row['file']).read_bytes()).hexdigest(), row['sha256'])
        matrix = json.loads((root/'matrix-local-memory/matrix.json').read_text())
        for key in ['intrinsic:llvm.memcpy.p0.p0.i64', 'intrinsic:llvm.lifetime.start.p0', 'intrinsic:llvm.lifetime.end.p0']:
            for backend in ['native', 'cpu', 'intel']:
                self.assertTrue({'local-copy-148', 'local-copy-tail', 'local-copy-tail-dynamic'}.issubset(
                    matrix['operations'][key]['passing_semantic_cases'][backend]))

    def test_scene_precision_gates(self):
        root = Path(EVIDENCE)
        for backend in ['cpu', 'intel']:
            directory = root/('scenes-local-memory-'+backend)
            rows = json.loads((directory/'results.json').read_text())['runs']
            self.assertEqual(len(rows), 11)
            for row in rows:
                report = json.loads((directory/row['scene']/'results.json').read_text())
                self.assertTrue(report['pass'])
                passes = [p['report'] for p in report['passes']] if 'passes' in report else [report]
                self.assertTrue(all(p['different_defined_bytes'] == 0 for p in passes))
            report = json.loads((root/('perspective-'+backend+'-local-memory')/'results.json').read_text())
            self.assertFalse(report['pass'])
            self.assertEqual(report['different_bytes'], 2)
            self.assertTrue(all(r['exit'] == 0 for p in report['passes'] for r in p['report']['runs']))

    def test_provenance(self):
        root = Path(EVIDENCE)
        report = json.loads((root/'local-memory-stage.json').read_text())
        self.assertFalse(report['n3_acceptance'])
        for name, digest in report['artifacts'].items():
            self.assertEqual(hashlib.sha256((root/name).read_bytes()).hexdigest(), digest)


if __name__ == '__main__':
    unittest.main()
