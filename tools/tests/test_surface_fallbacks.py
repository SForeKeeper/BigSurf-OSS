#!/usr/bin/env python3
"""Fallback rotation, prune exclusion and EFI/BigSurf setup in tools/surface.py.

The production code runs against a fake ESP directory; ssh is replaced by a local `sh -c`
that runs the same remote commands, and the root helper's mount/unmount are no-ops.
Nothing contacts the Surface."""
import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import plistlib
import shlex
import struct
import subprocess
import tempfile
import unittest
from unittest import mock
import uuid

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def macho(identity):
    command = struct.pack('<II', 0x1b, 24) + uuid.UUID(identity).bytes
    header = struct.pack('<8I', 0xfeedfacf, 0x01000007, 3, 0xb, 1, len(command), 0, 0)
    return header + command


def write_kext(parent, name, identity, version='1'):
    bundle = parent / name
    (bundle / 'Contents/MacOS').mkdir(parents=True)
    (bundle / 'Contents/Info.plist').write_bytes(plistlib.dumps(
        {'CFBundleIdentifier': 'org.bigsurf.' + name[:-5], 'CFBundleVersion': version, 'CFBundleExecutable': name[:-5]}))
    (bundle / 'Contents/MacOS' / name[:-5]).write_bytes(macho(identity))


def config(kexts, tag):
    return {'ACPI': {}, 'Booter': {}, 'DeviceProperties': {}, 'Misc': {'Tag': tag}, 'NVRAM': {},
            'PlatformInfo': {}, 'UEFI': {},
            'Kernel': {'Quirks': {}, 'Add': [{'BundlePath': k, 'Enabled': True, 'PlistPath': 'Contents/Info.plist',
                                              'ExecutablePath': f'Contents/MacOS/{k[:-5]}'} for k in kexts]}}


def digest_tree(path):
    return {str(f.relative_to(path)): hashlib.sha256(f.read_bytes()).hexdigest()
            for f in sorted(path.rglob('*')) if f.is_file()}


class QuietHibernate:
    """surface.SurfaceHibernate on a disarmed Surface: no arm record, hibernatemode 0, no image variable (the
    ESP writes are gated on hibernation, #681; the fake ssh would otherwise read the host's own pmset)."""
    def read_state(self):
        return None

    def text(self, command):
        return {'pmset -g custom': 'AC Power:\n hibernatemode 0\n sleep 0\n',
                'pmset -g': 'System-wide power settings:\n SleepDisabled 1\n'}.get(command)


class FallbackTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='surface-fallbacks-'))
        self.addCleanup(subprocess.run, ['rm', '-rf', str(self.tmp)])
        self.s = load_surface()
        self.esp = self.tmp / 'esp'
        self.s.ROOT = self.tmp
        self.s.DEPLOYS = self.tmp / 'deploys'
        self.s.MOUNT = str(self.esp)
        self.s.LEASE = str(self.tmp / 'lease.json')
        self.s.OC_BUILD = self.tmp / 'no-build'
        self.s.OCVALIDATE = self.tmp / 'no-ocvalidate'
        (self.tmp / 'lease.json').write_text(json.dumps({'holder': 'lane-t', 'since': 'now'}))
        self.ticks = 0
        self.fault = None
        self.commands = []
        self.nvram = '-v'
        oc = self.esp / 'EFI/OC'
        for name, data in {'EFI/BOOT/BOOTx64.efi': b'bootstrap', 'EFI/OC/OpenCore.efi': b'opencore',
                           'EFI/OC/Drivers/OpenRuntime.efi': b'runtime', 'EFI/OC/Tools/OpenShell.efi': b'shell',
                           'EFI/OC/ACPI/SSDT-X.aml': b'ssdt', 'EFI/OC/config.plist.before-old-1': b'old'}.items():
            (self.esp / name).parent.mkdir(parents=True, exist_ok=True)
            (self.esp / name).write_bytes(data)
        write_kext(oc / 'Kexts', 'A.kext', '11111111-1111-1111-1111-111111111111')
        write_kext(oc / 'Kexts', 'Old.kext', '22222222-2222-2222-2222-222222222222')
        self.configs = {'kit0': plistlib.dumps(config(['A.kext'], 'kit0'))}
        (oc / 'config.plist').write_bytes(self.configs['kit0'])
        self.patches = [mock.patch.object(self.s, 'ssh_run', self.run_remote),
                        mock.patch.object(self.s, 'SurfaceHibernate', QuietHibernate),
                        mock.patch.object(self.s, 'stamp', self.stamp),
                        mock.patch.object(self.s, 'esp_free', return_value=1 << 30)]
        for p in self.patches:
            p.start()
            self.addCleanup(p.stop)

    def stamp(self):
        self.ticks += 1
        return f'20261111T12{self.ticks // 60:02d}{self.ticks % 60:02d}'

    def run_remote(self, command, data=None, timeout=300):
        self.commands.append(command)
        if command.startswith(f'sudo -n {self.s.HELPER} '):
            if ' boot-args ' in command:
                self.nvram = shlex.split(command)[-1]
            return subprocess.CompletedProcess(command, 0, b'', b'')
        if command.startswith('nvram boot-args'):
            if self.nvram is None:
                return subprocess.CompletedProcess(command, 1, b'', b"nvram: Error getting variable - 'boot-args'")
            return subprocess.CompletedProcess(command, 0, f'boot-args\t{self.nvram}\n'.encode(), b'')
        result = subprocess.run(['sh', '-c', command], input=data, capture_output=True, timeout=timeout)
        if self.fault:
            self.fault(command)
        return result

    def kit(self, name, kexts, new=()):
        kit = self.tmp / 'kits' / name
        (kit / 'Kexts').mkdir(parents=True)
        for k in new:
            write_kext(kit / 'Kexts', k, str(uuid.uuid5(uuid.NAMESPACE_DNS, k)))
        (kit / 'kit.json').write_text(json.dumps({'name': name, 'holder': 'lane-t', 'risk': 'unattended',
                                                  'description': name}))
        self.configs[name] = plistlib.dumps(config(kexts, name))
        (kit / 'config.plist').write_bytes(self.configs[name])
        return kit

    def install(self, kit):
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.install(kit)

    def slot(self, n):
        return self.esp / f'EFI/OC-fallback-{n}'

    def slot_meta(self, n):
        return json.loads((self.slot(n) / 'fallback.json').read_text())

    def slots(self):
        return sorted(p.name for p in (self.esp / 'EFI').iterdir() if p.name.startswith('OC-fallback'))

    def test_install_rotates_two_slots_and_drops_the_oldest(self):
        kits = [self.kit(f'kit{i}', ['A.kext', f'K{i}.kext'], [f'K{i}.kext']) for i in range(1, 5)]
        # Add a disabled entry in kit3 whose kext is on the ESP; fallback_tree must not copy it into slot 1.
        cfg3 = plistlib.loads(self.configs['kit3'])
        cfg3['Kernel']['Add'].append({'BundlePath': 'Old.kext', 'Enabled': False, 'PlistPath': 'Contents/Info.plist',
                                      'ExecutablePath': 'Contents/MacOS/Old'})
        self.configs['kit3'] = plistlib.dumps(cfg3)
        (kits[2] / 'config.plist').write_bytes(self.configs['kit3'])
        for done, kit in enumerate(kits, start=1):
            self.install(kit)
            expected = [f'kit{done - j}' for j in range(1, min(done, 2) + 1)]
            self.assertEqual(self.slots(), [f'OC-fallback-{n}' for n in range(1, len(expected) + 1)])
            for n, name in enumerate(expected, start=1):
                meta = self.slot_meta(n)
                # Installs add the picker entries; the slot made from kit0's tree gets them added.
                # Every slot applies the boot-args NVRAM held when it was made (the double's nvram reads '-v').
                installed = self.s.with_boot_args(self.s.with_picker_entries(self.configs[name]), '-v', True)
                self.assertEqual(meta['config_sha256'], hashlib.sha256(installed).hexdigest())
                self.assertEqual((self.slot(n) / 'config.plist').read_bytes(), installed)
                self.assertEqual(meta['kit'], 'unknown' if name == 'kit0' else name)
        # Slot 1 holds what EFI/OC was before kit4: kit3's config and only enabled kexts.
        files = set(digest_tree(self.slot(1)))
        self.assertIn('OpenCore.efi', files)
        self.assertIn('Drivers/OpenRuntime.efi', files)
        self.assertIn('Kexts/K3.kext/Contents/MacOS/K3', files)
        self.assertFalse(any(f.startswith(('Kexts/Old.kext', 'Kexts/K2.kext', 'config.plist.')) for f in files))
        meta = self.slot_meta(1)
        self.assertEqual({k['bundle']: (k['enabled'], k['present'], k['uuid']) for k in meta['kexts']},
                         {'A.kext': (True, True, '11111111-1111-1111-1111-111111111111'),
                          'K3.kext': (True, True, str(uuid.uuid5(uuid.NAMESPACE_DNS, 'K3.kext')).upper()),
                          'Old.kext': (False, False, None)})
        self.assertEqual(meta['source_record'][-5:], '-kit3')
        record = sorted(self.s.DEPLOYS.iterdir())[-1]
        rotation = json.loads((record / 'fallbacks.json').read_text())
        self.assertEqual(sorted(rotation['before']), ['1', '2'])
        self.assertIn('dropped', rotation['action'])  # kit1's tree left slot 2
        self.assertEqual(rotation['before']['2'], rotation['action'].split('dropped ')[1])
        self.assertIn('kit2', rotation['after']['2'])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        self.assertEqual(out.getvalue().count(' verified '), 2)
        # A slot that changed on the ESP no longer verifies.
        (self.slot(2) / 'config.plist').write_bytes(b'changed')
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        self.assertIn('fallback 2: ', out.getvalue())
        self.assertEqual(out.getvalue().count('DOES NOT VERIFY'), 1)

    def test_a_tree_already_kept_moves_to_slot_one_instead_of_a_copy(self):
        a = self.kit('a', ['A.kext', 'KA.kext'], ['KA.kext'])
        b = self.kit('b', ['A.kext', 'KB.kext'], ['KB.kext'])
        for kit in (a, b, a):
            self.install(kit)
        self.assertEqual([self.slot_meta(n)['kit'] for n in (1, 2)], ['b', 'a'])
        copies = sum('COPYFILE_DISABLE' in c for c in self.commands)
        self.install(b)  # EFI/OC holds a's tree again, which is slot 2
        self.assertEqual(sum('COPYFILE_DISABLE' in c for c in self.commands), copies)
        self.assertEqual([self.slot_meta(n)['kit'] for n in (1, 2)], ['a', 'b'])
        self.assertEqual(len(self.slots()), 2)
        before = {n: digest_tree(self.slot(n)) for n in (1, 2)}
        self.install(b)  # EFI/OC holds b's tree, which is slot 2 again: moved, not copied
        self.assertEqual([self.slot_meta(n)['kit'] for n in (1, 2)], ['b', 'a'])
        self.assertEqual(digest_tree(self.slot(1)), before[2])
        self.assertEqual(digest_tree(self.slot(2)), before[1])
        record = sorted(self.s.DEPLOYS.iterdir())[-1]
        self.install(self.kit('b2', ['A.kext', 'KB.kext']))
        self.assertEqual(self.slot_meta(1)['kit'], 'b')  # b's tree was slot 1: nothing moves
        self.assertIn('already is fallback 1', json.loads((sorted(self.s.DEPLOYS.iterdir())[-1] / 'fallbacks.json').read_text())['action'])
        self.assertNotEqual(record, sorted(self.s.DEPLOYS.iterdir())[-1])

    EVERYDAY = 'keepsyms=1 bigsurfxe=1 bigsurf-display=2 bigsurf-accel-boot=1'
    INERT = 'keepsyms=1 bigsurfxe=1'

    def opencore_boot(self, config_path):
        """The boot-args after OpenCore starts with CONFIG_PATH: a variable listed in NVRAM.Delete is deleted, and
        Add sets one that is absent (Configuration.tex, NVRAM "Add")."""
        value, applied, _ = self.s.config_boot_args(plistlib.loads(config_path.read_bytes()))
        if applied or self.nvram is None:
            self.nvram = value
        return self.nvram

    def restore_slot(self, n):
        """EFI/BigSurf/use.nsh N: the slot's config.plist over EFI/OC/config.plist."""
        (self.esp / 'EFI/OC/config.plist').write_bytes((self.slot(n) / 'config.plist').read_bytes())

    def set_boot_args(self, value, **flags):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.s.set_boot_args(value, exact=True, **flags)

    def live(self):
        return self.s.config_boot_args(plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes()))

    def test_install_records_the_boot_args_in_the_live_config_and_applies_them_in_the_fallback(self):
        self.nvram = self.EVERYDAY
        self.install(self.kit('a', ['A.kext']))
        self.assertEqual(self.live(), (self.EVERYDAY, False, None))   # a default; the NVRAM value persists
        self.assertEqual(self.s.config_boot_args(plistlib.loads((self.slot(1) / 'config.plist').read_bytes())),
                         (self.EVERYDAY, True, None))
        self.assertEqual(self.slot_meta(1)['boot_args_applied'], self.EVERYDAY)
        self.nvram = 'garbage=1'   # whatever NVRAM holds, the slot puts its value back
        self.restore_slot(1)
        self.assertEqual(self.opencore_boot(self.esp / 'EFI/OC/config.plist'), self.EVERYDAY)
        # Booting the slot's own OpenCore (Surface UEFI "BigSurf fallback 1") reads the same config.
        self.nvram = 'garbage=1'
        self.assertEqual(self.opencore_boot(self.slot(1) / 'config.plist'), self.EVERYDAY)

    def test_a_runs_boot_args_change_only_the_live_config_and_fallback_one_brings_back_the_everyday_value(self):
        self.nvram = 'keepsyms=1 older=1 bigsurfxe=1 bigsurf-display=2 bigsurf-accel-boot=1'
        self.install(self.kit('a', ['A.kext']))
        self.nvram = self.EVERYDAY
        self.install(self.kit('b', ['A.kext', 'KB.kext'], ['KB.kext']))
        slots = {n: digest_tree(self.slot(n)) for n in (1, 2)}
        with self.assertRaises(SystemExit):   # the inert value needs --inert-ok
            self.set_boot_args(self.INERT, run=True)
        self.set_boot_args(self.INERT, run=True, inert_ok=True)
        self.assertEqual(self.nvram, self.INERT)
        self.assertEqual(self.live(), (self.INERT, False, self.EVERYDAY))
        self.assertEqual({n: digest_tree(self.slot(n)) for n in (1, 2)}, slots)   # the fallbacks are not written
        # An install during the run: the new live config keeps the run's value and the mark; the slot made from b's
        # tree applies the everyday value, not the inert one NVRAM holds.
        self.install(self.kit('c', ['A.kext']))
        self.assertEqual(self.live(), (self.INERT, False, self.EVERYDAY))
        self.assertEqual(self.slot_meta(1)['kit'], 'b')
        self.assertEqual(self.s.config_boot_args(plistlib.loads((self.slot(1) / 'config.plist').read_bytes())),
                         (self.EVERYDAY, True, None))
        # The inert boot loops: restoring fallback N gives the value of when slot N was made.
        for n, want in ((1, self.EVERYDAY), (2, self.EVERYDAY)):
            self.nvram = self.INERT
            self.restore_slot(n)
            self.assertEqual(self.opencore_boot(self.esp / 'EFI/OC/config.plist'), want, n)
        # The run ends with the everyday value (no --run): the mark goes.
        self.install(self.kit('d', ['A.kext']))
        self.set_boot_args(self.EVERYDAY)
        self.assertEqual(self.live(), (self.EVERYDAY, False, None))

    def test_the_guards_refuse_a_config_without_boot_args(self):
        before = digest_tree(self.esp)
        self.nvram = None
        with self.assertRaises(SystemExit) as e:
            self.install(self.kit('a', ['A.kext']))
        self.assertIn('without boot-args', str(e.exception.code))
        self.assertEqual(digest_tree(self.esp), before)
        with self.assertRaises(SystemExit):
            self.s.with_boot_args(self.configs['kit0'], '  ', True)

    def test_setup_applies_the_value_an_older_slot_recorded(self):
        build = self.tmp / 'build'
        for name, data in {'Tools/OpenShell.efi': b'shell', 'Tools/OpenControl.efi': b'control',
                           'Drivers/OpenRuntime.efi': b'runtime'}.items():
            (build / name).parent.mkdir(parents=True, exist_ok=True)
            (build / name).write_bytes(data)
        self.s.OC_BUILD = build
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.rotate_only()
        # A slot made before boot-args were applied: its config as archived, its fallback.json with the nvram line.
        meta = self.slot_meta(1)
        meta['boot_args'] = 'boot-args\t' + self.EVERYDAY
        (self.slot(1) / 'config.plist').write_bytes(self.configs['kit0'])
        sums = {n: hashlib.sha256((self.slot(1) / n).read_bytes()).hexdigest() for n in self.s.read_sums(str(self.slot(1)))}
        text = self.s.sums_text(sums)
        (self.slot(1) / 'SHA256SUMS').write_text(text)
        meta.update(config_sha256=sums['config.plist'], tree_sha256=hashlib.sha256(text.encode()).hexdigest())
        (self.slot(1) / 'fallback.json').write_text(json.dumps(meta))
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.s.fallbacks(setup=True)
        self.assertEqual(self.s.config_boot_args(plistlib.loads((self.slot(1) / 'config.plist').read_bytes())),
                         (self.EVERYDAY, True, None))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        self.assertIn(' verified ', out.getvalue())
        self.assertIn('boot-args applied (4 tokens)', out.getvalue())

    def test_rotate_without_a_kit_fills_slot_one_once(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.rotate_only()
            self.s.rotate_only()
        self.assertEqual(self.slots(), ['OC-fallback-1'])
        self.assertEqual((self.slot(1) / 'config.plist').read_bytes(), self.s.with_boot_args(self.configs['kit0'], '-v', True))
        self.assertEqual((self.esp / 'EFI/OC/config.plist').read_bytes(), self.configs['kit0'])
        self.install(self.kit('a', ['A.kext']))  # EFI/OC still is slot 1: no second copy
        self.assertEqual(self.slots(), ['OC-fallback-1'])

    def test_a_short_write_stops_before_the_kit_and_keeps_the_slots(self):
        self.install(self.kit('a', ['A.kext', 'KA.kext'], ['KA.kext']))
        kept = digest_tree(self.slot(1))
        oc_config = (self.esp / 'EFI/OC/config.plist').read_bytes()
        (self.esp / 'EFI/OC-fallback-new').mkdir()  # left by an interrupted run

        def short_write(command):
            if 'COPYFILE_DISABLE' in command:
                target = self.esp / 'EFI/OC-fallback-new/Kexts/KA.kext/Contents/MacOS/KA'
                target.write_bytes(target.read_bytes()[:20])
        self.fault = short_write
        with self.assertRaises(SystemExit) as raised, contextlib.redirect_stdout(io.StringIO()):
            self.s.install(self.kit('b', ['A.kext'], []))
        self.assertIn('did not verify', str(raised.exception))
        self.assertEqual(self.slots(), ['OC-fallback-1'])
        self.assertEqual(digest_tree(self.slot(1)), kept)
        self.assertEqual((self.esp / 'EFI/OC/config.plist').read_bytes(), oc_config)

    def test_a_lost_link_while_hashing_kexts_never_mounted_the_esp_read_write(self):
        # R20: the link died during the shasum of an existing kext and left the ESP mounted read-write.
        self.install(self.kit('a', ['A.kext', 'KA.kext'], ['KA.kext']))
        self.commands.clear()

        def lost_link(command):
            if 'shasum' in command:
                return subprocess.CompletedProcess(command, 255, b'', b'Connection closed')
        self.fault = None
        real = self.run_remote
        with mock.patch.object(self.s, 'ssh_run', lambda c, data=None, timeout=300: lost_link(c) or real(c, data, timeout)), \
                self.assertRaises(SystemExit), contextlib.redirect_stdout(io.StringIO()):
            self.s.install(self.kit('b', ['A.kext', 'KA.kext'], ['KA.kext']))
        helper = [c for c in self.commands if c.startswith(f'sudo -n {self.s.HELPER} ')]
        self.assertEqual(helper[0], f'sudo -n {self.s.HELPER} mount-ro')
        self.assertFalse([c for c in helper if 'mount-rw' in c])
        self.assertEqual(helper[-1], f'sudo -n {self.s.HELPER} unmount')
        self.assertFalse(any('OC-fallback-new' in c for c in self.commands))

    def test_install_reads_read_only_and_writes_in_one_read_write_mount(self):
        self.install(self.kit('a', ['A.kext', 'KA.kext'], ['KA.kext']))
        self.commands.clear()
        self.install(self.kit('b', ['A.kext', 'KA.kext'], ['KA.kext']))
        helper = [c.split()[3] for c in self.commands if c.startswith(f'sudo -n {self.s.HELPER} ')]
        self.assertEqual(helper, ['mount-ro', 'unmount', 'mount-rw', 'unmount'])
        rw = self.commands.index(f'sudo -n {self.s.HELPER} mount-rw')
        self.assertFalse([c for c in self.commands[:rw] if 'shasum' not in c and ('mv ' in c or 'cat >' in c or 'mkdir' in c)])

    def test_install_aml_before_activating_config_and_keep_old_fallback(self):
        name = 'SSDT-BS-LPS0.aml'
        oc = self.esp / 'EFI/OC'
        kit = self.kit('s0ix', ['A.kext'])
        updated = plistlib.loads((kit / 'config.plist').read_bytes())
        updated['ACPI']['Add'] = [{'Path': name, 'Enabled': True}]
        (kit / 'config.plist').write_bytes(plistlib.dumps(updated))
        with self.assertRaisesRegex(SystemExit, 'neither in the kit nor on the ESP'):
            self.install(kit)
        self.assertEqual((oc / 'config.plist').read_bytes(), self.configs['kit0'])

        (kit / 'ACPI').mkdir()
        table = kit / 'ACPI' / name
        table.write_bytes(b's0ix-aml')

        def corrupt_staged(command):
            staging = self.esp / self.s.ACPI_STAGE
            if f'cd {staging} && tar -xf -' in command:
                (staging / name).write_bytes(b'corrupt')

        self.fault = corrupt_staged
        with self.assertRaisesRegex(SystemExit, 'did not verify after staging'):
            self.install(kit)
        self.assertEqual(self.slots(), [])
        self.assertEqual((oc / 'config.plist').read_bytes(), self.configs['kit0'])
        self.fault = None

        self.install(kit)
        self.assertEqual((oc / 'ACPI' / name).read_bytes(), table.read_bytes())
        self.assertEqual(plistlib.loads((oc / 'config.plist').read_bytes())['ACPI'], updated['ACPI'])
        self.assertFalse((self.slot(1) / 'ACPI' / name).exists())
        self.assertFalse((self.esp / self.s.ACPI_STAGE).exists())
        self.assertEqual((self.slot(1) / 'ACPI' / 'SSDT-X.aml').read_bytes(), b'ssdt')
        self.assertEqual(plistlib.loads((self.slot(1) / 'config.plist').read_bytes())['ACPI'], {})

        current = (oc / 'config.plist').read_bytes()
        table.rename(table.with_name(name.lower()))
        table.with_name(name.lower()).write_bytes(b'collision')
        with self.assertRaisesRegex(SystemExit, 'exists on the ESP with different content'):
            self.install(kit)
        self.assertEqual((oc / 'config.plist').read_bytes(), current)
        self.assertEqual((oc / 'ACPI' / name).read_bytes(), b's0ix-aml')

    def test_a_full_esp_drops_oldest_slot_first_or_stops(self):
        with mock.patch.object(self.s, 'esp_free', return_value=1000), \
                self.assertRaises(SystemExit) as raised, contextlib.redirect_stdout(io.StringIO()):
            self.s.install(self.kit('first', ['A.kext']))
        self.assertIn('bytes free', str(raised.exception))
        self.assertEqual(self.slots(), [])
        self.assertEqual((self.esp / 'EFI/OC/config.plist').read_bytes(), self.configs['kit0'])
        for i in range(1, 3):
            self.install(self.kit(f'kit{i}', ['A.kext', f'K{i}.kext'], [f'K{i}.kext']))
        oldest = self.slot_meta(2)['config_sha256']
        with mock.patch.object(self.s, 'esp_free', side_effect=[1000, 1 << 30]):
            self.install(self.kit('kit3', ['A.kext']))
        self.assertEqual(len(self.slots()), 2)
        self.assertNotIn(oldest, [self.slot_meta(n)['config_sha256'] for n in range(1, 3)])
        self.assertEqual(self.slot_meta(1)['kit'], 'kit2')

    def test_prune_keeps_enabled_fallback_kexts_and_prunes_disabled_and_extra_slots(self):
        kits = [self.kit(f'kit{i}', ['A.kext', f'K{i}.kext'], [f'K{i}.kext']) for i in range(1, 4)]
        for kit in kits:
            self.install(kit)
        self.s.BASELINE = kits[-1]
        # Simulate a legacy slot 1 containing a disabled kext plus a legacy OC-fallback-3 directory.
        write_kext(self.slot(1) / 'Kexts', 'Disabled.kext', '99999999-9999-9999-9999-999999999999')
        cfg1 = plistlib.loads((self.slot(1) / 'config.plist').read_bytes())
        cfg1['Kernel']['Add'].append({'BundlePath': 'Disabled.kext', 'Enabled': False, 'PlistPath': 'Contents/Info.plist',
                                      'ExecutablePath': 'Contents/MacOS/Disabled'})
        (self.slot(1) / 'config.plist').write_bytes(plistlib.dumps(cfg1))
        meta1 = self.slot_meta(1)
        meta1['kexts'].append({'bundle': 'Disabled.kext', 'enabled': False, 'present': True,
                               'id': 'org.bigsurf.Disabled', 'version': '1', 'uuid': '99999999-9999-9999-9999-999999999999'})
        (self.slot(1) / 'fallback.json').write_text(json.dumps(meta1))
        (self.esp / 'EFI/OC-fallback-3/Kexts').mkdir(parents=True)
        write_kext(self.esp / 'EFI/OC-fallback-3/Kexts', 'Legacy.kext', '88888888-8888-8888-8888-888888888888')
        slot2_before = digest_tree(self.slot(2))
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.prune([], backups=0)
        kexts = sorted(p.name for p in (self.esp / 'EFI/OC/Kexts').iterdir())
        self.assertEqual(kexts, ['A.kext', 'K1.kext', 'K2.kext', 'K3.kext'])  # Old.kext is in no slot
        self.assertEqual(self.slots(), ['OC-fallback-1', 'OC-fallback-2'])
        self.assertFalse((self.slot(1) / 'Kexts/Disabled.kext').exists())
        self.assertEqual(digest_tree(self.slot(2)), slot2_before)
        self.assertEqual(sorted(p.name for p in (self.esp / 'EFI/OC').glob('config.plist.*')), [])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        self.assertEqual(out.getvalue().count(' verified '), 2)

    def test_setup_writes_the_rescue_directory_once(self):
        build = self.tmp / 'build'
        for name, data in {'Tools/OpenShell.efi': b'shell', 'Tools/OpenControl.efi': b'control',
                           'Drivers/OpenRuntime.efi': b'runtime'}.items():
            (build / name).parent.mkdir(parents=True, exist_ok=True)
            (build / name).write_bytes(data)
        self.s.OC_BUILD = build
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks(setup=True, dry_run=True)
        self.assertIn('would write OpenControl.efi, OpenShell.efi, entries.nsh', out.getvalue())
        self.assertFalse((self.esp / 'EFI/BigSurf').exists())
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.fallbacks(setup=True)
        self.assertEqual(digest_tree(self.esp / 'EFI/BigSurf'),
                         {n: hashlib.sha256(d).hexdigest()
                          for n, d in {**self.s.rescue_files(), **self.s.role_files('external')}.items()})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks(setup=True)
        self.assertIn('up to date', out.getvalue())
        # An install keeps it in place; a different OpenRuntime build is refused.
        (self.esp / 'EFI/BigSurf/entries.nsh').unlink()
        self.install(self.kit('a', ['A.kext']))
        self.assertTrue((self.esp / 'EFI/BigSurf/entries.nsh').exists())
        (build / 'Drivers/OpenRuntime.efi').write_bytes(b'other runtime')
        with self.assertRaises(SystemExit), contextlib.redirect_stdout(io.StringIO()):
            self.s.fallbacks(setup=True)

    def test_picker_entries_are_added_once_and_other_tools_kept(self):
        shell = {'Name': 'UEFI Shell', 'Path': 'OpenShell.efi', 'Arguments': '', 'Enabled': True}
        stale = dict(shell, Name='BigSurf: restore fallback 1', Arguments='old')
        raw = config(['A.kext'], 'tools')
        raw['Misc']['Tools'] = [shell, stale, dict(shell, Name='BigSurf: gone'), dict(shell, Name='Shutdown')]
        data = self.s.with_picker_entries(plistlib.dumps(raw))
        tools = plistlib.loads(data)['Misc']['Tools']
        self.assertEqual(tools, [shell, dict(shell, Name='Shutdown')] + self.s.picker_tools())
        self.assertEqual(self.s.with_picker_entries(data), data)  # unchanged bytes: nothing is rewritten
        names = [t['Name'] for t in tools[2:]]
        self.assertEqual(names, [f'BigSurf: restore fallback {n} (external)' for n in range(1, 3)]
                         + ['BigSurf: undo last restore (external)', 'BigSurf: list fallbacks (external)'])
        # Each entry passes the role whose marker the role files carry.
        self.assertTrue(all(t['Arguments'].endswith(' external') for t in tools[2:]))
        self.assertIn('role-external', self.s.role_files('external'))
        scripts = {t['Arguments'].split()[3].split('\\')[-1] for t in tools[2:]}
        self.assertTrue(scripts <= set(self.s.SCRIPTS))
        self.assertTrue(all(t['Arguments'].startswith('-nostartup -nostartup ') and not t['Auxiliary'] for t in tools[2:]))
        # A real OpenCore config with the entries passes the pinned build's ocvalidate.
        sample = ROOT / 'build/oc/Docs/Sample.plist'
        self.s.OCVALIDATE = ROOT / 'build/oc/Utilities/ocvalidate/ocvalidate'
        if not (sample.exists() and self.s.OCVALIDATE.exists()):
            self.skipTest('build/oc has no Sample.plist or ocvalidate')
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.ocvalidate(self.s.with_picker_entries(sample.read_bytes()))

    def test_setup_adds_the_entries_scripts_and_labels_to_esp_and_slots(self):
        build = self.tmp / 'build'
        for name, data in {'Tools/OpenShell.efi': b'shell', 'Tools/OpenControl.efi': b'control',
                           'Drivers/OpenRuntime.efi': b'runtime'}.items():
            (build / name).parent.mkdir(parents=True, exist_ok=True)
            (build / name).write_bytes(data)
        self.s.OC_BUILD = build
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.rotate_only()  # slot 1 is EFI/OC as it was before the picker entries existed
        (self.slot(1) / 'label.txt').unlink()
        before = digest_tree(self.esp)
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks(setup=True, dry_run=True)
        self.assertIn('would add the picker entries', out.getvalue())
        self.assertIn('would update the label and picker entries of 1', out.getvalue())
        self.assertEqual(digest_tree(self.esp), before)
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.fallbacks(setup=True)
        for name, data in self.s.SCRIPTS.items():
            self.assertEqual((self.esp / 'EFI/BigSurf' / name).read_bytes(), data)
        wanted = self.s.with_picker_entries(self.configs['kit0'])
        self.assertEqual((self.esp / 'EFI/OC/config.plist').read_bytes(), wanted)
        backups = [p.name for p in (self.esp / 'EFI/OC').glob('config.plist.before-picker-entries-*')]
        self.assertEqual(len(backups), 1)
        self.assertEqual((self.esp / 'EFI/OC' / backups[0]).read_bytes(), self.configs['kit0'])
        self.assertEqual((self.slot(1) / 'config.plist').read_bytes(), self.s.with_boot_args(wanted, '-v', True))
        self.assertEqual((self.slot(1) / 'label.txt').read_bytes(),
                         ('  ' + self.slot_meta(1)['label'] + '\r\n').encode())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        self.assertIn(' verified ', out.getvalue())
        self.assertIn('picker entries in EFI/OC/config.plist: yes', out.getvalue())
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks(setup=True)
            self.s.rotate_only()  # EFI/OC and slot 1 still are one tree
        self.assertIn('has the picker entries', out.getvalue())
        self.assertIn('labels and picker entries are up to date', out.getvalue())
        self.assertIn('already is fallback 1', out.getvalue())
        self.assertEqual(self.slots(), ['OC-fallback-1'])
        # The next install's slot 1 is born with the entries and a label.
        self.install(self.kit('a', ['A.kext']))
        self.install(self.kit('b', ['A.kext']))
        live_a = self.s.with_boot_args(self.s.with_picker_entries(self.configs['a']), '-v', False)
        self.assertEqual((self.slot(1) / 'config.plist').read_bytes(), self.s.with_boot_args(live_a, '-v', True))
        self.assertIn(b' a\r\n', (self.slot(1) / 'label.txt').read_bytes())

    def test_a_kit_opencore_replaces_efi_oc_after_the_old_one_became_fallback_one(self):
        fixed = b'opencore fixed'
        self.s.OPENCORE_BUILDS = {hashlib.sha256(fixed).hexdigest(): 'test build'}
        kit = self.kit('oc', ['A.kext'])
        (kit / 'OpenCore.efi').write_bytes(fixed)
        self.install(kit)
        self.assertEqual((self.esp / 'EFI/OC/OpenCore.efi').read_bytes(), fixed)
        self.assertEqual((self.slot(1) / 'OpenCore.efi').read_bytes(), b'opencore')
        self.assertFalse((self.esp / 'EFI/OC/OpenCore.efi.incoming').exists())
        record = sorted(self.s.DEPLOYS.iterdir())[-1]
        self.assertIn('OpenCore.efi: test build', (record / 'install.log').read_text())
        # The same build again is left alone.
        again = self.kit('oc2', ['A.kext'])
        (again / 'OpenCore.efi').write_bytes(fixed)
        self.install(again)
        self.assertIn('OpenCore.efi: unchanged', (sorted(self.s.DEPLOYS.iterdir())[-1] / 'install.log').read_text())

    def test_a_kit_opencore_not_in_the_list_is_refused_before_anything_is_written(self):
        self.s.OPENCORE_BUILDS = {}
        kit = self.kit('oc', ['A.kext'])
        (kit / 'OpenCore.efi').write_bytes(b'unknown build')
        before = digest_tree(self.esp)
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            self.s.install(kit)
        self.assertEqual(digest_tree(self.esp), before)

    def test_install_sets_expose_bit_zero_and_keeps_the_other_bits(self):
        for before, after in ((6, 7), (2, 3), (7, 7), (None, 1)):
            raw = config(['A.kext'], 'x')
            if before is not None:
                raw['Misc']['Security'] = {'ExposeSensitiveData': before, 'Vault': 'Optional'}
            data = self.s.with_picker_entries(plistlib.dumps(raw))
            security = plistlib.loads(data)['Misc']['Security']
            self.assertEqual(security['ExposeSensitiveData'], after, before)
            if before is not None:
                self.assertEqual(security['Vault'], 'Optional')
            self.assertEqual(self.s.with_picker_entries(data), data)
        kit = self.kit('a', ['A.kext'])
        raw = plistlib.loads(self.configs['a'])
        raw['Misc']['Security'] = {'ExposeSensitiveData': 6}
        (kit / 'config.plist').write_bytes(plistlib.dumps(raw))
        self.install(kit)
        installed = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())
        self.assertEqual(installed['Misc']['Security']['ExposeSensitiveData'], 7)
        # The slot made from the previous EFI/OC gets the bit too.
        slot = plistlib.loads((self.slot(1) / 'config.plist').read_bytes())
        self.assertEqual(slot['Misc']['Security']['ExposeSensitiveData'], 1)

    def test_the_first_install_tags_todays_esp_external_and_nothing_else_changes_role(self):
        self.install(self.kit('a', ['A.kext']))
        tag = self.esp / 'EFI/BigSurf'
        self.assertEqual(sorted(p.name for p in tag.iterdir()), ['role', 'role-external'])
        self.assertEqual((tag / 'role').read_bytes(), b'external\r\n')
        names = [t['Name'] for t in plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())['Misc']['Tools']]
        self.assertIn('BigSurf: restore fallback 1 (external)', names)
        # The helper was asked for the booted ESP, as before: no --guid.
        mounts = [c for c in self.commands if ' mount-' in c]
        self.assertEqual([c.split()[-1] for c in mounts], ['mount-ro', 'mount-rw'])
        self.install(self.kit('b', ['A.kext']))
        self.assertEqual(sorted(p.name for p in tag.iterdir()), ['role', 'role-external'])

    def test_an_internal_esp_gets_internal_entries(self):
        tag = self.esp / 'EFI/BigSurf'
        tag.mkdir(parents=True)
        for name, data in self.s.role_files('internal').items():
            (tag / name).write_bytes(data)
        self.install(self.kit('a', ['A.kext']))
        tools = plistlib.loads((self.esp / 'EFI/OC/config.plist').read_bytes())['Misc']['Tools']
        self.assertTrue(all(t['Name'].endswith(' (internal)') and t['Arguments'].endswith(' internal') for t in tools))

    def test_install_by_role_refuses_an_esp_with_another_or_no_role(self):
        before = digest_tree(self.esp)
        access = {'host': 'h', 'user': 'u', 'internal_disk': {}}
        with mock.patch.object(self.s, 'access', return_value=access):
            for role, tagged in (('int', None), ('int', 'external'), ('ext', 'internal')):
                tag = self.esp / 'EFI/BigSurf'
                subprocess.run(['rm', '-rf', str(tag)])
                if tagged:
                    tag.mkdir(parents=True)
                    for name, data in self.s.role_files(tagged).items():
                        (tag / name).write_bytes(data)
                with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()):
                    self.s.install(self.kit(f'k-{role}-{tagged}', ['A.kext']), esp_role_wanted=role)
                self.assertIn('esp seed' if tagged is None else f'has the role {tagged}', str(caught.exception))
                self.assertFalse(any(p.name.startswith('OC-fallback') for p in (self.esp / 'EFI').iterdir()))
            subprocess.run(['rm', '-rf', str(self.esp / 'EFI/BigSurf')])
            self.assertEqual(digest_tree(self.esp), before)
            # A recorded GUID is passed to the helper, and the role file must still agree.
            access['internal_disk']['esp'] = 'D15C0006-0000-4000-8000-000000000006'
            with self.assertRaises(SystemExit), contextlib.redirect_stdout(io.StringIO()):
                self.s.install(self.kit('k-guid', ['A.kext']), esp_role_wanted='int')
            # The role is refused on the read-only mount, before any read-write mount.
            self.assertTrue(any(c.endswith('mount-ro --guid D15C0006-0000-4000-8000-000000000006') for c in self.commands))
            self.assertFalse(any(' mount-rw' in c for c in self.commands))
            access['internal_disk']['esp'] = 'disk0s5'
            with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()):
                self.s.install(self.kit('k-bad', ['A.kext']), esp_role_wanted='int')
            self.assertIn('not a partition GUID', str(caught.exception))
            # The old flat "esp" entry is refused rather than silently ignored.
            access['esp'] = {'internal': 'D15C0006-0000-4000-8000-000000000006'}
            with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()):
                self.s.install(self.kit('k-old', ['A.kext']), esp_role_wanted='int')
            self.assertIn('replaced by internal_disk.esp', str(caught.exception))

    def test_an_esp_keeps_its_role(self):
        tag = self.esp / 'EFI/BigSurf'
        tag.mkdir(parents=True)
        (tag / 'role').write_bytes(b'external\r\n')
        (tag / 'role-internal').write_bytes(b'internal\r\n')
        with self.assertRaises(SystemExit), contextlib.redirect_stdout(io.StringIO()):
            self.s.install(self.kit('a', ['A.kext']))
        (tag / 'role').write_bytes(b'recovery\r\n')
        with self.assertRaises(SystemExit) as caught, contextlib.redirect_stdout(io.StringIO()):
            self.s.install(self.kit('b', ['A.kext']))
        self.assertIn('unknown role', str(caught.exception))
        self.assertEqual((self.esp / 'EFI/OC/config.plist').read_bytes(), self.configs['kit0'])


    def test_prune_keeps_the_replaced_configs_and_their_kexts(self):
        oc = self.esp / 'EFI/OC'
        (oc / 'config.plist.replaced-1').write_bytes(plistlib.dumps(config(['Old.kext'], 'replaced')))
        self.s.BASELINE = self.kit('base', ['A.kext'])
        with contextlib.redirect_stdout(io.StringIO()):
            self.s.prune([], backups=0)
        self.assertEqual(sorted(p.name for p in (oc / 'Kexts').iterdir()), ['A.kext', 'Old.kext'])
        self.assertEqual(sorted(p.name for p in oc.glob('config.plist.*')), ['config.plist.replaced-1'])


