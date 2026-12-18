"""Tests for tools/debug-kernel.py and tools/debug-kernel-surface.sh (python3 -I).

The Python half runs on synthetic x86_64 Mach-O kernels built here byte by byte
(one __TEXT segment, a symbol table) laid out like the 25G241 _xcpm_bootstrap
site: release and variant kernels differ only in the ja rel32. One test reads
the real KDK and skips without it. The shell half runs the Surface script with
every system command replaced by a stub on PATH, so nothing touches this Mac.
"""
import importlib.util
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('debug_kernel', TOOLS / 'debug-kernel.py')
dk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dk)
SURFACE = TOOLS / 'debug-kernel-surface.sh'
REAL_KDK = TOOLS.parent / 'build/kdk-25G241-expanded/KDK.pkg/Payload'

VMBASE = 0xffffff8000200000


def macho(symbols, size=0x4000, version='RELEASE_X86_64'):
    """symbols: {name: (offset, bytes)}; returns a thin x86_64 MH_EXECUTE image."""
    names = sorted(symbols)
    strtab = b'\0' + b''.join(n.encode() + b'\0' for n in names)
    header_size = 32 + 72 + 24
    body = bytearray(size)
    for name in names:
        offset, data = symbols[name]
        body[offset:offset + len(data)] = data
    text = f'@(#)VERSION: Darwin Kernel Version 25.6.0: Tue Aug 18 2026; root:xnu-12377/{version}\0'.encode()
    body[0x3000:0x3000 + len(text)] = text
    symoff = size
    stroff = symoff + 16 * len(names)
    seg = struct.pack('<II16sQQQQiiII', 0x19, 72, b'__TEXT', VMBASE, size, 0, size, 7, 5, 0, 0)
    symtab = struct.pack('<IIIIII', 0x2, 24, symoff, len(names), stroff, len(strtab))
    header = struct.pack('<IiiIIIII', 0xfeedfacf, 0x01000007, 3, 2, 2, 72 + 24, 0, 0)
    image = bytearray(header + seg + symtab)
    body[:header_size] = image
    nlist, strx = b'', 1
    for name in names:
        nlist += struct.pack('<IBBHQ', strx, 0x0f, 1, 0, VMBASE + symbols[name][0])
        strx += len(name) + 1
    return bytes(body) + nlist + strtab


def xcpm_site(rel32):
    # addl $-0x3c,%r12d; cmpl $0x69,%r12d; ja rel32
    return bytes.fromhex('4183c4c4') + bytes.fromhex('4183fc690f87') + struct.pack('<I', rel32)


def kernel(variant):
    rel = {'release': 0xe8, 'development': 0xed, 'kasan': 0xa8}[variant]
    tag = {'release': 'RELEASE_X86_64', 'development': 'DEVELOPMENT_X86_64', 'kasan': 'KASAN_X86_64'}[variant]
    return macho({'_xcpm_bootstrap': (0x1000, b'\x55' * 0x40 + xcpm_site(rel)),
                  '_cpuid_set_info': (0x2000, b'\xb9\x35\x00\x00\x00\x0f\x32' * 2)}, version=tag)


def base_config():
    return {
        'Kernel': {'Patch': [{
            'Arch': 'x86_64', 'Base': '_xcpm_bootstrap', 'Comment': 'Disable XCPM', 'Count': 1, 'Enabled': True,
            'Find': dk.XCPM_FIND, 'Identifier': 'kernel', 'Limit': 0, 'Mask': b'', 'MaxKernel': '25.6.99',
            'MinKernel': '25.6.0', 'Replace': bytes.fromhex('4183fc6990e9e8000000'), 'ReplaceMask': b'', 'Skip': 0}],
            'Quirks': {}},
        'Misc': {'Boot': {'PollAppleHotKeys': False}, 'Entries': []},
        'NVRAM': {'Add': {dk.APPLE_NVRAM: {'csr-active-config': b'\0\0\0\0'}}, 'Delete': {dk.APPLE_NVRAM: ['boot-args']}},
    }


