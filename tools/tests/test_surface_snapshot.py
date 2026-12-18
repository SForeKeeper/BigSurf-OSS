#!/usr/bin/env python3
"""ESP snapshots in deploy records (tools/esp_snapshot.py, surface.py save_esp), prune
--unnamed-kexts/--dry-run, and tools/compact-deploy-records.py.

The production code runs against a fake ESP directory; ssh is a local `sh -c` running the
same remote commands (as in test_surface_fallbacks.py). Nothing contacts the Surface."""
import contextlib
import importlib.util
import io
from pathlib import Path
import plistlib
import subprocess
import sys
import tarfile
import types
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


fb = load('surface_fallbacks_fixture', HERE / 'test_surface_fallbacks.py')
snap = load('esp_snapshot_under_test', ROOT / 'tools/esp_snapshot.py')
compact = load('compact_under_test', ROOT / 'tools/compact-deploy-records.py')


def tar_files(data):
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        return {m.name: archive.extractfile(m).read() for m in archive.getmembers() if m.isfile()}


def first_new(files, old):
    """The names an ESP tar's delta holds: the first file of each content OLD does not hold."""
    seen, names = set(old), set()
    for name, data in files.items():
        digest = snap.hashlib.sha256(data).hexdigest()
        if digest not in seen:
            seen.add(digest)
            names.add(name)
    return names


