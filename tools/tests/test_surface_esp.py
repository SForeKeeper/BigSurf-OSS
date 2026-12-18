#!/usr/bin/env python3
"""#651 M1: which ESP the root helper (tools/surface-esp-helper.sh) mounts, its refusal to
mount the Windows ESP read-write, and the Boot0080 check in tools/surface.py.

The helper script runs under sh with only its PATH, MOUNT and PROBE lines changed; diskutil,
nvram, mount and mount_msdos are doubles that answer from the Surface's captured `diskutil
list -plist`, `diskutil info -plist disk1s1` and `nvram Boot0080` (fixtures/surface-esp) and
keep the mounts in a file. The two-ESP and internal-boot layouts are built from the capture.
Nothing contacts the Surface."""
import contextlib
import importlib.util
import io
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import tempfile
import unittest
import uuid
from unittest import mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIX = HERE / 'fixtures/surface-esp'
EXT_ESP = 'D15C0007-0000-4000-8000-000000000007'
WIN_ESP = 'D15C0002-0000-4000-8000-000000000002'
# The internal disk layout (#656): s4 MACOS directly
# after Windows C:, s5 BSESP the last partition.
INT_ESP = 'D15C0006-0000-4000-8000-000000000006'  # BSESP, disk0s5
MACOS = 'D15C0005-0000-4000-8000-000000000005'  # disk0s4, the internal macOS's APFS store after M4
EFI = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B'
EXT_PATH = f'PciRoot(0x0)/Pci(0xD,0x0)/USB(0x1,0x0)/HD(1,GPT,{EXT_ESP},0x28,0x64000)/\\EFI\\OC\\OpenCore.efi'
NVME = 'PciRoot(0x0)/Pci(0x1C,0x0)/Pci(0x0,0x0)/NVMe(0x1,00-11-22-33-44-55-66-77)'
INT_PATH = f'{NVME}/HD(5,GPT,{INT_ESP},0x2D00000,0x200000)/\\EFI\\OC\\OpenCore.efi'