class OpenCoreFixTests(FallbackTests):
    """#676: no stock OpenCore.efi with a fixed counterpart reaches a fallback again."""
    STOCK, FIXED = b'opencore', b'opencore fixed'

    def setUp(self):
        super().setUp()
        h = lambda b: hashlib.sha256(b).hexdigest()
        self.stock, self.fixed = h(self.STOCK), h(self.FIXED)
        self.s.OPENCORE_BUILDS = {self.stock: 'stock build', self.fixed: 'fixed build'}
        self.fixes = {self.stock: (self.fixed, lambda data: self.FIXED if data == self.STOCK else b'wrong')}
        self.s.OPENCORE_FIXES = {}

    # FallbackTests' own tests run once, in FallbackTests.
    for name in [n for n in dir(FallbackTests) if n.startswith('test_')]:
        locals()[name] = None
    del name

    def stock_slots(self, count=2):
        """COUNT fallbacks holding the stock build, made before the fix existed."""
        for i in range(count):
            self.install(self.kit(f'k{i}', ['A.kext']))
        self.s.OPENCORE_FIXES = self.fixes

    def verified(self, n):
        sums = dict(line.split(None, 1)[::-1] for line in (self.slot(n) / 'SHA256SUMS').read_text().splitlines())
        files = {k: v for k, v in digest_tree(self.slot(n)).items()
                 if k not in ('SHA256SUMS', 'fallback.json', 'label.txt')}
        tree = hashlib.sha256((self.slot(n) / 'SHA256SUMS').read_bytes()).hexdigest()
        return files == sums and self.slot_meta(n)['tree_sha256'] == tree

    def fix(self, dry_run=False):
        with contextlib.redirect_stdout(io.StringIO()):
            return self.s.fix_fallback_opencore(dry_run)

    def without_opencore(self, n):
        return {k: v for k, v in digest_tree(self.slot(n)).items()
                if k not in ('OpenCore.efi', 'SHA256SUMS', 'fallback.json')}

    def test_fix_replaces_only_opencore_in_every_stock_slot_and_reruns_as_a_no_op(self):
        self.stock_slots()
        others = {n: self.without_opencore(n) for n in (1, 2)}
        oc = digest_tree(self.esp / 'EFI/OC')
        before = digest_tree(self.esp)
        lines = self.fix(dry_run=True)
        self.assertEqual(digest_tree(self.esp), before)
        self.assertEqual(sum('would replace' in line for line in lines), 2)
        lines = self.fix()
        self.assertEqual(sum(f'replaced OpenCore.efi {self.stock} -> {self.fixed}' in line for line in lines), 2)
        for n in (1, 2):
            self.assertEqual((self.slot(n) / 'OpenCore.efi').read_bytes(), self.FIXED)
            self.assertEqual(self.without_opencore(n), others[n])
            self.assertTrue(self.verified(n))
            self.assertFalse(any(k.endswith('.incoming') for k in digest_tree(self.slot(n))))
            self.assertEqual(self.slot_meta(n)['opencore_fixed']['from'], self.stock)
        self.assertEqual(digest_tree(self.esp / 'EFI/OC'), oc)   # EFI/OC is install's, not this tool's
        after = digest_tree(self.esp)
        lines = self.fix()
        self.assertEqual(digest_tree(self.esp), after)
        self.assertTrue(all('already fixed build' in line for line in lines))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.s.fallbacks()
        self.assertEqual(out.getvalue().count('fixed build (patched'), 2)
        self.assertIn('EFI/OC: OpenCore.efi stock build (stock', out.getvalue())

    def test_an_unknown_build_is_refused_and_the_other_slots_are_fixed(self):
        self.stock_slots(2)
        odd = b'some other opencore'
        sums = (self.slot(2) / 'SHA256SUMS').read_text().replace(self.stock, hashlib.sha256(odd).hexdigest())
        (self.slot(2) / 'SHA256SUMS').write_text(sums)
        (self.slot(2) / 'OpenCore.efi').write_bytes(odd)
        meta = self.slot_meta(2)
        meta['tree_sha256'] = hashlib.sha256(sums.encode()).hexdigest()
        (self.slot(2) / 'fallback.json').write_text(json.dumps(meta))
        kept = digest_tree(self.slot(2))
        with self.assertRaises(SystemExit) as raised:
            self.fix()
        self.assertIn('fallback 2: OpenCore.efi', str(raised.exception))
        self.assertEqual(digest_tree(self.slot(2)), kept)
        self.assertEqual((self.slot(1) / 'OpenCore.efi').read_bytes(), self.FIXED)

    def test_a_slot_that_does_not_verify_is_left_alone(self):
        self.stock_slots(1)
        (self.slot(1) / 'Drivers/OpenRuntime.efi').write_bytes(b'changed')
        kept = digest_tree(self.slot(1))
        with self.assertRaises(SystemExit) as raised:
            self.fix()
        self.assertIn('does not verify', str(raised.exception))
        self.assertEqual(digest_tree(self.slot(1)), kept)

    def test_a_write_that_does_not_read_back_leaves_the_stock_build_in_place(self):
        self.stock_slots(1)
        kept = digest_tree(self.slot(1))

        def short_write(command):
            incoming = self.slot(1) / 'OpenCore.efi.incoming'
            if 'tar -xf -' in command and incoming.exists():
                incoming.write_bytes(b'opencore fi')
        self.fault = short_write
        with self.assertRaises(SystemExit) as raised:
            self.fix()
        self.assertIn('did not read back', str(raised.exception))
        self.assertEqual(digest_tree(self.slot(1)), kept)
        self.fault = None
        self.fix()
        self.assertEqual((self.slot(1) / 'OpenCore.efi').read_bytes(), self.FIXED)
        self.assertTrue(self.verified(1))

    def test_a_run_interrupted_after_the_rename_finishes_the_sums(self):
        self.stock_slots(1)
        (self.slot(1) / 'OpenCore.efi').write_bytes(self.FIXED)
        (self.slot(1) / 'SHA256SUMS.incoming').write_bytes(b'partial')
        self.assertFalse(self.verified(1))
        lines = self.fix()
        self.assertIn(f'replaced OpenCore.efi {self.stock} -> {self.fixed}', lines[0])
        self.assertTrue(self.verified(1))
        self.assertFalse((self.slot(1) / 'SHA256SUMS.incoming').exists())

    def test_rotation_stores_the_fixed_build_and_keeps_efi_oc(self):
        self.s.OPENCORE_FIXES = self.fixes
        self.install(self.kit('a', ['A.kext']))
        self.assertEqual((self.slot(1) / 'OpenCore.efi').read_bytes(), self.FIXED)
        self.assertEqual((self.esp / 'EFI/OC/OpenCore.efi').read_bytes(), self.STOCK)
        self.assertTrue(self.verified(1))
        self.assertEqual(self.slot_meta(1)['opencore_fixed'], {'from': self.stock, 'to': self.fixed})

    def test_a_kit_with_the_stock_build_is_refused(self):
        self.s.OPENCORE_FIXES = self.fixes
        kit = self.kit('oc', ['A.kext'])
        (kit / 'OpenCore.efi').write_bytes(self.STOCK)
        before = digest_tree(self.esp)
        with self.assertRaises(SystemExit) as raised:
            self.s.install(kit)
        self.assertIn('stock', str(raised.exception))
        self.assertEqual(digest_tree(self.esp), before)


