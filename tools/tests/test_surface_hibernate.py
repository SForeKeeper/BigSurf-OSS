#!/usr/bin/env python3
"""tools/surface.py hibernate arm/disarm (#681 H1.1) and the fallback scripts' hibernation-image drop.

arm and disarm run against a fake Surface: a pmset model that applies the root scripts' pmset
commands as pmset does (stopping at the first one it refuses, as `set -e` does) and prints
`pmset -g custom` / `pmset -g` back; registry trees shaped like the Surface's (the NVMe and the USB
enclosure). Nothing contacts the Surface."""
import importlib.util
from pathlib import Path
import plistlib
import shlex
import unittest

ROOT = Path(__file__).resolve().parents[2]
CAPTURE = ROOT / 'private/display-macos-20261030T010838Z/ioreg-service.plist'


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_hibernate_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


S = load_surface()
FLAGS = {'-c': 'AC Power', '-b': 'Battery Power'}


def node(name, cls, children=(), **props):
    return dict(props, IORegistryEntryName=name, IOObjectClass=cls, IORegistryEntryChildren=list(children))


def media(bsd, children=()):
    return node(bsd, 'IOMedia', children, **{'BSD Name': bsd})


def registry(nvme_poller=True):
    nvme = node('IONVMeController', 'IONVMeController', [
        node('IONVMeBlockStorageDevice', 'IONVMeBlockStorageDevice', [
            node('IOBlockStorageDriver', 'IOBlockStorageDriver', [
                media('disk0', [node('IOGUIDPartitionScheme', 'IOGUIDPartitionScheme',
                                     [media('disk0s3'), media('disk0s4')])])])])],
        **({'IOPolledInterface': 'IONVMeControllerPolledAdapter is not serializable'} if nvme_poller else {}))
    usb = node('XHCI', 'IOPCIDevice', [node('XHCI', 'AppleUSBXHCIPCI', [node('PH01', 'AppleUSB20XHCIPort', [
        node('Ugreen Storage Device', 'IOUSBHostDevice', [node('IOBlockStorageDriver', 'IOBlockStorageDriver', [
            media('disk1', [node('IOGUIDPartitionScheme', 'IOGUIDPartitionScheme', [media('disk1s2')])])])])])])],
        IODeviceMemory=[{'address': 1}])
    pci = node('PC00', 'IOACPIPlatformDevice', [node('AppleACPIPCI', 'AppleACPIPCI', [
        node('PXSX', 'IOPCIDevice', [nvme], IODeviceMemory=[{'address': 2}]), usb])], IODeviceMemory=[{'address': 3}])
    expert = node('AppleACPIPlatformExpert', 'AppleACPIPlatformExpert', [pci],
                  IOPolledInterface='AppleACPIEventPoller is not serializable')
    return node('Root', 'IORegistryEntry', [node('iMac20,1', 'IOPlatformExpertDevice', [expert],
                                                 IOPolledInterface='SMCPolledInterface is not serializable')])


