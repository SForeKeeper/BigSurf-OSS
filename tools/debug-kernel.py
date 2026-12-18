#!/usr/bin/env python3
"""Offline checks and kit generation for booting the KDK development/KASan kernel.

Run with python3 -I.
Nothing here touches the Surface: it reads the expanded 25G241 KDK and an
OpenCore config.plist, and writes a kit directory for tools/surface.py.

Commands:
  kdk       check the KDK: x86_64 kernels, version strings, dSYM UUIDs, kexts
  patches   simulate the config's kernel patches and kernel quirks on the
            release, development and KASan kernels (exit 1 if a variant misses one)
  make-kit  derive a debug-kernel kit from a config: add a variant-proof XCPM
            patch, csr-active-config with CSR_ALLOW_UNAUTHENTICATED_ROOT,
            PollAppleHotKeys (CMD+K = kcsuffix=release) and optional picker entries
  boot-args print a boot-args value with kcsuffix switched (release drops it)

The patch simulation follows OpenCore's PatcherApplyGenericPatch
(Library/OcAppleKernelLib/KextPatcher.c at refs.lock's opencorepkg commit):
search from the Base symbol (or the image start) to Limit bytes (0 = to the end),
masked compare, Skip matches, replace up to Count (0 = all), success if >= 1.
"""
import argparse
import copy
import json
import pathlib
import plistlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_KDK = ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload'
VARIANTS = ('release', 'development', 'kasan')
KERNEL_FILE = {'release': 'kernel', 'development': 'kernel.development', 'kasan': 'kernel.kasan'}
APPLE_NVRAM = '7C436110-AB2A-4BBB-A880-FE41995C9F82'
CSR_UNAUTHENTICATED_ROOT = 0x800
# Debug boot-args that are harmless on the release kernel (the parse sits under
# DEBUG || DEVELOPMENT in IOServicePM.cpp), so they may stay set after a revert.
DEBUG_ARGS = ('setpowerstate_panic=0',)

# The ESP's own XCPM patch (25G241 release bytes) and its variant-proof companion:
# same instruction pair (cmp r12d, 0x69; ja rel32 -> nop; jmp rel32), rel32 kept
# from the image so it fits release, development and KASan alike.
XCPM_FIND = bytes.fromhex('4183fc690f87e8000000')
XCPM_COMPANION = {
    'Arch': 'x86_64', 'Base': '_xcpm_bootstrap',
    'Comment': 'Disable XCPM, variant-proof (rel32 masked) for kernel.development/kernel.kasan, 25G241',
    'Count': 1, 'Enabled': True,
    'Find': bytes.fromhex('4183fc690f8700000000'), 'Mask': bytes.fromhex('ffffffffffff00000000'),
    'Replace': bytes.fromhex('4183fc6990e900000000'), 'ReplaceMask': bytes.fromhex('ffffffffffff00000000'),
    'Identifier': 'kernel', 'Limit': 2048, 'MaxKernel': '25.6.99', 'MinKernel': '25.6.0', 'Skip': 0,
}

# OpenCore built-in kernel quirk patches (CommonPatches.c, CpuidPatches.c), in
# the order OpenCore tries them; a quirk passes if any alternative applies.
QUIRKS = {
    'AppleXcpmCfgLock': {'symbols': ['_xcpm_core_scope_msrs'], 'alternatives': [
        dict(name='XcpmCfgLockRel', base='_xcpm_idle', find='b9e20000000f30', replace='b9e20000009090', count=2, limit=4096),
        dict(name='XcpmCfgLockDbg', base='_xcpm_cst_control_evaluate', find='bfe2000000e8', replace='eb08909090e8', count=2, limit=4096)]},
    'PanicNoKextDump': {'symbols': ['__ZN6OSKext19printKextPanicListsEPFiPKczE'], 'alternatives': []},
    'PowerTimeoutKernelPanic': {'symbols': [], 'alternatives': [
        dict(name='PowerStateTimeoutInline', base='__ZN9IOService12ackTimerTickEv', find='8000016f75008000026d7500',
             mask='ff00ffffff00ff00ffffff00', replace='8000016e75008000026d7500',
             rmask='ff00ffffff00ff00ffffff00', count=1, limit=4096),
        dict(name='PowerStateTimeoutMaster', base=None, find='636f6d2e6170706c6500', replace='6e6f742e6170706c6500', count=1, limit=0)]},
    'ProvideCurrentCpuInfo': {'symbols': ['_tsc_init', '_tmrCvt', '_busFreq', '_busFCvtt2n', '_busFCvtn2t', '_tscFreq',
                                          '_tscFCvtt2n', '_tscFCvtn2t', '_tscGranularity', '_bus2tsc'],
                              'alternatives': [dict(name='CoreCountMSR35h', base='_cpuid_set_info', find='b9350000000f32',
                                                    replace='b80000000031d2', count=2, limit=0)]},
}


