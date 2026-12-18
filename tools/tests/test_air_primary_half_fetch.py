"""Primary half framebuffer fetch and captured shadow source evidence."""
import importlib.util
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest

EVIDENCE = os.environ.get('BIGSURF_PRIMARY_HALF_FETCH_EVIDENCE')

@unittest.skipUnless(EVIDENCE, 'set primary half fetch evidence root')
class PrimaryHalfFetch(unittest.TestCase):
    def test_saved_pixels_bit_exact(self):
        root = Path(EVIDENCE)
        corpus = root / 'native-primary-half-fetch'
        cases = {c['id']: c for c in json.loads((corpus / 'cases.json').read_text())['cases']}
        for name in ('framebuffer-half-saved-1', 'framebuffer-half-saved-2', 'framebuffer-half-saved-5', 'framebuffer-half-clear'):
            case = cases[name]
            if 'initial_target' in case:
                initial = list(struct.iter_unpack('<4H', (corpus / case['initial_target']).read_bytes()))
                expected = bytearray()
                shift = case['draw_count'] % 3
                for i, pixel in enumerate(initial):
                    y, x = divmod(i, 64)
                    order = [(c + shift) % 3 for c in range(3)] + [3] if 1 <= x < 62 and 1 <= y < 7 else range(4)
                    expected.extend(struct.pack('<4H', *(pixel[c] for c in order)))
            else:
                expected = struct.pack('<4H', 0x4400, 0xc000, 0x3800, 0x3c00) * 512
            self.assertEqual((corpus / case['expected']).read_bytes(), expected)
            for path in (corpus / 'outputs' / (name + '.bin'), root / 'cpu-primary-half-fetch' / (name + '.bin'), root / 'intel-primary-half-fetch' / ('direct-nir-' + name + '.bin')):
                self.assertEqual(path.read_bytes(), expected, str(path))

    def test_corpus_execution(self):
        root = Path(EVIDENCE)
        for backend, count in [('cpu', 209), ('intel', 211)]:
            rows = json.loads((root / (backend + '-primary-half-fetch') / 'results.json').read_text())['cases']
            self.assertEqual(len(rows), count)
            self.assertTrue(all(r['exit'] == 0 and r['matches_oracle'] for r in rows))
            self.assertEqual({r['id'] for r in rows if not r['pass']}, {'float-strict-sign', 'half-strict-sign'})

    def test_shadow_isolation(self):
        source = Path(__file__).resolve().parents[2] / 'userspace/SurfinAir/corpus/analyze_shadow_source.py'
        spec = importlib.util.spec_from_file_location('shadow_source', source)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'report.json'
            module.analyze(Path(EVIDENCE), output)
            report = json.loads(output.read_text())
        self.assertEqual(report, json.loads((Path(EVIDENCE) / 'shadow-source-isolation.json').read_text()))
        self.assertEqual(report['portable_half_different_pixels'], 0)
        for backend in ('cpu', 'intel'):
            self.assertEqual(report['source'][backend]['half_channel_differences_rgba'], [0, 0, 0, 3600])
            for draw, count in [('4', 88), ('5', 67)]:
                self.assertEqual(report['prefixes'][draw][backend]['channel_differences_bgra'], [0, 0, 0, count])
        self.assertTrue(all(v['own_unorm_different_bytes'] == 0 for v in report['source'].values()))

if __name__ == '__main__':
    unittest.main()
