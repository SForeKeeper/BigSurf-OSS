"""Native replay accepts exact saved targets without changing pass formats."""
import hashlib
import json
import os
from pathlib import Path
import struct
import unittest

EVIDENCE = os.environ.get('BIGSURF_SAVED_ATTACHMENT_EVIDENCE')

@unittest.skipUnless(EVIDENCE, 'set saved attachment evidence root')
class SavedAttachment(unittest.TestCase):
    def test_saved_bgra_and_default_replay(self):
        root = Path(EVIDENCE)
        expected = (root / 'shadow-prefix-isolation/prefix-5-initial-0.bgra').read_bytes()
        saved = root / 'shadow-saved-draw5'
        provenance = json.loads((saved / 'provenance.json').read_text())
        self.assertEqual(hashlib.sha256((saved / 'capture/initial.bgra').read_bytes()).hexdigest(), provenance['input_sha256'])
        for initial, row in enumerate(provenance['runs']):
            actual = (saved / f'native-{initial}.bgra').read_bytes()
            self.assertEqual(row['exit'], 0)
            self.assertEqual(hashlib.sha256(actual).hexdigest(), row['sha256'])
            self.assertEqual(actual, expected)
            default = (root / f'native-saved-attachment-checks/default-{initial}.bgra').read_bytes()
            self.assertEqual(default, (root / f'shadow-prefix-isolation/prefix-5-initial-{initial}.bgra').read_bytes())

    def test_half_preservation_and_refusals(self):
        root = Path(EVIDENCE);directory = root / 'native-saved-attachment-checks'
        report = json.loads((directory / 'runs.json').read_text())
        source = Path(__file__).resolve().parents[2] / 'userspace/SurfinAir/corpus/replay_passes.h'
        self.assertEqual(hashlib.sha256(source.read_bytes()).hexdigest(), report['passes_source_sha256'])
        rows = {r['id']: r for r in report['runs']}
        for name in ('clear-load', 'short-extent'):
            self.assertNotEqual(rows[name]['exit'], 0)
            self.assertIsNone(rows[name]['output_sha256'])
            self.assertIn('saved attachment', rows[name]['stderr'])
        pattern = struct.pack('<4H', 0x8000, 1, 0xc000, 0x4400)
        a = (directory / 'half-0.rgba16').read_bytes()
        self.assertEqual(a, (directory / 'half-1.rgba16').read_bytes())
        for initial in (0, 1):
            self.assertEqual(rows[f'half-{initial}']['exit'], 0)
            self.assertEqual(hashlib.sha256(a).hexdigest(), rows[f'half-{initial}']['output_sha256'])
        for y in range(128):
            self.assertEqual(a[(y*256+218)*8:(y+1)*256*8], pattern*38)

if __name__ == '__main__':
    unittest.main()