class MachO:
    """Just enough of a thin (or fat, x86_64 slice) 64-bit Mach-O for patching."""

    def __init__(self, data):
        if struct.unpack_from('>I', data, 0)[0] == 0xcafebabe:
            data = self._x86_slice(data)
        magic, cputype, _, _, ncmds, _, _, _ = struct.unpack_from('<IiiIIIII', data, 0)
        if magic != 0xfeedfacf:
            raise ValueError('not a 64-bit Mach-O')
        if cputype != 0x01000007:
            raise ValueError('not x86_64')
        self.data = bytearray(data)
        self.segments, self.symbols = [], {}
        offset, symtab = 32, None
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', data, offset)
            if cmd == 0x19:
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, offset + 24)
                self.segments.append((vmaddr, fileoff, filesize))
            elif cmd == 0x2:
                symtab = struct.unpack_from('<IIII', data, offset + 8)
            offset += size
        if symtab:
            symoff, nsyms, stroff, _ = symtab
            for i in range(nsyms):
                strx, ntype, _, _, value = struct.unpack_from('<IBBHQ', data, symoff + 16 * i)
                if ntype & 0x0e == 0x0e and strx:
                    end = data.index(b'\0', stroff + strx)
                    self.symbols.setdefault(data[stroff + strx:end].decode('ascii', 'replace'), value)

    @staticmethod
    def _x86_slice(data):
        for i in range(struct.unpack_from('>I', data, 4)[0]):
            cputype, _, offset, size, _ = struct.unpack_from('>iiIII', data, 8 + 20 * i)
            if cputype == 0x01000007:
                return data[offset:offset + size]
        raise ValueError('fat file without x86_64')

    def file_offset(self, symbol):
        address = self.symbols.get(symbol)
        if address is None:
            return None
        for vmaddr, fileoff, filesize in self.segments:
            if vmaddr <= address < vmaddr + filesize:
                return fileoff + address - vmaddr
        return None

    def version(self):
        match = re.search(rb'Darwin Kernel Version (\d+)\.(\d+)\.(\d+)', self.data)
        return tuple(int(x) for x in match.groups()) if match else None

    def version_string(self):
        match = re.search(rb'Darwin Kernel Version [^\0]*', self.data)
        return match.group().decode() if match else None


def apply_patch(image, find, replace, mask=None, rmask=None, base=None, count=0, skip=0, limit=0):
    """OpenCore generic patch; returns the replacement count (or None if Base is missing)."""
    start = 0
    if base:
        start = image.file_offset(base)
        if start is None:
            return None
    end = len(image.data) if not limit else min(len(image.data), start + limit)
    mask = mask or b'\xff' * len(find)
    want = bytes(f & m for f, m in zip(find, mask))
    anchor = 0
    while anchor < len(mask) and mask[anchor] == 0xff:
        anchor += 1
    done, i = 0, start
    while i + len(find) <= end:
        if anchor:
            i = image.data.find(find[:anchor], i, end)
            if i < 0 or i + len(find) > end:
                break
        window = image.data[i:i + len(find)]
        if bytes(w & m for w, m in zip(window, mask)) == want:
            if skip:
                skip -= 1
            else:
                for j, r in enumerate(replace):
                    keep = rmask[j] if rmask else 0xff
                    image.data[i + j] = (window[j] & ~keep & 0xff) | (r & keep)
                done += 1
                if count and done >= count:
                    break
            i += len(find)
            continue
        i += 1
    return done