DISKUTIL = r'''#!/bin/sh
W=@W@
case "$1" in
list) cat "$W/list.plist" ;;
info)
	case "$3" in
	/) f="$W/info-root.plist" ;;
	disk*) f="$W/info/$3.plist" ;;
	*) f=$(grep -il "<string>$3</string>" "$W"/info/*.plist | head -n 1) ;;
	esac
	if [ -n "$f" ] && [ -f "$f" ]; then cat "$f"; else echo "Could not find disk: $3" >&2; exit 1; fi ;;
unmount)
	grep -v " on $2 " "$W/mounts" > "$W/mounts.new" || true
	mv "$W/mounts.new" "$W/mounts"
	rm -rf "$2"/* ;;
*) exit 9 ;;
esac
'''
NVRAM = r'''#!/bin/sh
W=@W@
case "$1" in
*:boot-path) [ -f "$W/boot-path" ] && { printf '%s\t' "$1"; cat "$W/boot-path"; exit 0; } ;;
esac
echo "nvram: Error getting variable - '$1': (iokit/common) data was not found" >&2
exit 1
'''
MOUNT = '#!/bin/sh\ncat @W@/mounts\n'
IOREG = '#!/bin/sh\ncat @W@/ioreg.txt\n'
MOUNT_MSDOS = r'''#!/bin/sh
W=@W@
echo "$*" >> "$W/mount_msdos.log"
for a; do dev=$mp; mp=$a; done
part=${dev#/dev/}
[ -f "$W/fail-$part" ] && exit 1
[ -d "$W/esp/$part" ] && cp -R "$W/esp/$part/." "$mp/"
echo "$dev on $mp (msdos, local, nodev, nosuid, noowners)" >> "$W/mounts"
'''


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Layout:
    """The Surface's disks as captured: disk0 internal (Windows), disk1 the external boot disk."""

    def __init__(self, tmp):
        self.w = tmp
        listing = plistlib.loads((FIX / 'diskutil-list.plist').read_bytes())
        self.listing = listing
        self.info = {}
        for whole in listing['AllDisksAndPartitions']:
            for p in whole.get('Partitions', []) + whole.get('APFSVolumes', []):
                content = p.get('Content', 'Apple_APFS_Volume')
                self.info[p['DeviceIdentifier']] = {
                    'DeviceIdentifier': p['DeviceIdentifier'], 'Content': content,
                    'DiskUUID': p.get('DiskUUID', ''), 'MountPoint': p.get('MountPoint', ''),
                    'Internal': p['DeviceIdentifier'].startswith('disk0')}
        self.info['disk1s1'] = plistlib.loads((FIX / 'diskutil-info-disk1s1.plist').read_bytes())
        self.files = {'disk1s1': ['EFI/OC/OpenCore.efi', 'EFI/BigSurf/use.nsh', 'EFI/BOOT/BOOTx64.efi'],
                      'disk0s1': ['EFI/Microsoft/Boot/bootmgfw.efi', 'EFI/Boot/bootx64.efi']}
        self.content = {}
        self.root = plistlib.loads((FIX / 'diskutil-info-root.plist').read_bytes())
        # GPT names as ioreg's IOMedia objects carry them.
        self.names = {'disk0s1': 'EFI system partition', 'disk1s1': 'EFI System Partition'}

    def add_partition(self, part, info, name):
        """PART on disk0 after every disk0 partition already listed (the GPT order)."""
        if part not in self.listing['AllDisks']:
            disks = self.listing['AllDisks']
            disks.insert(max(i for i, d in enumerate(disks) if d.startswith('disk0')) + 1, part)
        self.info[part] = {'DeviceIdentifier': part, 'MountPoint': '', 'Internal': True, **info}
        self.names[part] = name

    def add_bsmacos(self):
        """disk0s4 MACOS, the APFS store of the internal macOS after M4, between C: and BSESP."""
        self.add_partition('disk0s4', {'Content': 'Apple_APFS', 'DiskUUID': MACOS}, 'MACOS')

    def boot_internal(self):
        """The M5 layout: the root volume's store on the internal disk (disk0s4)."""
        self.add_bsmacos()
        self.root['APFSPhysicalStores'][0]['APFSPhysicalStore'] = 'disk0s4'

    def add_internal_esp(self, seeded=True):
        """The M3 layout: MACOS then an ESP disk0s5, the last partition; seeded is after M6's copy."""
        self.add_bsmacos()
        self.add_partition('disk0s5', {'Content': 'EFI', 'DiskUUID': INT_ESP}, 'BSESP')
        self.files['disk0s5'] = ['EFI/OC/OpenCore.efi', 'EFI/BigSurf/use.nsh'] if seeded else []

    def write(self, boot_path=None):
        (self.w / 'info').mkdir()
        (self.w / 'list.plist').write_bytes(plistlib.dumps(self.listing))
        (self.w / 'info-root.plist').write_bytes(plistlib.dumps(self.root))
        (self.w / 'ioreg.txt').write_text(''.join(
            f'+-o {name}@{part.rsplit("s", 1)[1]}  <class IOMedia, id 0x1, registered>\n'
            f'    {{\n      "BSD Name" = "{part}"\n    }}\n' for part, name in self.names.items()))
        for name, value in self.info.items():
            (self.w / 'info' / f'{name}.plist').write_bytes(plistlib.dumps(value))
        for part, names in self.files.items():
            for name in names:
                f = self.w / 'esp' / part / name
                f.parent.mkdir(parents=True, exist_ok=True)
                f.write_bytes(self.content.get((part, name), b'x'))
            (self.w / 'esp' / part).mkdir(parents=True, exist_ok=True)
        if boot_path:
            (self.w / 'boot-path').write_text(boot_path + '%00\n')
        (self.w / 'mounts').write_text('/dev/disk2s4s1 on / (apfs, sealed, local, read-only, journaled)\n')
        (self.w / 'mount_msdos.log').write_text('')
        bin_dir = self.w / 'bin'
        bin_dir.mkdir()
        for name, text in {'diskutil': DISKUTIL, 'nvram': NVRAM, 'mount': MOUNT, 'mount_msdos': MOUNT_MSDOS,
                           'ioreg': IOREG}.items():
            (bin_dir / name).write_text(text.replace('@W@', str(self.w)))
            (bin_dir / name).chmod(0o755)
        script = (ROOT / 'tools/surface-esp-helper.sh').read_text()
        for line, value in {'PATH': f'{bin_dir}:/usr/bin:/bin', 'MOUNT': str(self.w / 'mnt'),
                            'PROBE': str(self.w / 'probe')}.items():
            script, n = re.subn(rf'^{line}=.*$', f'{line}={value}', script, count=1, flags=re.M)
            assert n == 1, line
        (self.w / 'helper.sh').write_text(script)
        return self

    def run(self, *args):
        return subprocess.run(['sh', str(self.w / 'helper.sh'), *args], capture_output=True, text=True, timeout=60)

    def mounts(self):
        return (self.w / 'mount_msdos.log').read_text().splitlines()

    def rw_mounts(self):
        return [m for m in self.mounts() if 'rdonly' not in m]

    def mounted_parts(self):
        return [m.split()[-2][len('/dev/'):] for m in self.mounts()]

    def role(self, part, role):
        self.files[part].append('EFI/BigSurf/role')
        self.content[(part, 'EFI/BigSurf/role')] = role.encode() + b'\r\n'