class SeedTests(unittest.TestCase):
    GUID = 'D15C0006-0000-4000-8000-000000000006'  # BSESP, disk0s5, the last partition (#656)
    EMPTY = 'part=disk0s5 name=BSESP booted=disk1s1 source=boot-path role=none holds='

    def seed(self, reply, guid=GUID, code=0, stderr=b'', facts=None):
        s = load_surface()
        calls = []

        def remote(command, data=None, timeout=300):
            calls.append(command)
            return subprocess.CompletedProcess(command, code, reply.encode() + b'\n', stderr)
        facts = {'internal_disk': {'esp': self.GUID}} if facts is None else facts
        with mock.patch.object(s, 'ssh_run', remote), mock.patch.object(s, 'access', return_value=facts), \
                contextlib.redirect_stdout(io.StringIO()):
            try:
                return s.esp_seed(guid), calls
            except SystemExit as error:
                return str(error), calls

    def test_refusals(self):
        cases = {
            'needs --esp with the partition GUID': (self.EMPTY, 'disk0s5'),
            'boot-path is absent': (self.EMPTY.replace('source=boot-path', 'source=root-disk'), self.GUID),
            'is the ESP OpenCore booted from': (self.EMPTY.replace('booted=disk1s1', 'booted=disk0s5'), self.GUID),
            "has the GPT name 'EFI system partition', not BSESP":
                (self.EMPTY.replace('name=BSESP', 'name=EFI_system_partition'), self.GUID),
            'holds EFI/Microsoft': (self.EMPTY + 'ms', self.GUID),
            'is not empty': (self.EMPTY + 'oc,bs', self.GUID),
            'role external': (self.EMPTY.replace('role=none', 'role=external') + 'oc,bs', self.GUID),
            'writes only internal_disk.esp D15C0006': (self.EMPTY, 'D15C0002-0000-4000-8000-000000000002'),
        }
        for message, (reply, guid) in cases.items():
            result, calls = self.seed(reply, guid)
            self.assertIsInstance(result, str, message)
            self.assertIn(message, result)
            self.assertTrue(all(' inspect ' in c for c in calls), calls)
            self.assertFalse(any('mount-' in c for c in calls), calls)
        for facts in ({}, {'internal_disk': {}}, {'external_disk': {'esp': self.GUID}}):
            result, calls = self.seed(self.EMPTY, facts=facts)
            self.assertIn('records no internal_disk.esp', result)
            self.assertEqual(calls, [])
        result, calls = self.seed(self.EMPTY, facts={'internal_disk': {'esp': 'disk0s5'}})
        self.assertIn('is not a partition GUID', result)
        self.assertEqual(calls, [])
        result, _ = self.seed('', code=1, stderr=b'bigsurf-esp: disk0s1 is on an internal disk, is not named BSESP')
        self.assertIn('helper refused the partition: bigsurf-esp: disk0s1 is on an internal disk', result)