def parse_version(text, default):
    if not text:
        return default
    parts = [int(x) for x in text.split('.')] + [0, 0]
    return tuple(parts[:3])


def user_patches(config):
    return [p for p in config.get('Kernel', {}).get('Patch', [])
            if p.get('Enabled') and p.get('Identifier') in ('kernel', 'com.apple.kernel')
            and p.get('Arch', 'Any') in ('Any', 'x86_64')]


def run_user_patches(image, patches):
    version = image.version()
    results = []
    for p in patches:
        lo, hi = parse_version(p.get('MinKernel'), (0, 0, 0)), parse_version(p.get('MaxKernel'), (999, 99, 99))
        if version and not lo <= version <= hi:
            results.append((p.get('Comment', ''), 'version-skip'))
            continue
        n = apply_patch(image, p['Find'], p['Replace'], p.get('Mask') or None, p.get('ReplaceMask') or None,
                        p.get('Base') or None, p.get('Count', 0), p.get('Skip', 0), p.get('Limit', 0))
        results.append((p.get('Comment', ''), 'base-missing' if n is None else n))
    return results


def run_quirks(image, config):
    enabled = config.get('Kernel', {}).get('Quirks', {})
    report = {}
    for quirk, spec in QUIRKS.items():
        if not enabled.get(quirk):
            continue
        missing = [s for s in spec['symbols'] if s not in image.symbols]
        applied = None
        for alt in spec['alternatives']:
            n = apply_patch(image, bytes.fromhex(alt['find']), bytes.fromhex(alt['replace']),
                            bytes.fromhex(alt['mask']) if alt.get('mask') else None,
                            bytes.fromhex(alt['rmask']) if alt.get('rmask') else None,
                            alt['base'], alt['count'], 0, alt['limit'])
            if n:
                applied = f"{alt['name']} x{n}"
                break
        ok = not missing and (applied is not None or not spec['alternatives'])
        report[quirk] = {'ok': ok, 'missing_symbols': missing, 'applied': applied}
    return report


def load_kernel(kdk, variant):
    path = pathlib.Path(kdk) / 'System/Library/Kernels' / KERNEL_FILE[variant]
    return MachO(path.read_bytes())


def check_patches(config, kdk, variants=VARIANTS):
    """Returns (ok, report). A user patch that applies on release must apply on each variant."""
    report, ok = {}, True
    release_hits = None
    for variant in variants:
        image = load_kernel(kdk, variant)
        users = run_user_patches(image, user_patches(config))
        quirks = run_quirks(image, config)
        report[variant] = {'version': image.version_string(), 'patches': users, 'quirks': quirks}
        if variant == 'release':
            release_hits = [isinstance(r, int) and r > 0 for _, r in users]
    # A patch counts as covered on a variant if it, or a later patch with the same
    # Base (the companion), applied there.
    for variant in variants:
        if variant == 'release':
            continue
        users = report[variant]['patches']
        patches = user_patches(config)
        for i, (comment, result) in enumerate(users):
            if release_hits and release_hits[i] and not (isinstance(result, int) and result > 0):
                base = patches[i].get('Base')
                covered = any(isinstance(r, int) and r > 0 and patches[j].get('Base') == base
                              for j, (_, r) in enumerate(users) if j != i)
                if not covered:
                    ok = False
                    report[variant].setdefault('uncovered', []).append(comment)
        for quirk, q in report[variant]['quirks'].items():
            if not q['ok'] and report.get('release', {}).get('quirks', {}).get(quirk, {}).get('ok', True):
                report[variant].setdefault('quirk_regressions', []).append(quirk)
    return ok, report


def patched_release_bytes(config, kdk):
    image = load_kernel(kdk, 'release')
    run_user_patches(image, user_patches(config))
    return bytes(image.data)