class SnapshotTests(unittest.TestCase):
    setUp = fb.FallbackTests.setUp
    stamp = fb.FallbackTests.stamp
    run_remote = fb.FallbackTests.run_remote
    kit = fb.FallbackTests.kit
    install = fb.FallbackTests.install
    slot = fb.FallbackTests.slot

    def esp_tar(self):
        return subprocess.run(['sh', '-c', f'cd {self.esp} && tar -cf - EFI'], capture_output=True, check=True).stdout

    def install_capturing(self, kit):
        seen = []
        rotate = self.s.rotate_fallbacks

        def spy(archive_bytes, record, *rest):
            seen.append(archive_bytes)
            return rotate(archive_bytes, record, *rest)
        with mock.patch.object(self.s, 'rotate_fallbacks', spy):
            self.install(kit)
        return seen[0], sorted(self.s.DEPLOYS.iterdir())[-1]

    def manifest(self, record):
        return snap.paths(record, 'esp-before')[0]

    def delta_names(self, record):
        with tarfile.open(snap.paths(record, 'esp-before')[1]) as archive:
            return {m.name for m in archive.getmembers()}

    def test_install_snapshot_round_trips_byte_identical(self):
        before = self.esp_tar()
        rotated, record = self.install_capturing(self.kit('kit1', ['A.kext', 'K1.kext'], ['K1.kext']))
        self.assertEqual(rotated, before)  # rotate_fallbacks gets the same archive as before
        self.assertFalse((record / 'esp-before.tar').exists())
        self.assertEqual(snap.files(self.manifest(record)), tar_files(before))
        self.assertEqual((record / 'esp-before.config.plist').read_bytes(), self.configs['kit0'])
        out = io.BytesIO()
        snap.rebuild_tar(self.manifest(record), out)
        self.assertEqual(tar_files(out.getvalue()), tar_files(before))
        snap.extract(self.manifest(record), self.tmp / 'tree')
        self.assertEqual(fb.digest_tree(self.tmp / 'tree'),
                         {n: snap.hashlib.sha256(d).hexdigest() for n, d in tar_files(before).items()})

    def test_a_second_install_writes_only_changed_files(self):
        _, first = self.install_capturing(self.kit('kit1', ['A.kext', 'K1.kext'], ['K1.kext']))
        before = self.esp_tar()
        rotated, second = self.install_capturing(self.kit('kit2', ['A.kext', 'K2.kext'], ['K2.kext']))
        self.assertEqual(rotated, before)
        old = {e['sha256'] for e in snap.load(self.manifest(first))['entries'] if e['type'] == 'file'}
        files = tar_files(before)
        changed = first_new(files, old)
        self.assertEqual(self.delta_names(second), changed)
        self.assertTrue(any(n.startswith('EFI/OC/Kexts/K1.kext/') for n in changed))
        # Slot 1 is EFI/OC as the first install found it; only its labels and the picker entries
        # ensure_slots adds to its config.plist are new.
        self.assertFalse(any(n.startswith('EFI/OC/Kexts/A.kext/') or n.startswith('EFI/OC-fallback-1/')
                             and not n.endswith(('fallback.json', 'SHA256SUMS', 'label.txt', 'config.plist'))
                             for n in changed))
        self.assertEqual(snap.files(self.manifest(second)), files)
        self.assertEqual(snap.load(self.manifest(second))['base'], f'../{first.name}/esp-before.manifest.json')

    def test_a_base_whose_delta_is_gone_is_not_pointed_into(self):
        _, first = self.install_capturing(self.kit('kit1', ['A.kext', 'K1.kext'], ['K1.kext']))
        snap.paths(first, 'esp-before')[1].unlink()
        before = self.esp_tar()
        _, second = self.install_capturing(self.kit('kit2', ['A.kext', 'K2.kext'], ['K2.kext']))
        self.assertEqual(self.delta_names(second), first_new(tar_files(before), ()))
        self.assertEqual(snap.files(self.manifest(second)), tar_files(before))

    def test_a_snapshot_failure_keeps_the_whole_tar(self):
        before = self.esp_tar()
        def refuse(*args):
            raise snap.SnapshotError('does not rebuild')
        broken = types.SimpleNamespace(**{**vars(snap), 'verify': refuse})
        with mock.patch.object(self.s, 'esp_snapshot', return_value=broken):
            with contextlib.redirect_stderr(io.StringIO()):
                _, record = self.install_capturing(self.kit('kit1', ['A.kext', 'K1.kext'], ['K1.kext']))
        self.assertEqual((record / 'esp-before.tar').read_bytes(), before)
        self.assertFalse(any(p.exists() for p in snap.paths(record, 'esp-before')))

    def prune_setup(self):
        kits = [self.kit(f'kit{i}', ['A.kext', f'K{i}.kext'], [f'K{i}.kext']) for i in (1, 2)]
        for kit in kits:
            self.install(kit)
        # K9 is named only by fallback 2's config.plist, with Enabled false (fallback.json does not list it).
        fb.write_kext(self.esp / 'EFI/OC/Kexts', 'K9.kext', '99999999-9999-9999-9999-999999999999')
        cfg = plistlib.loads((self.slot(2) / 'config.plist').read_bytes())
        cfg['Kernel']['Add'].append({'BundlePath': 'K9.kext', 'Enabled': False})
        (self.slot(2) / 'config.plist').write_bytes(plistlib.dumps(cfg))
        (self.esp / 'EFI/OC/config.plist.replaced-1').write_bytes(plistlib.dumps(fb.config(['R.kext'], 'replaced')))
        fb.write_kext(self.esp / 'EFI/OC/Kexts', 'R.kext', '33333333-3333-3333-3333-333333333333')
        fb.write_kext(self.esp / 'EFI/OC/Kexts', 'Stale.kext', '44444444-4444-4444-4444-444444444444')
        self.s.BASELINE = self.tmp / 'no-baseline'

    def test_prune_unnamed_kexts_dry_run_lists_and_changes_nothing(self):
        self.prune_setup()
        before = fb.digest_tree(self.esp)
        records = sorted(self.s.DEPLOYS.iterdir())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.prune([], backups=0, unnamed_kexts=True, dry_run=True)
        self.assertEqual(fb.digest_tree(self.esp), before)
        self.assertEqual(sorted(self.s.DEPLOYS.iterdir()), records)
        self.assertIn('would delete kexts: Old.kext, Stale.kext', out.getvalue())

    def test_prune_unnamed_kexts_never_touches_fallback_named_kexts(self):
        self.prune_setup()
        slots = {n: fb.digest_tree(self.slot(n)) for n in (1, 2)}
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.prune([], backups=0, unnamed_kexts=True)
        oc = self.esp / 'EFI/OC'
        self.assertEqual(sorted(p.name for p in (oc / 'Kexts').iterdir()), ['A.kext', 'K1.kext', 'K2.kext', 'K9.kext', 'R.kext'])
        self.assertEqual({n: fb.digest_tree(self.slot(n)) for n in (1, 2)}, slots)
        self.assertEqual(sorted(p.name for p in oc.glob('config.plist.*')), ['config.plist.replaced-1'])
        record = sorted(self.s.DEPLOYS.iterdir())[-1]
        self.assertTrue(record.name.endswith('-prune'))
        self.assertIn('EFI/OC/Kexts/Stale.kext/Contents/Info.plist', snap.files(self.manifest(record)))

    def test_compaction_converts_old_tars_and_dry_run_keeps_them(self):
        deploys = self.tmp / 'private/deploys'
        tars = {}
        for i, name in enumerate(('20261101T000000-a', '20261102T000000-b')):
            if i:
                self.install(self.kit('kit1', ['A.kext', 'K1.kext'], ['K1.kext']))
            (deploys / name).mkdir(parents=True)
            tars[name] = self.esp_tar()
            (deploys / name / 'esp-before.tar').write_bytes(tars[name])
        pull = self.tmp / 'private/lane/pull-1'
        pull.mkdir(parents=True)
        (pull / 'esp.tar').write_bytes(tars['20261102T000000-b'])
        (pull / 'EFI').mkdir()
        argv = ['compact', '--private', str(self.tmp / 'private'), 'scan', '--pulls']
        with mock.patch.object(sys, 'argv', argv), contextlib.redirect_stdout(io.StringIO()):
            compact.main()
        self.assertTrue(all((deploys / n / 'esp-before.tar').exists() for n in tars))
        self.assertFalse(list((self.tmp / 'private').rglob('*.manifest.json')))
        with mock.patch.object(sys, 'argv', argv + ['--apply']), contextlib.redirect_stdout(io.StringIO()):
            compact.main()
        for name, data in tars.items():
            self.assertFalse((deploys / name / 'esp-before.tar').exists())
            self.assertEqual(snap.files(self.manifest(deploys / name)), tar_files(data))
        self.assertFalse((pull / 'esp.tar').exists())
        self.assertEqual(snap.files(snap.paths(pull, 'esp')[0]), tar_files(tars['20261102T000000-b']))
        self.assertEqual(snap.load(snap.paths(pull, 'esp')[0])['delta_files'], 0)
        with tarfile.open(snap.paths(deploys / '20261102T000000-b', 'esp-before')[1]) as archive:
            self.assertFalse(any('A.kext' in m.name for m in archive.getmembers()))
        with mock.patch.object(sys, 'argv', ['compact', '--private', str(self.tmp / 'private'), 'check']), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(compact.main(), 0)


if __name__ == '__main__':
    unittest.main()