class HelperTests(unittest.TestCase):
    def layout(self):
        tmp = Path(tempfile.mkdtemp(prefix='surface-esp-'))
        self.addCleanup(subprocess.run, ['rm', '-rf', str(tmp)])
        return Layout(tmp)

    def test_today_resolves_the_partition_the_old_rule_took(self):
        world = self.layout().write()
        old_rule = re.sub(r's[0-9]+$', '', world.root['APFSPhysicalStores'][0]['APFSPhysicalStore']) + 's1'
        r = world.run('device')
        self.assertEqual((r.returncode, r.stdout), (0, old_rule + '\n'), r.stderr)
        self.assertEqual(world.run('resolve').stdout, f'disk1s1 {EXT_ESP} root-disk none\n')
        self.assertEqual(world.run('mount-ro').returncode, 0)
        world.run('unmount')
        self.assertEqual(world.run('mount-rw').returncode, 0)
        world.run('unmount')
        # The Windows ESP on the other disk is never opened, not even read-only.
        self.assertNotIn('disk0s1', world.mounted_parts())
        self.assertEqual(set(world.mounted_parts()), {'disk1s1'})

    def test_the_role_file_is_read_by_resolve(self):
        world = self.layout()
        world.role('disk1s1', 'external')
        world.write()
        self.assertEqual(world.run('resolve').stdout, f'disk1s1 {EXT_ESP} root-disk external\n')

    def test_an_esp_on_the_root_disk_without_opencore_is_refused_without_looking_elsewhere(self):
        world = self.layout()
        world.files['disk0s1'].append('EFI/OC/OpenCore.efi')
        world.files['disk1s1'] = []
        world.write()
        for verb in ('device', 'mount-ro', 'mount-rw'):
            r = world.run(verb)
            self.assertEqual(r.returncode, 1, verb)
            self.assertIn('disk1s1, the one EFI partition on the root volume\'s disk disk1, holds no EFI/OC', r.stderr)
        self.assertNotIn('disk0s1', world.mounted_parts())
        self.assertEqual(world.rw_mounts(), [])

    def test_today_mount_rw_mounts_the_external_esp_and_unmounts(self):
        world = self.layout().write()
        r = world.run('mount-rw')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual([m.split()[-2] for m in world.rw_mounts()], ['/dev/disk1s1'])
        self.assertTrue((world.w / 'mnt/EFI/OC/OpenCore.efi').exists())
        self.assertEqual(world.run('unmount').returncode, 0)
        self.assertFalse((world.w / 'mnt').exists())
        self.assertFalse((world.w / 'probe').exists())

    def test_two_seeded_esps_without_boot_path_are_refused(self):
        world = self.layout()
        world.add_internal_esp()
        world.boot_internal()
        world.write()
        for verb in ('device', 'mount-ro', 'mount-rw'):
            r = world.run(verb)
            self.assertEqual(r.returncode, 1, verb)
            self.assertIn('disk0s5 disk1s1 all hold EFI/OC/OpenCore.efi', r.stderr)
        self.assertEqual(world.rw_mounts(), [])
        self.assertFalse((world.w / 'mnt').exists())

    def test_internal_boot_with_the_external_disk_unplugged_takes_the_last_partition_esp(self):
        # M7: no external disk; disk0 holds the Windows ESP (s1) and BSESP (s5), boot-path absent.
        world = self.layout()
        world.add_internal_esp()
        world.boot_internal()
        world.listing['AllDisks'] = [d for d in world.listing['AllDisks'] if d.startswith('disk0')]
        world.files.pop('disk1s1')
        world.write()
        self.assertEqual(world.run('device').stdout, 'disk0s5\n')
        r = world.run('mount-rw')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual([m.split()[-2] for m in world.rw_mounts()], ['/dev/disk0s5'])

    def test_booted_from_the_external_disk_a_seeded_internal_esp_is_not_opened(self):
        world = self.layout()
        world.add_internal_esp()
        world.write()
        self.assertEqual(world.run('resolve').stdout, f'disk1s1 {EXT_ESP} root-disk none\n')
        self.assertEqual([p for p in world.mounted_parts() if p.startswith('disk0')], [])

    def test_an_empty_internal_esp_leaves_the_external_one_the_only_candidate(self):
        world = self.layout()
        world.add_internal_esp(seeded=False)
        world.write()
        self.assertEqual(world.run('device').stdout, 'disk1s1\n')

    def test_boot_path_settles_two_esps(self):
        for path, part in ((INT_PATH, 'disk0s5'), (EXT_PATH, 'disk1s1')):
            world = self.layout()
            world.add_internal_esp()
            world.write(boot_path=path)
            r = world.run('mount-rw')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual([m.split()[-2] for m in world.rw_mounts()], [f'/dev/{part}'])
            guid = INT_ESP if part == 'disk0s5' else EXT_ESP
            self.assertEqual(world.run('resolve').stdout, f'{part} {guid} boot-path none\n')

    def test_boot_path_in_lower_case_still_matches(self):
        world = self.layout().write(boot_path=EXT_PATH.replace(EXT_ESP, EXT_ESP.lower()))
        self.assertEqual(world.run('device').stdout, 'disk1s1\n')

    def test_booted_windows_esp_needs_shared_esp_for_read_write(self):
        world = self.layout()
        world.files['disk0s1'].append('EFI/OC/OpenCore.efi')
        world.write(boot_path=f'{NVME}/HD(1,GPT,{WIN_ESP},0x800,0x40000)/\\EFI\\OC\\OpenCore.efi')
        r = world.run('mount-rw')
        self.assertEqual(r.returncode, 1)
        self.assertIn('disk0s1 holds EFI/Microsoft', r.stderr)
        self.assertIn('without --shared-esp', r.stderr)
        self.assertEqual(world.rw_mounts(), [])
        self.assertEqual(world.run('mount-ro').returncode, 0)
        world.run('unmount')
        r = world.run('mount-rw', '--shared-esp')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual([m.split()[-2] for m in world.rw_mounts()], ['/dev/disk0s1'])

    def test_windows_esp_as_the_only_candidate_is_never_mounted_read_write(self):
        world = self.layout()
        world.files['disk0s1'].append('EFI/OC/OpenCore.efi')
        world.files['disk1s1'] = []
        world.boot_internal()
        world.write()
        for args in (('mount-rw',), ('mount-rw', '--shared-esp')):
            r = world.run(*args)
            self.assertEqual(r.returncode, 1, args)
            self.assertIn('boot-path does not name it', r.stderr)
        self.assertEqual(world.rw_mounts(), [])

    def test_boot_path_that_names_no_usable_esp_is_refused(self):
        cases = {'names no GPT partition': 'PciRoot(0x0)/Pci(0xD,0x0)/USB(0x1,0x0)',
                 'which no disk has': EXT_PATH.replace(EXT_ESP, INT_ESP),
                 'not an EFI partition': EXT_PATH.replace(EXT_ESP, 'D15C0008-0000-4000-8000-000000000008')}
        for message, path in cases.items():
            world = self.layout().write(boot_path=path)
            r = world.run('mount-rw')
            self.assertEqual(r.returncode, 1, message)
            self.assertIn(message, r.stderr)
            self.assertEqual(world.mounts(), [], message)

    def test_an_unreadable_esp_stops_the_choice(self):
        world = self.layout()
        world.add_internal_esp()
        world.boot_internal()
        world.write()
        (world.w / 'fail-disk0s1').write_text('')
        r = world.run('mount-rw')
        self.assertEqual(r.returncode, 1)
        self.assertIn('cannot read disk0s1', r.stderr)
        self.assertEqual(world.rw_mounts(), [])

    def test_today_an_unreadable_windows_esp_does_not_matter(self):
        world = self.layout().write()
        (world.w / 'fail-disk0s1').write_text('')
        self.assertEqual(world.run('mount-rw').returncode, 0)
        self.assertEqual([m.split()[-2] for m in world.rw_mounts()], ['/dev/disk1s1'])

    def test_an_unreadable_booted_esp_is_not_mounted_read_write(self):
        world = self.layout().write(boot_path=EXT_PATH)
        (world.w / 'fail-disk1s1').write_text('')
        r = world.run('mount-rw')
        self.assertEqual(r.returncode, 1)
        self.assertEqual(world.rw_mounts(), [])

    def test_unknown_mount_option_is_a_usage_error(self):
        world = self.layout().write()
        self.assertEqual(world.run('mount-ro', '--shared-esp').returncode, 2)
        self.assertEqual(world.run('mount-rw', '--force').returncode, 2)
        self.assertEqual(world.run('mount-rw', '--guid').returncode, 2)
        self.assertEqual(world.run('mount-rw', '--shared-esp', '--guid', INT_ESP).returncode, 2)
        self.assertEqual(world.run('boot-args').returncode, 2)
        self.assertEqual(world.mounts(), [])

    def test_guid_refuses_before_opening_anything_that_is_not_ours(self):
        world = self.layout()
        world.add_internal_esp(seeded=False)
        world.write()
        cases = {'not a partition GUID': 'disk0s5', 'no disk has partition': '11111111-2222-3333-4444-555555555555',
                 'is not an EFI partition': 'D15C0008-0000-4000-8000-000000000008',
                 'disk0s4 is not an EFI partition': MACOS,
                 'is on an internal disk, is not named BSESP and did not boot': WIN_ESP}
        for message, guid in cases.items():
            for verb in ('resolve', 'inspect', 'mount-ro', 'mount-rw'):
                r = world.run(verb, '--guid', guid)
                self.assertEqual(r.returncode, 1, (message, verb))
                self.assertIn(message, r.stderr)
        self.assertEqual(world.mounts(), [])

    def test_guid_opens_our_internal_esp_and_never_one_with_microsoft(self):
        world = self.layout()
        world.add_internal_esp()
        world.write()
        r = world.run('mount-rw', '--guid', INT_ESP.lower())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual([m.split()[-2] for m in world.rw_mounts()], ['/dev/disk0s5'])
        world.run('unmount')
        self.assertNotIn('disk0s1', world.mounted_parts())
        world = self.layout()
        world.add_internal_esp()
        world.files['disk0s5'].append('EFI/Microsoft/Boot/bootmgfw.efi')
        world.write()
        for verb in ('mount-ro', 'mount-rw'):
            r = world.run(verb, '--guid', INT_ESP)
            self.assertEqual(r.returncode, 1, verb)
            self.assertIn('disk0s5 holds EFI/Microsoft', r.stderr)
        self.assertEqual(world.rw_mounts(), [])

    def test_inspect_reports_an_empty_internal_esp(self):
        world = self.layout()
        world.add_internal_esp(seeded=False)
        world.write(boot_path=EXT_PATH)
        r = world.run('inspect', '--guid', INT_ESP)
        self.assertEqual((r.returncode, r.stdout),
                         (0, 'part=disk0s5 name=BSESP booted=disk1s1 source=boot-path role=none holds=\n'), r.stderr)
        self.assertNotIn('disk0s1', world.mounted_parts())


