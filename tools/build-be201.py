#!/usr/bin/env python3
"""Build isolated x86_64 BE201 diagnostic kexts; never sign, install or load them.

Takes any developer directory (full Xcode or the Command Line Tools) meeting config/toolchain.json
(tools/toolchain.py; #864 Repo R5b); the build records its facts under "toolchain" in <target>-build.json.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import plistlib
import shutil
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parent.parent
SDK = ROOT / 'build/package-diag-deps/MacKernelSDK'
ARCHIVE = ROOT / 'downloads/package-diag-mksdk-archive/MacKernelSDK.tar.gz'
SDK_HASH = '93cfb6658f94b8e71fe2b11cd56d82d94132b9d883d8d8cf7546edde9035402c'
FIRMWARE_COMMIT = 'a2dcb924f0897368b0b4f305cbf9808cdda90ce0'
FIRMWARE = {
    'WiFi': {'FirmwareImage': 'intel/iwlwifi/iwlwifi-bz-b0-fm-c0-c107.ucode',
             'PNVMImage': 'intel/iwlwifi/iwlwifi-bz-b0-fm-c0.pnvm'},
    'Bluetooth': {'IMLFirmware': 'intel/ibt-0190-0291-iml.sfi',
                  'PCIFirmware': 'intel/ibt-0190-0291-pci.sfi',
                  'DDCFirmware': 'intel/ibt-0190-0291-pci.ddc'}}


def pinned_firmware_file(relative):
    # Read immutable Git blobs as data. No reference code is compiled or executed.
    return subprocess.check_output(['git', '-C', str(ROOT / 'refs/linux-firmware'),
                                    'show', FIRMWARE_COMMIT + ':' + relative])


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify_sdk():
    if not ARCHIVE.is_file() or digest(ARCHIVE) != SDK_HASH:
        raise SystemExit('Missing or changed pinned MacKernelSDK archive')
    # Verify staged files against the pinned archive without extracting or executing it.
    with tarfile.open(ARCHIVE) as archive:
        for member in archive.getmembers():
            relative = Path(*Path(member.name).parts[1:])
            if not member.isfile() or not relative.parts or relative.parts[0] not in ('Headers', 'Library'):
                continue
            if '..' in relative.parts:
                raise SystemExit('Invalid SDK archive path')
            staged = SDK / relative
            if not staged.is_file() or staged.is_symlink() or staged.read_bytes() != archive.extractfile(member).read():
                raise SystemExit(f'Staged SDK differs from pinned archive: {relative}')


def load_toolchain():
    """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; R5b, #864)."""
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', ROOT / 'tools/toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--target', choices=('wifi', 'bluetooth', 'all'), default='all')
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('--include-firmware', action='store_true', help='Embed pinned firmware data and notices; active boot flags remain off')
    p.add_argument('--wifi-core', choices=('107', '101'), default='107',
                   help='Wi-Fi firmware core: c107 (Linux v7.3 baseline) or c101 (what Linux booted on this Surface)')
    p.add_argument('--developer-dir',
                   help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json')
    a = p.parse_args()
    verify_sdk()
    env, sdkroot, toolchain = load_toolchain().require(p, a.developer_dir)
    a.output.mkdir(parents=True, exist_ok=False)
    targets = ('WiFi', 'Bluetooth') if a.target == 'all' else (('WiFi' if a.target == 'wifi' else 'Bluetooth'),)
    for target in targets:
        source = ROOT / 'diagnostics' / ('BE201' + target)
        info = plistlib.loads((source / 'Info.plist').read_bytes())
        executable = info['CFBundleExecutable']
        bundle = a.output / (executable + '.kext') / 'Contents'
        (bundle / 'MacOS').mkdir(parents=True)
        objects = a.output / (target + '-objects')
        objects.mkdir()
        flags = ['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdkroot,
                 '-std=gnu++14', '-mkernel', '-fapple-kext', '-fno-rtti', '-fno-exceptions',
                 '-mno-red-zone', '-mcmodel=kernel', '-mno-sse', '-mno-sse2', '-mno-mmx',
                 '-msoft-float', '-fno-vectorize', '-fno-slp-vectorize', '-fno-builtin',
                 '-fno-stack-protector', '-fno-asynchronous-unwind-tables', '-nostdlib',
                 '-O2', '-gline-tables-only', '-Wall', '-Wextra', '-Wno-unused-parameter',
                 '-Wno-deprecated-register', '-DKERNEL', '-D_KERNEL', '-D__APPLE__', '-D__MACH__',
                 '-I', str(SDK / 'Headers'), '-I', str(source)]
        built = []
        for cpp in sorted(source.glob('*.cpp')):
            obj = objects / (cpp.stem + '.o')
            subprocess.run(flags + ['-c', str(cpp), '-o', str(obj)], env=env, check=True)
            built.append(str(obj))
        if not built:
            raise SystemExit(f'No source in {source}')
        binary = bundle / 'MacOS' / executable
        subprocess.run(['xcrun', 'clang++', '-target', 'x86_64-apple-macos11.0', '-isysroot', sdkroot,
                        '-nostdlib', '-Wl,-kext', '-Wl,-static', '-Wl,-undefined,dynamic_lookup',
                        *built, str(SDK / 'Library/x86_64/libkmod.a'), '-o', str(binary)], env=env, check=True)
        # -undefined dynamic_lookup hides a missing kmod entry point; OpenCore then
        # relocates the null pointer to the kext base and the kernel jumps there.
        undefined = subprocess.check_output(['xcrun', 'nm', '-u', str(binary)], env=env, text=True).split()
        for entry in (executable + '_kern_start', executable + '_kern_stop'):
            if '_' + entry in undefined:
                raise SystemExit(f'{executable}: kmod entry point {entry} is undefined')
        firmware_hashes = {}
        if a.include_firmware:
            personality = info['IOKitPersonalities']['BE201' + target]
            for key, relative in FIRMWARE[target].items():
                if target == 'WiFi' and key == 'FirmwareImage':
                    relative = relative.replace('-c107.', '-c' + a.wifi_core + '.')
                    personality['FirmwareName'] = Path(relative).name
                payload = pinned_firmware_file(relative)
                personality[key] = payload
                firmware_hashes[relative] = hashlib.sha256(payload).hexdigest()
            if target == 'Bluetooth':
                # Exact-Surface diagnostic profile observed in surface-01/dmesg:964.
                # Driver must verify PCI subsystem/revision and returned controller TLVs.
                personality['DSBREnable'] = 1
                personality['DSBRValue'] = 15
                personality['DSBRSource'] = 'surface-01 Linux capture, dmesg line 964'
            notices = bundle / 'Resources'
            notices.mkdir()
            licence = 'LICENCE.iwlwifi_firmware' if target == 'WiFi' else 'LICENCE.ibt_firmware'
            (notices / licence).write_bytes(pinned_firmware_file('LICENSES/' + licence))
            (notices / 'firmware-provenance.json').write_text(json.dumps({'commit': FIRMWARE_COMMIT, 'sha256': firmware_hashes}, indent=2) + '\n')
        (bundle / 'Info.plist').write_bytes(plistlib.dumps(info))
        subprocess.run(['plutil', '-lint', str(bundle / 'Info.plist')], check=True)
        subprocess.run(['lipo', str(binary), '-verify_arch', 'x86_64'], check=True)
        manifest = {'toolchain': toolchain, 'sdk': sdkroot, 'sdk_archive_sha256': SDK_HASH,
                    'builder_sha256': digest(Path(__file__).resolve()),
                    'binary_sha256': digest(binary), 'hardware_tested': False,
                    'info_plist_sha256': digest(bundle / 'Info.plist'), 'firmware_sha256': firmware_hashes,
                    'inputs': {str(f.relative_to(ROOT)): digest(f) for f in sorted(source.rglob('*')) if f.is_file()}}
        (a.output / (target + '-build.json')).write_text(json.dumps(manifest, indent=2) + '\n')
        print(binary.parent.parent.parent)


if __name__ == '__main__':
    main()
