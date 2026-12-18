#!/usr/bin/env python3
"""Create a separate probe-only EFI with one BE201 diagnostic. Never install it."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess

NAMES = ('BE201WiFi', 'BE201Bluetooth')


def prepare(baseline, kext, output, validator):
    baseline, kext, output, validator = (Path(p).resolve() for p in (baseline, kext, output, validator))
    if output.exists() or output.is_relative_to(baseline) or output.is_relative_to(kext):
        raise ValueError('Output must be new and outside the input trees')
    for tree in (baseline, kext):
        if not tree.is_dir() or any(p.is_symlink() for p in tree.rglob('*')):
            raise ValueError('Inputs must be directories without symlinks')
    info = plistlib.loads((kext / 'Contents/Info.plist').read_bytes())
    name = info['CFBundleExecutable']
    if name not in NAMES or info['CFBundleIdentifier'] != 'org.bigsurf.' + name:
        raise ValueError('Unexpected BE201 bundle identity')
    binary = kext / 'Contents/MacOS' / name
    header = binary.read_bytes()[:32]
    if len(header) != 32:
        raise ValueError('Truncated Mach-O header')
    magic, cpu, _, kind = struct.unpack('<4I', header[:16])
    if (magic, cpu, kind) != (0xfeedfacf, 0x01000007, 11):
        raise ValueError('Expected thin x86_64 kext Mach-O')
    config = plistlib.loads((baseline / 'OC/config.plist').read_bytes())
    entries = config['Kernel']['Add']
    if any('BE201' in entry.get('BundlePath', '') for entry in entries):
        raise ValueError('Baseline already contains a BE201 entry')
    # Never silently carry active experimental boot arguments into a probe image.
    for values in config.get('NVRAM', {}).get('Add', {}).values():
        args = values.get('boot-args', '')
        if isinstance(args, str) and any(word.startswith(('bigsurf-wifi', 'bigsurf-bt', 'be201bt')) for word in args.split()):
            raise ValueError('Remove existing BE201 boot arguments from baseline first')
    entries.append(dict(Arch='x86_64', BundlePath=name + '.kext', Comment='BE201 probe; hardware unverified',
                        Enabled=True, ExecutablePath='Contents/MacOS/' + name, PlistPath='Contents/Info.plist',
                        MinKernel='25.0.0', MaxKernel='25.99.99'))
    shutil.copytree(baseline, output)
    shutil.copytree(kext, output / 'OC/Kexts' / (name + '.kext'))
    (output / 'OC/config.plist').write_bytes(plistlib.dumps(config))
    subprocess.run([str(validator), str(output / 'OC/config.plist')], check=True)
    evidence = {'baseline': str(baseline), 'baseline_config_sha256': hashlib.sha256((baseline / 'OC/config.plist').read_bytes()).hexdigest(),
                'kext_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(), 'active_stage_enabled': False,
                'kext_info_sha256': hashlib.sha256((kext / 'Contents/Info.plist').read_bytes()).hexdigest(),
                'note': 'Existing machine NVRAM boot-args must also be checked before boot.'}
    (output / 'be201-preparation.json').write_text(json.dumps(evidence, indent=2) + '\n')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for arg in ('baseline-efi', 'built-kext', 'output', 'ocvalidate'):
        p.add_argument('--' + arg, required=True, type=Path)
    a = p.parse_args()
    prepare(a.baseline_efi, a.built_kext, a.output, a.ocvalidate)


if __name__ == '__main__':
    main()