def nvram_text(name, blob):
    return name + '\t' + ''.join(chr(b) if 0x20 <= b < 0x7f and b != 0x25 else f'%{b:02x}' for b in blob) + '\n'


def with_hardware(line, nodes):
    """The captured Boot0080 with its nodes before the HD node replaced by NODES (bytes)."""
    s = load_surface()
    blob = s.nvram_bytes(line)
    _, length = struct.unpack_from('<IH', blob, 0)
    i = 6
    while blob[i:i + 2] != b'\0\0':
        i += 2
    i += 2
    j = i
    while blob[j] != 4:
        j += struct.unpack_from('<H', blob, j + 2)[0]
    path = blob[i:i + length]
    path = nodes + path[j - i:]
    return nvram_text(line.split('\t')[0], blob[:4] + struct.pack('<H', len(path)) + blob[6:i] + path + blob[i + length:])


ACPI = bytes.fromhex('02010c00d041030a00000000')
PCI = lambda dev, fn: bytes([1, 1, 6, 0, fn, dev])
USB = lambda port, iface: bytes([3, 5, 6, 0, port, iface])
NVME_NODE = bytes([3, 0x17, 16, 0]) + struct.pack('<I', 1) + bytes.fromhex('7766554433221100')
APPLE_NVME_NODE = bytes([3, 0x16, 16, 0]) + NVME_NODE[4:]