class SeedCopyTests(unittest.TestCase):
    """#660 M6 esp seed against three fake ESPs: the booted external one, BSESP and the Windows ESP. The helper's
    mount verbs repoint MOUNT (a symlink) at the directory of the partition they name; everything else runs
    locally as the remote command would."""
    GUID = SeedTests.GUID
    WIN = 'D15C0002-0000-4000-8000-000000000002'
    EXT = 'D15C0007-0000-4000-8000-000000000007'
    EMPTY = SeedTests.EMPTY

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='surface-seed-'))
        self.addCleanup(subprocess.run, ['rm', '-rf', str(self.tmp)])
        self.s = load_surface()
        self.s.ROOT = self.tmp
        self.s.MOUNT = str(self.tmp / 'mnt')
        self.s.LEASE = str(self.tmp / 'lease.json')
        self.s.OCVALIDATE = self.tmp / 'no-ocvalidate'
        (self.tmp / 'lease.json').write_text(json.dumps({'holder': 'lane-t', 'since': 'now'}))
        self.dirs = {self.EXT: self.tmp / 'ext', self.GUID: self.tmp / 'int', self.WIN: self.tmp / 'win'}
        for d in self.dirs.values():
            d.mkdir()
        self.reply = self.EMPTY
        self.commands, self.mounts, self.fault = [], [], None
        self.make_external()
        (self.dirs[self.WIN] / 'EFI/Microsoft/Boot').mkdir(parents=True)
        (self.dirs[self.WIN] / 'EFI/Microsoft/Boot/bootmgfw.efi').write_bytes(b'windows')
        for p in [mock.patch.object(self.s, 'ssh_run', self.run_remote), mock.patch.object(self.s, 'stamp', lambda: 'T'),
                  mock.patch.object(self.s, 'SurfaceHibernate', QuietHibernate),
                  mock.patch.object(self.s, 'access', return_value={'internal_disk': {'esp': self.GUID}})]:
            p.start()
            self.addCleanup(p.stop)

    def make_external(self):
        esp = self.dirs[self.EXT]
        files = {'EFI/BOOT/BOOTx64.efi': b'boot', 'EFI/OC/OpenCore.efi': b'opencore', 'EFI/OC/Drivers/OpenRuntime.efi': b'rt',
                 'EFI/OC/config.plist.before-kit1-1': b'old', 'EFI/OC/config.plist.replaced-1': b'replaced',
                 'EFI/OC/._OpenCore.efi': b'junk', 'EFI/BigSurf/use.nsh': b'use', 'EFI/BigSurf/entries.nsh': b'entries',
                 'EFI/BigSurf/OpenShell.efi': b'shell', 'EFI/BigSurf/role': b'external\r\n',
                 'EFI/BigSurf/role-external': b'external\r\n'}
        for name, data in files.items():
            (esp / name).parent.mkdir(parents=True, exist_ok=True)
            (esp / name).write_bytes(data)
        write_kext(esp / 'EFI/OC/Kexts', 'A.kext', '11111111-1111-1111-1111-111111111111')
        (esp / 'EFI/OC/config.plist').write_bytes(self.s.with_picker_entries(plistlib.dumps(config(['A.kext'], 'oc'))))
        for n in range(1, 3):
            slot = esp / f'EFI/OC-fallback-{n}'
            write_kext(slot / 'Kexts', 'A.kext', '11111111-1111-1111-1111-111111111111')
            (slot / 'OpenCore.efi').write_bytes(b'opencore')
            (slot / 'config.plist').write_bytes(self.s.with_picker_entries(plistlib.dumps(config(['A.kext'], f'slot{n}'))))
            sums = ''.join(f'{h}  {k}\n' for k, h in digest_tree(slot).items())
            (slot / 'SHA256SUMS').write_text(sums)
            (slot / 'fallback.json').write_text(json.dumps({'label': f'kit{n}', 'tree_sha256': hashlib.sha256(sums.encode()).hexdigest()}))
            (slot / 'label.txt').write_bytes(b'  kit\r\n')

    def run_remote(self, command, data=None, timeout=300):
        self.commands.append(command)
        helper = f'sudo -n {self.s.HELPER} '
        mnt = Path(self.s.MOUNT)
        if command.startswith(helper):
            words = command[len(helper):].split()
            if words[0] == 'inspect':
                return subprocess.CompletedProcess(command, 0, self.reply.encode() + b'\n', b'')
            if words[0] == 'unmount':
                if mnt.is_symlink():
                    mnt.unlink()
                return subprocess.CompletedProcess(command, 0, b'', b'')
            guid = words[2] if len(words) > 2 else self.EXT
            if mnt.is_symlink():
                mnt.unlink()
            mnt.symlink_to(self.dirs[guid])
            self.mounts.append((words[0], self.dirs[guid].name))
            return subprocess.CompletedProcess(command, 0, b'', b'')
        if command.startswith('/usr/sbin/diskutil info -plist'):
            target = mnt.resolve()
            guid = next(g for g, d in self.dirs.items() if d.resolve() == target)
            return subprocess.CompletedProcess(command, 0, guid.encode() + b'\n', b'')
        if self.fault and self.fault[0] == 'before' and self.fault[1] in command:
            self.fault[2]()
        result = subprocess.run(['sh', '-c', command], input=data, capture_output=True, timeout=timeout)
        if self.fault and self.fault[0] == 'after' and self.fault[1] in command:
            self.fault[2]()
        return result

    def seed(self, **kw):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            try:
                self.s.esp_seed(self.GUID, holder='lane-t', **kw)
                return None
            except SystemExit as error:
                return str(error)

    def test_a_stock_opencore_with_a_fixed_build_is_not_seeded(self):
        self.s.OPENCORE_FIXES = {hashlib.sha256(b'opencore').hexdigest(): ('f' * 64, None)}
        self.assertIn('stock build with a fixed counterpart', self.seed())
        self.assertEqual(list(self.dirs[self.GUID].iterdir()), [])

    def test_seed_copies_every_file_by_hash_with_internal_entries_and_role(self):
        before = digest_tree(self.dirs[self.EXT])
        self.assertIsNone(self.seed())
        esp = self.dirs[self.GUID] / 'EFI'
        self.assertEqual(sorted(p.name for p in esp.iterdir()),
                         ['BigSurf', 'OC', 'OC-fallback-1', 'OC-fallback-2'])
        self.assertEqual(digest_tree(self.dirs[self.EXT]), before)       # the source is only read
        oc = digest_tree(esp / 'OC')
        self.assertNotIn('config.plist.before-kit1-1', oc)
        self.assertNotIn('._OpenCore.efi', oc)
        self.assertIn('config.plist.replaced-1', oc)
        for d in ['OC'] + [f'OC-fallback-{n}' for n in range(1, 3)]:
            tools = plistlib.loads((esp / d / 'config.plist').read_bytes())['Misc']['Tools']
            self.assertTrue(tools and all(t['Name'].endswith('(internal)') for t in tools), d)
        for n in range(1, 3):
            slot = esp / f'OC-fallback-{n}'
            sums = dict(reversed(line.split(None, 1)) for line in (slot / 'SHA256SUMS').read_text().splitlines())
            files = {k: v for k, v in digest_tree(slot).items() if k not in ('SHA256SUMS', 'fallback.json', 'label.txt')}
            self.assertEqual(sums, files)
            self.assertEqual(json.loads((slot / 'fallback.json').read_text())['tree_sha256'],
                             hashlib.sha256((slot / 'SHA256SUMS').read_bytes()).hexdigest())
        self.assertEqual((esp / 'BigSurf/role').read_bytes(), b'internal\r\n')
        self.assertTrue((esp / 'BigSurf/role-internal').exists())
        self.assertFalse((esp / 'BigSurf/role-external').exists())
        self.assertTrue((esp / 'BigSurf/seed.json').exists())
        self.assertFalse(any(p.name.endswith(('.seed-new', '.seed-old')) for p in esp.iterdir()))
        self.assertEqual([m for m in self.mounts if m[0] == 'mount-rw'], [('mount-rw', 'int')])

    def test_rerun_is_idempotent(self):
        self.assertIsNone(self.seed())
        after = digest_tree(self.dirs[self.GUID])
        self.reply = self.EMPTY.replace('role=none', 'role=internal') + 'oc,bs'
        self.mounts.clear()
        self.assertIsNone(self.seed())
        self.assertEqual(digest_tree(self.dirs[self.GUID]), after)
        self.assertNotIn('mount-rw', [m[0] for m in self.mounts])

    def test_an_interrupted_seed_finishes_only_what_is_missing(self):
        self.assertIsNone(self.seed())
        subprocess.run(['rm', '-rf', str(self.dirs[self.GUID] / 'EFI/OC'), str(self.dirs[self.GUID] / 'EFI/BigSurf/seed.json')])
        self.reply = self.EMPTY.replace('role=none', 'role=internal') + 'bs'
        self.commands.clear()
        self.assertIsNone(self.seed())
        writes = [c for c in self.commands if '.seed-new' in c and 'tar -xf' in c]
        self.assertEqual(len(writes), 1, writes)
        self.assertIn('OC.seed-new', writes[0])

    def test_an_internal_esp_changed_since_the_seed_is_refused(self):
        self.assertIsNone(self.seed())
        (self.dirs[self.GUID] / 'EFI/OC/config.plist').write_bytes(b'installed later')
        self.reply = self.EMPTY.replace('role=none', 'role=internal') + 'oc,bs'
        self.mounts.clear()
        self.assertIn('changed since it was seeded', self.seed())
        self.assertNotIn('mount-rw', [m[0] for m in self.mounts])

    def test_a_copy_that_does_not_match_the_source_hashes_aborts_before_writing(self):
        def corrupt():
            with open(self.dirs[self.EXT] / 'EFI/OC/OpenCore.efi', 'ab') as f:
                f.write(b'x')
        self.fault = ('before', 'tar -cf -', corrupt)
        self.assertIn('does not match the ESP', self.seed())
        self.assertNotIn('mount-rw', [m[0] for m in self.mounts])
        self.assertEqual(list((self.dirs[self.GUID]).iterdir()), [])

    def test_a_write_that_does_not_verify_aborts_and_leaves_no_directory_in_place(self):
        def corrupt():
            for f in (self.dirs[self.GUID] / 'EFI').glob('*.seed-new/OpenCore.efi'):
                f.write_bytes(b'bad')
        self.fault = ('after', '.seed-new && tar -xf', corrupt)
        self.assertIn('did not verify after copying', self.seed())
        self.assertEqual([p.name for p in (self.dirs[self.GUID] / 'EFI').iterdir()], ['OC-fallback-2.seed-new'])

    def test_the_windows_esp_is_never_opened_read_write(self):
        self.reply = self.EMPTY + 'ms'
        self.assertIn('holds EFI/Microsoft', self.seed())
        self.assertEqual(self.mounts, [])
        # the helper resolved BSESP's GUID to the Windows ESP: caught on the read-only mount, before any write
        self.reply = self.EMPTY
        self.dirs[self.GUID], before = self.dirs[self.WIN], digest_tree(self.dirs[self.WIN])
        result = self.seed()
        self.assertRegex(result, 'holds EFI/Microsoft; seed never writes')
        self.assertNotIn('mount-rw', [m[0] for m in self.mounts])
        self.assertEqual(digest_tree(self.dirs[self.WIN]), before)

    def test_dry_run_and_no_lease_write_nothing(self):
        self.assertIsNone(self.seed(dry_run=True))
        self.assertNotIn('mount-rw', [m[0] for m in self.mounts])
        (self.tmp / 'lease.json').write_text(json.dumps({'holder': 'other', 'since': 'now'}))
        self.assertIn('lease is held by other', self.seed())
        self.assertEqual(list(self.dirs[self.GUID].iterdir()), [])


if __name__ == '__main__':
    unittest.main()