def make_config(base, csr=None, entries=None, hotkeys=True):
    config = copy.deepcopy(base)
    kernel = config.setdefault('Kernel', {})
    patches = kernel.setdefault('Patch', [])
    has_xcpm = any(p.get('Find') == XCPM_FIND for p in patches)
    has_companion = any(p.get('Comment') == XCPM_COMPANION['Comment'] for p in patches)
    if has_xcpm and not has_companion:
        index = next(i for i, p in enumerate(patches) if p.get('Find') == XCPM_FIND)
        patches.insert(index + 1, dict(XCPM_COMPANION))
    nvram = config.setdefault('NVRAM', {})
    if csr is not None:
        nvram.setdefault('Add', {}).setdefault(APPLE_NVRAM, {})['csr-active-config'] = struct.pack('<I', csr)
        delete = nvram.setdefault('Delete', {}).setdefault(APPLE_NVRAM, [])
        if 'csr-active-config' not in delete:
            delete.append('csr-active-config')
    if hotkeys:
        config.setdefault('Misc', {}).setdefault('Boot', {})['PollAppleHotKeys'] = True
    for entry in entries or []:
        config.setdefault('Misc', {}).setdefault('Entries', []).append(entry)
    return config


def picker_entry(name, device_path, arguments):
    if not device_path.endswith('boot.efi'):
        device_path = device_path.rstrip('\\') + '\\boot.efi'
    return {'Arguments': arguments, 'Auxiliary': False, 'Comment': f'BigSurf debug kernel: {name}',
            'Enabled': True, 'Flavour': 'Apple', 'Name': name, 'Path': device_path, 'TextMode': False}


def switch_boot_args(current, variant):
    args = [a for a in current.split() if not a.startswith('kcsuffix=')]
    if variant != 'release':
        args.append(f'kcsuffix={variant}')
        args += [a for a in DEBUG_ARGS if a not in args]
    return ' '.join(args)