class BootCheckTests(unittest.TestCase):
    def setUp(self):
        self.s = load_surface()
        self.captured = (FIX / 'nvram-boot0080.txt').read_text()
        self.bless = with_hardware(self.captured, ACPI + PCI(0x14, 0) + USB(0, 0))
        self.internal = with_hardware(self.captured, ACPI + PCI(0x1C, 0) + PCI(0, 0) + NVME_NODE)

    def boot_path(self, path):
        return f'{self.s.BOOT_PATH_VAR}\t{path}%00\n'

    def test_captured_default_passes_as_the_runbooks_check_does(self):
        ok, message = self.s.boot_check(self.captured, None)
        self.assertTrue(ok, message)
        self.assertIn('Macintosh HD PciRoot(0x0)/Pci(0xD,0x0)/USB(0x1,0x0)', message)

    def test_a_blessed_default_is_refused_with_or_without_boot_path(self):
        self.assertFalse(self.s.boot_check(self.bless, None)[0])
        self.assertFalse(self.s.boot_check(self.bless, self.boot_path(EXT_PATH))[0])

    def test_boot_path_on_the_external_disk_accepts_todays_default(self):
        ok, message = self.s.boot_check(self.captured, self.boot_path(EXT_PATH))
        self.assertTrue(ok, message)

    def test_after_the_move_the_default_must_be_on_the_internal_disk(self):
        ok, message = self.s.boot_check(self.internal, self.boot_path(INT_PATH))
        self.assertTrue(ok, message)
        self.assertFalse(self.s.boot_check(self.captured, self.boot_path(INT_PATH))[0])
        self.assertFalse(self.s.boot_check(self.internal, self.boot_path(EXT_PATH))[0])
        self.assertFalse(self.s.boot_check(self.internal, None)[0])

    def test_missing_or_damaged_default_is_refused(self):
        self.assertFalse(self.s.boot_check(None, None)[0])
        self.assertFalse(self.s.boot_check(self.captured.split('%00%00%00')[0] + '\n', None)[0])
        self.assertFalse(self.s.boot_check(self.captured, self.boot_path('PciRoot(0x0)/Pci(0xD,0x0)'))[0])

    def test_reboot_is_not_requested_when_the_check_fails(self):
        calls = []

        def remote(command, data=None, timeout=300):
            calls.append(command)
            out = self.bless if 'Boot0080' in command else ''
            return subprocess.CompletedProcess(command, 0 if out else 1, out.encode(), b'')
        with mock.patch.object(self.s, 'ssh_run', remote), mock.patch.object(self.s, 'ssh', side_effect=AssertionError), \
                contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as stop:
                self.s.request_reboot()
        self.assertIn('not rebooting', str(stop.exception))
        self.assertEqual(len(calls), 2)