class FakeKDK:
    def __enter__(self):
        self.dir = Path(tempfile.mkdtemp())
        kernels = self.dir / 'System/Library/Kernels'
        kernels.mkdir(parents=True)
        for variant, name in dk.KERNEL_FILE.items():
            (kernels / name).write_bytes(kernel(variant))
        return self.dir

    def __exit__(self, *exc):
        shutil.rmtree(self.dir)


class PatchTests(unittest.TestCase):
    def test_symbol_offsets_and_version(self):
        image = dk.MachO(kernel('development'))
        self.assertEqual(image.file_offset('_xcpm_bootstrap'), 0x1000)
        self.assertEqual(image.version(), (25, 6, 0))
        self.assertIsNone(image.file_offset('_missing'))

    def test_rejects_non_x86(self):
        data = bytearray(kernel('release'))
        data[4:8] = struct.pack('<i', 0x0100000c)
        with self.assertRaises(ValueError):
            dk.MachO(bytes(data))

    def test_exact_patch_misses_variants(self):
        for variant, want in (('release', 1), ('development', 0), ('kasan', 0)):
            image = dk.MachO(kernel(variant))
            self.assertEqual(dk.run_user_patches(image, dk.user_patches(base_config()))[0][1], want, variant)

    def test_companion_keeps_rel32(self):
        image = dk.MachO(kernel('development'))
        c = dk.XCPM_COMPANION
        self.assertEqual(dk.apply_patch(image, c['Find'], c['Replace'], c['Mask'], c['ReplaceMask'], c['Base'], 1, 0, c['Limit']), 1)
        start = 0x1000 + 0x40 + 4
        self.assertEqual(bytes(image.data[start:start + 10]), bytes.fromhex('4183fc6990e9ed000000'))

    def test_limit_count_skip_and_missing_base(self):
        image = dk.MachO(kernel('release'))
        find, rep = bytes.fromhex('b9350000000f32'), bytes.fromhex('b80000000031d2')
        self.assertEqual(dk.apply_patch(image, find, rep, base='_cpuid_set_info', limit=7), 1)
        image = dk.MachO(kernel('release'))
        self.assertEqual(dk.apply_patch(image, find, rep, base='_cpuid_set_info', skip=1), 1)
        self.assertEqual(bytes(image.data[0x2000:0x2007]), find)
        self.assertIsNone(dk.apply_patch(image, find, rep, base='_nope'))

    def test_check_patches_flags_and_make_config_fixes(self):
        with FakeKDK() as kdk:
            ok, report = dk.check_patches(base_config(), kdk)
            self.assertFalse(ok)
            self.assertEqual(report['kasan']['uncovered'], ['Disable XCPM'])
            config = dk.make_config(base_config(), csr=0x87f)
            ok, report = dk.check_patches(config, kdk)
            self.assertTrue(ok, report)
            self.assertEqual(dk.patched_release_bytes(config, kdk), dk.patched_release_bytes(base_config(), kdk))

    def test_make_config_fields_and_idempotence(self):
        entry = dk.picker_entry('TAHOE DEVELOPMENT', 'PciRoot(0x0)/\\UUID\\System\\Library\\CoreServices', 'kcsuffix=development')
        once = dk.make_config(base_config(), csr=0x87f, entries=[entry])
        twice = dk.make_config(once, csr=0x87f)
        self.assertEqual(once['NVRAM']['Add'][dk.APPLE_NVRAM]['csr-active-config'], b'\x7f\x08\x00\x00')
        self.assertEqual(twice['NVRAM']['Delete'][dk.APPLE_NVRAM].count('csr-active-config'), 1)
        self.assertEqual(len(twice['Kernel']['Patch']), 2)
        self.assertTrue(once['Misc']['Boot']['PollAppleHotKeys'])
        self.assertTrue(once['Misc']['Entries'][0]['Path'].endswith('CoreServices\\boot.efi'))
        untouched = dk.make_config(base_config(), csr=None, hotkeys=False)
        self.assertEqual(untouched['NVRAM'], base_config()['NVRAM'])
        self.assertFalse(untouched['Misc']['Boot']['PollAppleHotKeys'])

    def test_switch_boot_args(self):
        cur = 'keepsyms=1 debug=0x100 kcsuffix=kasan bigsurfxe=1'
        self.assertEqual(dk.switch_boot_args(cur, 'development'),
                         'keepsyms=1 debug=0x100 bigsurfxe=1 kcsuffix=development setpowerstate_panic=0')
        self.assertEqual(dk.switch_boot_args(cur + ' setpowerstate_panic=0', 'release'),
                         'keepsyms=1 debug=0x100 bigsurfxe=1 setpowerstate_panic=0')

    @unittest.skipUnless((REAL_KDK / 'System/Library/Kernels/kernel.kasan').exists(), 'real KDK not expanded')
    def test_real_kdk_companion(self):
        config = dk.make_config(base_config(), csr=0x87f)
        ok, report = dk.check_patches(config, REAL_KDK)
        self.assertTrue(ok, report)
        self.assertEqual([r for _, r in report['release']['patches']], [1, 0])
        self.assertEqual([r for _, r in report['development']['patches']], [0, 1])
        self.assertEqual([r for _, r in report['kasan']['patches']], [0, 1])