class FakeSurface:
    """pmset as the Surface has it today (sleep disabled), plus the saved-state file."""

    def __init__(self, tree=None, refuse=None):
        base = {'Sleep On Power Button': '1', 'hibernatemode': '0', 'hibernatefile': '/var/vm/sleepimage',
                'sleep': '0', 'standby': '0', 'powernap': '0', 'displaysleep': '10'}
        self.sources = {'AC Power': dict(base), 'Battery Power': dict(base, displaysleep='2')}
        self.sleep_disabled = '1'
        self.state, self.tree, self.refuse, self.scripts = None, tree or registry(), refuse, []
        # Volumes by BSD name, as `diskutil info -plist <device>` answers. The SURFACE container on
        # the internal NVMe (store disk0s4) is the synthesized disk3: Data, VM and the root snapshot.
        container = {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk0s4'}], 'APFSContainerFree': 400 << 30}
        self.volumes = {'disk3s1': dict(container, MountPoint='/System/Volumes/Data'),
                        'disk3s6': dict(container, MountPoint='/System/Volumes/VM'),
                        'disk3s3s1': dict(container, MountPoint='/'),
                        'disk4s1': {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk0s3'}],
                                    'APFSContainerFree': 40 << 30, 'MountPoint': '/Volumes/BSImage'},
                        'disk5s1': {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk1s2'}],
                                    'APFSContainerFree': 40 << 30, 'MountPoint': '/Volumes/USBImage'},
                        'disk6s1': {'APFSPhysicalStores': [{'APFSPhysicalStore': 'disk0s3'},
                                                           {'APFSPhysicalStore': 'disk1s2'}],
                                    'APFSContainerFree': 40 << 30, 'MountPoint': '/Volumes/Fusion'}}
        # Directories that are not mount points, by the volume st_dev names (`stat -f %Sd`).
        self.directories = {'/var/vm': 'disk3s1', '/private/var/vm': 'disk3s1'}
        self.memsize, self.files = 32 << 30, {'/var/vm/sleepimage': 1 << 30}
        self.disk_queries = []
        # The boot of a hibernation run: the platform expert's line with S0 kept by acpi bit 24.
        self.sleep_states, self.bootargs = ' S0 S4 S5', 'keepsyms=1 bigsurf-s4=1 acpi=0x1000000'

    def snapshot(self):
        return {s: dict(v) for s, v in self.sources.items()}, self.sleep_disabled

    def text(self, command):
        if command == S.SLEEP_STATES_READ:
            return 'Timestamp               Ty Process[PID:TID]\n' + (
                '' if self.sleep_states is None else
                f'2026-11-20 23:00:29.967 Df kernel[0:340] (AppleACPIPlatform) ACPI: sleep states{self.sleep_states}\n')
        if command == 'sysctl -n kern.bootargs':
            return self.bootargs + '\n'
        if command == 'pmset -g custom':
            return ''.join(f'{s}:\n' + ''.join(f' {k:<20} {v}\n' for k, v in sorted(vals.items()))
                           for s, vals in self.sources.items())
        if command == 'pmset -g':
            return (f'System-wide power settings:\n SleepDisabled\t\t{self.sleep_disabled}\nCurrently in use:\n'
                    ' sleep                0 (sleep prevented by powerd)\n')
        words = shlex.split(command.replace(' 2>/dev/null', ''))
        if command == 'sysctl -n hw.memsize':
            return f'{self.memsize}\n'
        if words[:3] == ['stat', '-f', '%Sd']:
            return f'{self.volume_of(words[3])}\n' if self.volume_of(words[3]) else None
        if words[:3] == ['stat', '-f', '%z']:
            return f'{self.files[words[3]]}\n' if words[3] in self.files else None
        raise AssertionError(command)

    def volume_of(self, directory):
        mounts = {v['MountPoint']: d for d, v in self.volumes.items()}
        return self.directories.get(directory) or mounts.get(directory)

    def registry(self):
        return self.tree

    def volume_device(self, directory):
        return S.SurfaceHibernate.volume_device(self, directory)

    def disk_info(self, device):
        """diskutil takes a device or a mount point; a plain directory such as /var/vm is
        'Could not find disk'."""
        self.disk_queries.append(device)
        mounts = {v['MountPoint']: d for d, v in self.volumes.items()}
        device = mounts.get(device, device)
        if device not in self.volumes:
            raise S.HibernateRefusal(f'diskutil has no volume {device}')
        return self.volumes[device]

    def root(self, script):
        self.scripts.append(script.decode())
        for line in script.decode().splitlines():
            if line == 'set -e':
                continue
            words = shlex.split(line)
            assert words[0] == 'pmset', line
            pairs = list(zip(words[2::2], words[3::2]))
            if self.refuse and self.refuse in dict(pairs):
                return 1, f'pmset: {self.refuse} is not supported'
            if words[1] == '-a':
                assert pairs == [('disablesleep', pairs[0][1])], line
                self.sleep_disabled = pairs[0][1]
            else:
                self.sources[FLAGS[words[1]]].update(pairs)
        return 0, ''

    def read_state(self):
        return self.state

    def write_state(self, state):
        self.state = state

    def drop_state(self):
        self.state = None


def quiet(*_):
    pass


class ArmDisarmTests(unittest.TestCase):
    def test_arm_sets_the_block_and_disarm_restores_the_previous_one(self):
        surface = FakeSurface()
        before = surface.snapshot()
        S.hibernate_arm(surface, '/Volumes/BSImage/sleepimage', say=quiet)
        sources, disabled = surface.snapshot()
        self.assertEqual(disabled, '0')
        for values in sources.values():
            self.assertEqual((values['hibernatemode'], values['hibernatefile']), ('25', '/Volumes/BSImage/sleepimage'))
            # standby on: mode 25 then reaches the sleep policy as a forced standby (#941)
            self.assertEqual((values['sleep'], values['standby'], values['powernap']), ('0', '1', '0'))
            self.assertNotIn('autopoweroff', values)  # a key pmset does not list is not set
        self.assertEqual(surface.state['pollers'], ['IONVMeControllerPolledAdapter'])
        S.hibernate_disarm(surface, say=quiet)
        self.assertEqual(surface.snapshot(), before)
        self.assertIsNone(surface.state)

    def test_the_default_image_on_the_internal_surface_container_arms(self):
        surface = FakeSurface()
        S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        self.assertEqual((surface.state['store'], surface.state['pollers']), ('disk0s4', ['IONVMeControllerPolledAdapter']))
        self.assertEqual({v['hibernatefile'] for v in surface.sources.values()}, {'/var/vm/sleepimage'})
        # /var/vm is a plain directory on the Data volume: diskutil is asked for its device.
        self.assertIn('disk3s1', surface.disk_queries)
        self.assertNotIn('/var/vm', surface.disk_queries)

    def test_the_double_refuses_a_plain_directory_as_diskutil_does(self):
        with self.assertRaisesRegex(S.HibernateRefusal, 'no volume'):
            FakeSurface().disk_info('/var/vm')

    def test_an_image_on_the_vm_volume_mount_point_arms(self):
        surface = FakeSurface()
        S.hibernate_arm(surface, '/System/Volumes/VM/sleepimage', say=quiet)
        self.assertEqual(surface.state['store'], 'disk0s4')
        self.assertIn('disk3s6', surface.disk_queries)

    def test_arm_refuses_an_image_off_the_boot_disk(self):
        surface = FakeSurface()
        surface.volumes['disk3s3s1'] = dict(surface.volumes['disk5s1'], MountPoint='/')  # booted from USB
        with self.assertRaisesRegex(S.HibernateRefusal, "boot volume's disk disk1"):
            S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        self.assertEqual((surface.state, surface.scripts), (None, []))

    def test_arm_refuses_a_volume_without_room_for_a_ram_image(self):
        surface = FakeSurface()
        surface.volumes['disk3s1']['APFSContainerFree'] = 16 << 30  # + the 1 GiB file < 32 GiB * 0.53 + 1 GiB
        with self.assertRaisesRegex(S.HibernateRefusal, 'may need'):
            S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        self.assertEqual((surface.state, surface.scripts), (None, []))
        surface.volumes['disk3s1']['APFSContainerFree'] = 17 << 30  # 18 GiB >= 17.96 GiB
        S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)

    def test_disarm_restores_a_block_that_was_not_the_default(self):
        surface = FakeSurface()
        surface.sources['AC Power'].update(hibernatemode='3', sleep='5')
        before = surface.snapshot()
        S.hibernate_arm(surface, '/Volumes/BSImage/sleepimage', say=quiet)
        S.hibernate_disarm(surface, say=quiet)
        self.assertEqual(surface.snapshot(), before)

    def test_arm_refuses_an_image_disk_without_a_storage_poller(self):
        for tree, image in ((registry(), '/Volumes/USBImage/sleepimage'),
                            (registry(nvme_poller=False), '/Volumes/BSImage/sleepimage')):
            surface = FakeSurface(tree)
            before = surface.snapshot()
            with self.assertRaisesRegex(S.HibernateRefusal, 'no storage poller'):
                S.hibernate_arm(surface, image, say=quiet)
            self.assertEqual((surface.snapshot(), surface.state, surface.scripts), (before, None, []))

    def test_a_false_poller_key_on_the_path_clears_the_pollers(self):
        tree = registry()
        S.media_paths(tree, 'disk0')[0][-2]['IOPolledInterface'] = False  # the block storage driver
        self.assertEqual(S.media_pollers(tree, 'disk0s3')[0], [])

    def test_arm_refuses_when_already_armed_and_keeps_the_saved_block(self):
        surface = FakeSurface()
        S.hibernate_arm(surface, '/Volumes/BSImage/sleepimage', say=quiet)
        saved, armed = surface.state, surface.snapshot()
        with self.assertRaisesRegex(S.HibernateRefusal, 'already armed'):
            S.hibernate_arm(surface, '/Volumes/BSImage/sleepimage', say=quiet)
        self.assertEqual((surface.state, surface.snapshot()), (saved, armed))

    def test_arm_refuses_a_boot_whose_platform_has_neither_s0_nor_s3(self):
        # The Surface's everyday boot (#940): firmware S4 and S5 only, no acpi boot-arg.
        surface = FakeSurface()
        surface.sleep_states, surface.bootargs = ' S4 S5', 'keepsyms=1 bigsurf-s4=1'
        before = surface.snapshot()
        with self.assertRaisesRegex(S.HibernateRefusal, r'sleep states S4 S5.*kPMPCIUnsupported.*acpi=0x1000000'):
            S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        self.assertEqual((surface.state, surface.scripts, surface.snapshot()), (None, [], before))

    def test_arm_accepts_s3_firmware_and_falls_back_to_the_boot_arg_without_the_log_line(self):
        surface = FakeSurface()
        surface.sleep_states, surface.bootargs = ' S3 S4 S5', 'keepsyms=1'
        S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        surface = FakeSurface()
        surface.sleep_states = None  # the boot's line is no longer in the log; acpi bit 24 keeps S0
        self.assertEqual(S.platform_sleep(surface), (None, None))
        S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        surface = FakeSurface()
        surface.sleep_states, surface.bootargs = None, 'keepsyms=1 acpi=0x10000'
        with self.assertRaisesRegex(S.HibernateRefusal, 'no ACPI: sleep states line'):
            S.hibernate_arm(surface, S.HIBERNATE_IMAGE, say=quiet)
        self.assertEqual((surface.state, surface.scripts), (None, []))

    def test_disarm_without_a_saved_block_changes_nothing(self):
        surface = FakeSurface()
        with self.assertRaisesRegex(S.HibernateRefusal, 'not armed'):
            S.hibernate_disarm(surface, say=quiet)
        self.assertEqual(surface.scripts, [])

    def test_a_pmset_failure_leaves_sleep_disabled_and_disarm_recovers(self):
        surface = FakeSurface(refuse='standby')
        before = surface.snapshot()
        with self.assertRaisesRegex(S.HibernateRefusal, 'pmset failed'):
            S.hibernate_arm(surface, '/Volumes/BSImage/sleepimage', say=quiet)
        self.assertEqual(surface.sleep_disabled, '1')
        self.assertIsNotNone(surface.state)
        surface.refuse = None
        S.hibernate_disarm(surface, say=quiet)
        self.assertEqual(surface.snapshot(), before)

    def test_arm_refuses_bad_image_paths_and_split_volumes(self):
        for image, reason in (('sleepimage', 'absolute'), ('/Volumes/BS Image/sleepimage', 'absolute'),
                              ('/Volumes/Fusion/sleepimage', 'physical stores'), ('/Volumes/None/s', 'no directory')):
            surface = FakeSurface()
            with self.assertRaisesRegex(S.HibernateRefusal, reason):
                S.hibernate_arm(surface, image, say=quiet)
            self.assertEqual((surface.state, surface.scripts), (None, []))

    @unittest.skipUnless(CAPTURE.exists(), 'Surface registry capture not present')
    def test_the_surface_capture_has_a_poller_only_on_the_internal_nvme(self):
        tree = plistlib.loads(CAPTURE.read_bytes())
        self.assertEqual(S.media_pollers(tree, 'disk0s3')[0], ['IONVMeControllerPolledAdapter'])
        self.assertEqual(S.media_pollers(tree, 'disk1s2')[0], [])


class FallbackScriptTests(unittest.TestCase):
    def test_restore_and_undo_drop_the_hibernation_image_before_copying_a_config(self):
        for name in ('use.nsh', 'undo.nsh'):
            lines = S.SCRIPTS[name].decode().split('\r\n')
            copy = next(i for i, line in enumerate(lines) if line.startswith('cp -q ') and
                        line.endswith('%BSOC%\\config.plist'))
            loop = lines.index('for %y in boot-image boot-image-key IOHibernateRTCVariables')
            delete = lines.index(f'    dmpstore -d %y -guid {S.APPLE_BOOT_GUID}')
            end = lines.index('endfor', loop)
            self.assertLess(loop, delete)
            self.assertLess(end, copy, name)
            # Best effort: nothing in the step can stop the script, so the copy always runs.
            step = lines[loop:end + 1]
            self.assertFalse([l for l in step if l.strip().startswith(('exit', 'goto', 'reset'))], name)
            self.assertTrue(any('still present' in l for l in step), name)


if __name__ == '__main__':
    unittest.main()