MACOS_PART = 'D15C0008-0000-4000-8000-000000000008'
MACOS_GROUP = 'D15C0010-0000-4000-8000-000000000010'


class ShortFormBootCheckTests(unittest.TestCase):
    """A Boot0080 that starts at the HD node (tools/surface-bootdefault.py build)."""

    def setUp(self):
        self.s = load_surface()
        self.captured = (FIX / 'nvram-boot0080.txt').read_text()
        self.short = with_hardware(self.captured, b'')

    def test_short_form_on_the_running_macos_partition_passes(self):
        ok, message = self.s.boot_check(self.short, None, macos_store=(2, MACOS_PART.lower(), MACOS_GROUP))
        self.assertTrue(ok, message)

    def test_short_form_elsewhere_or_unknown_is_refused(self):
        other = 'D15C0003-0000-4000-8000-000000000003'
        for store in (None, (2, other, MACOS_GROUP), (3, MACOS_PART, MACOS_GROUP), (2, MACOS_PART, other)):
            self.assertFalse(self.s.boot_check(self.short, None, macos_store=store)[0], store)

    def run_check(self, boot0080, root):
        calls = []

        def remote(command, data=None, timeout=300):
            calls.append(command)
            if 'Boot0080' in command:
                out = boot0080.encode()
            elif command == 'diskutil info -plist /':
                out = plistlib.dumps(root)
            elif command == 'diskutil info -plist disk1s2':
                out = plistlib.dumps({'DeviceIdentifier': 'disk1s2', 'DiskUUID': MACOS_PART})
            else:
                out = b''
            return subprocess.CompletedProcess(command, 0 if out else 1, out, b'')
        with mock.patch.object(self.s, 'ssh_run', remote):
            return self.s.read_boot_check(), calls

    def test_read_boot_check_reads_the_store_only_for_a_short_form(self):
        root = {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk1s2'}], 'APFSVolumeGroupID': MACOS_GROUP}
        (ok, message), calls = self.run_check(self.short, root)
        self.assertTrue(ok, message)
        self.assertEqual(len(calls), 4)
        (ok, _), calls = self.run_check(self.short, {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk1s2'}]})
        self.assertFalse(ok)
        (ok, message), calls = self.run_check(self.captured, root)
        self.assertTrue(ok, message)
        self.assertEqual(len(calls), 2)


def with_hd(line, number, guid):
    """LINE's load option with its GPT HD node's partition number and GUID replaced."""
    s = load_surface()
    blob = bytearray(s.nvram_bytes(line))
    i = blob.index(bytes([4, 1, 42, 0]))
    blob[i + 4:i + 8] = struct.pack('<I', number)
    blob[i + 24:i + 40] = uuid.UUID(guid).bytes_le
    return nvram_text(line.split('\t')[0], bytes(blob))


class InternalMacosBootCheckTests(unittest.TestCase):
    """M5 (#659): the external OpenCore boots the internal macOS (disk0s4 MACOS); its installer wrote
    a default with the firmware's internal NVMe path."""

    def setUp(self):
        self.s = load_surface()
        captured = (FIX / 'nvram-boot0080.txt').read_text()
        self.on_bsmacos = with_hd(captured, 4, MACOS)
        self.default = with_hardware(self.on_bsmacos, ACPI + PCI(0x1C, 0) + PCI(0, 0) + NVME_NODE)
        self.store = (4, MACOS.lower(), MACOS_GROUP)
        self.ext = f'{self.s.BOOT_PATH_VAR}\t{EXT_PATH}%00\n'

    def test_internal_default_of_the_running_internal_macos_passes_from_the_external_opencore(self):
        ok, message = self.s.boot_check(self.default, self.ext, macos_store=self.store)
        self.assertTrue(ok, message)
        self.assertIn('running macOS on the internal disk', message)

    def test_internal_default_is_refused_unless_it_loads_the_running_macos(self):
        other = 'D15C0003-0000-4000-8000-000000000003'
        # None: store unknown; the external store: M8, booted from the recovery disk, a reboot would leave it.
        for store in (None, (2, MACOS_PART, MACOS_GROUP), (4, other, MACOS_GROUP), (5, MACOS, MACOS_GROUP),
                      (4, MACOS, other)):
            self.assertFalse(self.s.boot_check(self.default, self.ext, macos_store=store)[0], store)

    def test_a_default_on_the_running_partition_through_another_hardware_path_is_refused(self):
        for hardware in (ACPI + PCI(0x14, 0) + USB(0, 0), ACPI + PCI(0x1D, 0) + PCI(0, 0) + NVME_NODE):
            line = with_hardware(self.on_bsmacos, hardware)
            self.assertFalse(self.s.boot_check(line, self.ext, macos_store=self.store)[0])

    def test_the_installers_subtype_0x16_namespace_node_is_the_same_internal_disk(self):
        # #661: the macOS installer wrote the NVMe node as type 3 subtype 0x16, length 16 (NSID 1, EUI-64).
        installer = with_hardware(self.on_bsmacos, ACPI + PCI(0x1C, 0) + PCI(0, 0) + APPLE_NVME_NODE)
        blob = self.s.nvram_bytes(installer)
        self.assertEqual(self.s.hardware_nodes(blob), self.s.hardware_nodes(self.s.nvram_bytes(self.default)))
        ok, message = self.s.boot_check(installer, self.ext, macos_store=self.store)
        self.assertTrue(ok, message)
        self.assertIn('running macOS on the internal disk', message)
        ok, message = self.s.boot_check(installer, f'{self.s.BOOT_PATH_VAR}\t{INT_PATH}%00\n')
        self.assertTrue(ok, message)
        self.assertFalse(self.s.boot_check(installer, self.ext, macos_store=(4, MACOS, 'D15C0003-0000-4000-8000-000000000003'))[0])
        self.assertTrue(self.run_read_boot_check(installer)[0])

    def test_a_sas_extended_node_is_not_an_nvme_namespace(self):
        sas = bytes([3, 0x16, 32, 0]) + bytes(range(28))
        line = with_hardware(self.on_bsmacos, ACPI + PCI(0x1C, 0) + PCI(0, 0) + sas)
        self.assertFalse(self.s.boot_check(line, self.ext, macos_store=self.store)[0])
        self.assertFalse(self.s.boot_check(line, f'{self.s.BOOT_PATH_VAR}\t{INT_PATH}%00\n')[0])

    def run_read_boot_check(self, boot0080):
        root = {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk0s4'}], 'APFSVolumeGroupID': MACOS_GROUP}

        def remote(command, data=None, timeout=300):
            out = {'Boot0080': boot0080.encode(), 'boot-path': self.ext.encode()}
            out = next((v for k, v in out.items() if k in command), None)
            if command == 'diskutil info -plist /':
                out = plistlib.dumps(root)
            elif command == 'diskutil info -plist disk0s4':
                out = plistlib.dumps({'DeviceIdentifier': 'disk0s4', 'DiskUUID': MACOS})
            return subprocess.CompletedProcess(command, 0 if out else 1, out or b'', b'')
        with mock.patch.object(self.s, 'ssh_run', remote):
            return self.s.read_boot_check()

    def test_read_boot_check_reads_the_store_for_an_internal_default(self):
        root = {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk0s4'}], 'APFSVolumeGroupID': MACOS_GROUP}
        calls = []

        def remote(command, data=None, timeout=300):
            calls.append(command)
            out = {'Boot0080': self.default.encode(), 'boot-path': self.ext.encode()}
            out = next((v for k, v in out.items() if k in command), None)
            if command == 'diskutil info -plist /':
                out = plistlib.dumps(root)
            elif command == 'diskutil info -plist disk0s4':
                out = plistlib.dumps({'DeviceIdentifier': 'disk0s4', 'DiskUUID': MACOS})
            return subprocess.CompletedProcess(command, 0 if out else 1, out or b'', b'')
        with mock.patch.object(self.s, 'ssh_run', remote):
            ok, message = self.s.read_boot_check()
        self.assertTrue(ok, message)
        self.assertEqual(len(calls), 4)


if __name__ == '__main__':
    unittest.main()