STUBS = {
    'sw_vers': 'echo 25G241',
    'uname': 'echo "Darwin Kernel Version 25.6.0 RELEASE_X86_64"',
    'csrutil': 'if [ "$1" = authenticated-root ]; then echo "Authenticated Root status: $ARV"; '
               'else echo "System Integrity Protection status: disabled."; fi',
    'sysctl': 'case "$2" in kern.osbuildconfig) echo "$BUILDCONFIG";; kern.bootargs) echo "$BOOTARGS";; esac',
    'diskutil': 'echo "   APFS Volume Group:         GROUP"',
    'mount': 'if [ $# -eq 0 ]; then echo "/dev/disk2s4s1 on / (apfs, sealed, local, read-only, journaled)"; '
             'else echo "mount $*" >> "$LOG"; mnt="${@: -1}"; cp -R "$LIVE"/. "$mnt"/; fi',
    'umount': 'echo "umount $*" >> "$LOG"',
    'ditto': 'echo "ditto $*" >> "$LOG"; mkdir -p "$(dirname "$2")"; cp "$1" "$2"',
    'bless': 'echo "bless $*" >> "$LOG"',
    'kmutil': 'echo "kmutil $*" >> "$LOG"; if [ "$1" = create ]; then while [ $# -gt 0 ]; do '
              'case "$1" in -B|-S) echo "kc $1" > "$2";; esac; shift; done; fi',
    'rm': 'echo "rm $*" >> "$LOG"; /bin/rm "$@"',
    'mkdir': 'echo "mkdir $*" >> "$LOG"; /bin/mkdir "$@"',
}


class SurfaceScriptTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.bin = self.tmp / 'bin'
        self.bin.mkdir()
        for name, body in STUBS.items():
            path = self.bin / name
            path.write_text('#!/bin/bash\n' + body + '\n')
            path.chmod(path.stat().st_mode | stat.S_IEXEC)
        self.kdk = self.tmp / 'kdk'
        (self.kdk / 'System/Library/Kernels').mkdir(parents=True)
        for v in ('development', 'kasan'):
            (self.kdk / f'System/Library/Kernels/kernel.{v}').write_text(f'kernel {v}\n')
        self.syskc = self.tmp / 'syskc'
        self.syskc.mkdir()
        (self.syskc / 'BootKernelExtensions.kc').write_text('release boot\n')
        (self.syskc / 'SystemKernelExtensions.kc').write_text('release sys\n')
        (self.syskc / 'BootKernelExtensions.kc.elides').write_text('com.apple.a com.apple.b\n')
        self.live = self.tmp / 'live'
        (self.live / 'System/Library/KernelCollections').mkdir(parents=True)
        (self.live / 'System/Library/Kernels').mkdir(parents=True)
        for kc in ('BootKernelExtensions.kc', 'SystemKernelExtensions.kc'):
            shutil.copy(self.syskc / kc, self.live / 'System/Library/KernelCollections' / kc)
        self.preboot = self.tmp / 'preboot'
        pkcs = self.preboot / 'GROUP/boot/System/Library/KernelCollections'
        pkcs.mkdir(parents=True)
        shutil.copy(self.syskc / 'BootKernelExtensions.kc', pkcs / 'BootKernelExtensions.kc')
        self.pkcs = pkcs
        self.mnt = self.tmp / 'mnt'
        self.log = self.tmp / 'log'
        self.log.write_text('')

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_script(self, *args, arv='disabled', buildconfig='release', bootargs='keepsyms=1'):
        env = {'PATH': f'{self.bin}:/usr/bin:/bin', 'BSDK_TEST': '1', 'BSDK_KDK': str(self.kdk),
               'BSDK_SCRATCH': str(self.tmp / 'scratch'), 'BSDK_MNT': str(self.mnt),
               'BSDK_PREBOOT': str(self.preboot), 'BSDK_SYSKC': str(self.syskc), 'LIVE': str(self.live),
               'LOG': str(self.log), 'ARV': arv, 'BUILDCONFIG': buildconfig, 'BOOTARGS': bootargs}
        return subprocess.run(['/bin/bash', str(SURFACE), *args], env=env, capture_output=True, text=True)

    def test_rejects_bad_variant(self):
        result = self.run_script('build', 'release')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('development or kasan', result.stderr)

    def test_build_dry_run_mutates_nothing(self):
        result = self.run_script('build', 'development')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.log.read_text(), '')
        self.assertIn('--elide-identifier com.apple.a', result.stdout)
        self.assertIn('-V development', result.stdout)

    def test_install_refuses_with_authenticated_root(self):
        self.assertEqual(self.run_script('build', 'kasan', '--execute').returncode, 0)
        result = self.run_script('install', 'kasan', '--execute', arv='enabled')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('authenticated root is enabled', result.stderr)
        self.assertNotIn('mount -o', self.log.read_text())

    def test_build_install_keeps_release_and_fills_preboot(self):
        self.assertEqual(self.run_script('build', 'development', '--execute').returncode, 0)
        result = self.run_script('install', 'development', '--execute')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        kcs = self.mnt / 'System/Library/KernelCollections'
        self.assertEqual((kcs / 'BootKernelExtensions.kc').read_text(), 'release boot\n')
        self.assertEqual((kcs / 'SystemKernelExtensions.kc').read_text(), 'release sys\n')
        self.assertTrue((kcs / 'BootKernelExtensions.kc.development').exists())
        self.assertTrue((self.mnt / 'System/Library/Kernels/kernel.development').exists())
        self.assertEqual((self.pkcs / 'BootKernelExtensions.kc').read_text(), 'release boot\n')
        self.assertTrue((self.pkcs / 'BootKernelExtensions.kc.development').exists())
        log = self.log.read_text()
        self.assertLess(log.index('mount -o nobrowse -t apfs /dev/disk2s4'), log.index('bless --mount'))
        self.assertIn('--create-snapshot', log)
        self.assertNotIn('ditto ' + str(self.tmp / 'scratch/development/BootKernelExtensions.kc ') , log)

    def test_revert_guards_and_order(self):
        result = self.run_script('revert', '--execute', buildconfig='development')
        self.assertNotEqual(result.returncode, 0)
        result = self.run_script('revert', '--execute', bootargs='keepsyms=1 kcsuffix=development')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.log.read_text(), '')
        result = self.run_script('revert', '--execute')
        self.assertEqual(result.returncode, 0, result.stderr)
        log = self.log.read_text()
        self.assertIn('--last-sealed-snapshot', log)
        self.assertLess(log.index('rm -f'), log.index('bless'))


if __name__ == '__main__':
    unittest.main()