def check_kdk(kdk, uname=None):
    kdk = pathlib.Path(kdk)
    results = []

    def check(name, passed, details=''):
        results.append({'check': name, 'pass': bool(passed), 'details': details})

    version = plistlib.loads((kdk / 'System/Library/CoreServices/SystemVersion.plist').read_bytes())
    check('KDK build', version.get('ProductBuildVersion'), f"{version.get('ProductVersion')} {version.get('ProductBuildVersion')}")
    for variant in VARIANTS:
        path = kdk / 'System/Library/Kernels' / KERNEL_FILE[variant]
        try:
            image = MachO(path.read_bytes())
        except (OSError, ValueError) as error:
            check(f'{variant} kernel', False, str(error))
            continue
        text = image.version_string() or ''
        tag = {'release': 'RELEASE_X86_64', 'development': 'DEVELOPMENT_X86_64', 'kasan': 'KASAN_X86_64'}[variant]
        check(f'{variant} kernel', tag in text, text)
        if variant == 'release' and uname:
            check('release kernel matches the Surface uname -v', uname.strip() == text.replace('@(#)VERSION: ', '').strip()
                  or uname.strip() in text, uname.strip())
    for dsym, variant in (('kernel.dSYM', 'release'), ('kernel.development.dSYM', 'development'), ('kernel.kasan.dSYM', 'kasan')):
        check(f'{dsym} present', (kdk / 'System/Library/Kernels' / dsym).exists(),
              'absent: symbolicate with keepsyms=1 and the kernel itself' if not (kdk / 'System/Library/Kernels' / dsym).exists() else '')
    ext = kdk / 'System/Library/Extensions'
    kexts = list(ext.glob('*.kext'))
    exes = [p for p in ext.glob('**/Contents/MacOS/*') if p.is_file()]
    check('KDK kexts with executables (kmutil needs them on macOS 13+)', len(kexts) > 100 and len(exes) > 100,
          f'{len(kexts)} top-level kexts, {len(exes)} executables')
    for suffix in ('development', 'kasan'):
        found = sorted(p.parent.parent.parent.name for p in ext.glob(f'**/Contents/MacOS/*_{suffix}'))
        check(f'{suffix} kext variants', True, ', '.join(found) or 'none (release executables are used)')
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    k = sub.add_parser('kdk')
    k.add_argument('--kdk', default=str(DEFAULT_KDK))
    k.add_argument('--uname', help='the Surface uname -v of the release kernel')
    p = sub.add_parser('patches')
    p.add_argument('--config', required=True)
    p.add_argument('--kdk', default=str(DEFAULT_KDK))
    m = sub.add_parser('make-kit')
    m.add_argument('--base', required=True, help='the config.plist now on the ESP (surface.py pull)')
    m.add_argument('--out', required=True)
    m.add_argument('--kdk', default=str(DEFAULT_KDK))
    m.add_argument('--name', default='debug-kernel-001')
    m.add_argument('--holder', default='D')
    m.add_argument('--csr', default='0x87f', help="csr-active-config to set ('keep' leaves NVRAM alone)")
    m.add_argument('--entry-dp', help='device path of the macOS boot.efi from the OpenCore log; adds picker entries')
    m.add_argument('--no-hotkeys', action='store_true')
    b = sub.add_parser('boot-args')
    b.add_argument('current')
    b.add_argument('variant', choices=VARIANTS)
    args = parser.parse_args()

    if args.command == 'kdk':
        results = check_kdk(args.kdk, args.uname)
        print(json.dumps(results, indent=1))
        sys.exit(0 if all(r['pass'] for r in results) else 1)
    if args.command == 'patches':
        config = plistlib.loads(pathlib.Path(args.config).read_bytes())
        ok, report = check_patches(config, args.kdk)
        print(json.dumps(report, indent=1, default=str))
        sys.exit(0 if ok else 1)
    if args.command == 'boot-args':
        print(switch_boot_args(args.current, args.variant))
        return
    base = plistlib.loads(pathlib.Path(args.base).read_bytes())
    csr = None if args.csr == 'keep' else int(args.csr, 0)
    if csr is not None and not csr & CSR_UNAUTHENTICATED_ROOT:
        sys.exit('debug-kernel: --csr must include CSR_ALLOW_UNAUTHENTICATED_ROOT (0x800) or be keep')
    entries = []
    if args.entry_dp:
        entries = [picker_entry('TAHOE DEVELOPMENT', args.entry_dp, 'kcsuffix=development setpowerstate_panic=0'),
                   picker_entry('TAHOE KASAN', args.entry_dp, 'kcsuffix=kasan setpowerstate_panic=0')]
    config = make_config(base, csr, entries, not args.no_hotkeys)
    ok, report = check_patches(config, args.kdk)
    if not ok:
        print(json.dumps(report, indent=1, default=str))
        sys.exit('debug-kernel: a kernel patch does not apply to a variant kernel; kit not written')
    if patched_release_bytes(config, args.kdk) != patched_release_bytes(base, args.kdk):
        sys.exit('debug-kernel: the kit would change the patched release kernel; kit not written')
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=False)
    (out / 'config.plist').write_bytes(plistlib.dumps(config))
    meta = {
        'name': args.name, 'holder': args.holder, 'risk': 'attended',
        'description': 'Debug-kernel prerequisites on top of the current ESP config: variant-proof XCPM patch '
                       '(release bytes unchanged), csr-active-config %s with NVRAM Delete, PollAppleHotKeys '
                       '(CMD+K boots kcsuffix=release)%s. No kext changes.' % (
                           'unchanged' if csr is None else hex(csr), ', picker entries TAHOE DEVELOPMENT/KASAN' if entries else ''),
        'expect': ['Release boot unchanged: same KCs, kexts and patched kernel bytes',
                   'csrutil authenticated-root status: disabled' if csr is not None else 'csr unchanged',
                   'Desktop, Type Cover, WiFi and Bluetooth as in the base kit'],
        'rollback': 'python3 -I tools/surface.py install <the previous kit> (or restore); keep csr 0x800 while booted from an unsealed snapshot',
        'base_config_patches': [c for c, _ in run_user_patches(load_kernel(args.kdk, 'release'), user_patches(base))],
    }
    (out / 'kit.json').write_text(json.dumps(meta, indent=2) + '\n')
    print(json.dumps(report, indent=1, default=str))
    print(f'kit written to {out}')


if __name__ == '__main__':
    main()
