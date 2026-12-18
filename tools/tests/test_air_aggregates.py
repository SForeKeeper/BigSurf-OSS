"""Executed aggregate field/lane semantics and operation-claim evidence."""
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_AGGREGATE_EVIDENCE')


@unittest.skipUnless(EVIDENCE, 'set aggregate evidence root')
class Aggregates(unittest.TestCase):
    def test_all_tags_lanes_and_independent_field_oracle(self):
        root = Path(EVIDENCE)
        corpus = root/'native-aggregates'
        cases = json.loads((corpus/'cases.json').read_text())['cases']
        for name, stride in [('aggregate-flat', 5), ('aggregate-nested', 11)]:
            case = next(c for c in cases if c['id'] == name)
            buffers = {b['slot']: (corpus/b['input']).read_bytes() for b in case['buffers']}
            seen = set()
            expected = bytearray()
            for i in range(case['threads']):
                tag = int.from_bytes(buffers[1][i:i+1], 'little', signed=True)
                lane = i % 4
                seen.add((tag, lane))
                original = list(struct.unpack_from('<4f', buffers[0], i*16))
                first = original.copy()
                first[lane] = original[(lane+1) % 4] + tag
                expected.extend(struct.pack('<4fi', *first, tag*7))
                if stride == 11:
                    reverse = original[::-1]
                    second = reverse.copy()
                    second[(lane+2) % 4] = reverse[(lane+3) % 4] - tag
                    expected.extend(struct.pack('<4fiI', *second, -tag*7, (tag & 0xffffffff) ^ 0xa5a55a5a))
            self.assertEqual(seen, {(tag, lane) for tag in range(-128, 128) for lane in range(4)})
            self.assertEqual(len(expected), 1024*stride*4)
            for path in [corpus/case['expected'], corpus/'outputs'/(name+'.bin'),
                         root/'cpu-aggregates'/(name+'.bin'), root/'intel-aggregates'/('direct-nir-'+name+'.bin')]:
                self.assertEqual(path.read_bytes(), expected, str(path))

    def test_full_runs_and_unchanged_compilers(self):
        root = Path(EVIDENCE)
        for backend, count, key in [('cpu', 266, 'cpu_sha256'), ('intel', 268, 'build_sha256')]:
            report = json.loads((root/(backend+'-aggregates')/'results.json').read_text())
            prior = json.loads((root/(backend+'-local-memory-v2')/'results.json').read_text())
            self.assertEqual(report[key], prior[key])
            self.assertEqual(len(report['cases']), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in report['cases']))
            self.assertEqual({r['id'] for r in report['cases'] if not r['pass']},
                             {'float-strict-sign', 'half-strict-sign'})

    def test_explicit_operations_exist_and_execute(self):
        root = Path(EVIDENCE)
        matrix = json.loads((root/'matrix-aggregates/matrix.json').read_text())
        for opcode in ['call', 'ret', 'extractelement', 'insertelement', 'extractvalue', 'insertvalue', 'sext', 'fadd']:
            row = matrix['operations']['llvm:'+opcode]
            for backend in ['native', 'cpu', 'intel']:
                self.assertTrue({'aggregate-flat', 'aggregate-nested'}.issubset(row['passing_semantic_cases'][backend]),
                                (opcode, backend, row['claimed_but_absent_from_air']))
