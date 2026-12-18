"""N1 container integrity, complete verdicts, and negative comparison tests."""
import importlib.util
import json
import os
import plistlib
import struct
from types import SimpleNamespace
from unittest import mock
from pathlib import Path
import shutil
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('air_corpus', ROOT / 'userspace/SurfinAir/corpus/corpus.py')
corpus = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(corpus)
EVIDENCE = Path(os.environ['BIGSURF_N1_CORPUS']) if os.environ.get('BIGSURF_N1_CORPUS') else None


class ContainerTests(unittest.TestCase):
    def test_truncated_and_unknown_containers(self):
        for data in (b'', b'MTLB', b'\xca\xfe\xba\xbe', b'not a library'):
            with self.subTest(data=data), self.assertRaises(ValueError):
                for _, sliced in corpus.air_slices(data):
                    corpus.parse_metallib(sliced)

    def test_pins_agree_with_repository_lock(self):
        pins = json.loads((ROOT / 'userspace/SurfinAir/corpus/pins.json').read_text())
        refs = {row.split('\t')[0]: row.split('\t')[3] for row in (ROOT/'refs.lock').read_text().splitlines()
                if row and not row.startswith('#')}
        for key in ('air_frontend', 'cpu_baseline_mesa', 'surface_adapter_mesa', 'alternative_air_reader'):
            self.assertEqual(refs[pins[key]['reference']], pins[key]['commit'])


class InventoryOnlyTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)/'system'
        self.output = Path(self.tmp.name)/'inventory'
        self.version = {'ProductVersion': '99.0', 'ProductBuildVersion': 'fixture-build'}
        path = self.root/'System/Library/CoreServices/SystemVersion.plist'
        path.parent.mkdir(parents=True)
        path.write_bytes(plistlib.dumps(self.version))
        self.blob = b'fixture AIR payload'
        tags = [(b'NAME', b'fixture_kernel\0'), (b'TYPE', b'\2'),
                (b'OFFT', struct.pack('<3Q', 0, 0, 0)),
                (b'MDSZ', struct.pack('<Q', len(self.blob))),
                (b'HASH', bytes.fromhex(corpus.sha(self.blob))),
                (b'VERS', struct.pack('<4H', 2, 9, 3, 0))]
        record = b''.join(tag+struct.pack('<H', len(value))+value for tag, value in tags)+b'ENDT'
        table = struct.pack('<II', 1, len(record)+4)+record
        offset = 88+len(table)
        self.library = b'MTLB'+bytes(12)+struct.pack('<9Q', offset+len(self.blob),
            88, len(table), offset, 0, offset, 0, offset, len(self.blob))+table+self.blob
        for path in corpus.SYSTEM_LIBS.values():
            target = self.root/path.relative_to('/')
            target.parent.mkdir(parents=True)
            target.write_bytes(self.library)
        self.args = SimpleNamespace(output=self.output, system_root=self.root)

    def test_extracts_without_external_commands_and_preserves_provenance(self):
        with mock.patch.object(corpus.subprocess, 'run', side_effect=AssertionError('external command')):
            corpus.inventory_only(self.args)
        inventory = json.loads((self.output/'inventory.json').read_text())
        self.assertEqual([x['name'] for x in inventory], list(corpus.SYSTEM_LIBS))
        for library in inventory:
            self.assertEqual((self.output/library['original_file']).read_bytes(), self.library)
            self.assertEqual(library['source_sha256'], corpus.sha(self.library))
            function = library['slices'][0]['functions'][0]
            self.assertEqual(function['name'], 'fixture_kernel')
            self.assertEqual((self.output/function['file']).read_bytes(), self.blob)
        provenance = json.loads((self.output/'provenance.json').read_text())
        self.assertEqual(provenance['os'], self.version)
        self.assertFalse(provenance['native_execution'])
        files = json.loads((self.output/'files.json').read_text())
        for name, digest in files.items():
            self.assertEqual(corpus.sha((self.output/name).read_bytes()), digest)
        self.assertFalse((self.output/'native.json').exists())

    def test_existing_output_is_not_overwritten(self):
        self.output.mkdir()
        marker = self.output/'marker'; marker.write_text('preserve')
        with self.assertRaises(FileExistsError):
            corpus.inventory_only(self.args)
        self.assertEqual(marker.read_text(), 'preserve')

    def test_corrupt_source_cannot_produce_completed_manifest(self):
        path = self.root/next(iter(corpus.SYSTEM_LIBS.values())).relative_to('/')
        data = bytearray(path.read_bytes()); data[-1] ^= 1; path.write_bytes(data)
        with self.assertRaisesRegex(ValueError, 'AIR HASH mismatch'):
            corpus.inventory_only(self.args)
        self.assertFalse((self.output/'files.json').exists())


@unittest.skipUnless(EVIDENCE, 'set BIGSURF_N1_CORPUS to an N1 corpus build')
class CorpusTests(unittest.TestCase):
    def test_artifact_hashes_and_complete_verdict(self):
        files = json.loads((EVIDENCE/'files.json').read_text())
        for path, expected in files.items():
            with self.subTest(path=path):
                self.assertEqual(corpus.sha((EVIDENCE/path).read_bytes()), expected)
        result = corpus.verify(EVIDENCE)
        self.assertTrue(result['pass'])
        self.assertEqual(len(result['cases']), len(json.loads((EVIDENCE/'cases.json').read_text())['cases']))
        self.assertGreaterEqual(len(result['cases']), 12)

    def test_extracted_air_matches_container(self):
        inventory = json.loads((EVIDENCE/'inventory.json').read_text())
        for library in inventory:
            for sliced in library['slices']:
                records = corpus.parse_metallib((EVIDENCE/sliced['file']).read_bytes())
                self.assertEqual(len(records), len(sliced['functions']))
                for parsed, stored in zip(records, sliced['functions']):
                    self.assertEqual(parsed['name'], stored['name'])
                    self.assertEqual(parsed['blob'], (EVIDENCE/stored['file']).read_bytes())

    def test_corrupt_bitcode_rejected(self):
        data = bytearray((EVIDENCE/'libraries/fixtures.metallib').read_bytes())
        records = corpus.parse_metallib(bytes(data))
        blob = records[0]['blob']
        offset = data.find(blob)
        self.assertGreaterEqual(offset, 0)
        data[offset + 24] ^= 1
        with self.assertRaisesRegex(ValueError, 'AIR HASH mismatch'):
            corpus.parse_metallib(bytes(data))

    def test_changed_output_and_missing_case_cannot_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for folder in ('inputs', 'outputs'):
                shutil.copytree(EVIDENCE/folder, root/folder)
            for file in ('cases.json', 'native.json'):
                shutil.copyfile(EVIDENCE/file, root/file)
            output = root/'outputs/integer-branch-guard.bin'
            data = bytearray(output.read_bytes()); data[0] ^= 1; output.write_bytes(data)
            self.assertFalse(corpus.verify(root)['pass'])
            report = json.loads((root/'native.json').read_text())
            report['cases'].pop()
            corpus.save_json(root/'native.json', report)
            with self.assertRaisesRegex(ValueError, 'inventory mismatch'):
                corpus.verify(root)


if __name__ == '__main__':
    unittest.main()
