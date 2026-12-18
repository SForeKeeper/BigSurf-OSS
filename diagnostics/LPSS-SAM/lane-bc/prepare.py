#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage a reviewable candidate and captured rollback EFI; never installs either."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import shutil


def hashes(root):
    files = {}
    for path in sorted(root.rglob('*')):
        if path.is_symlink():
            raise ValueError('symlink is not allowed: ' + str(path))
        if path.is_file():
            files[str(path.relative_to(root))] = hashlib.sha256(path.read_bytes()).hexdigest()
    return files


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--baseline-efi', type=Path, required=True, help='previously captured EFI directory, not a mounted live ESP')
    p.add_argument('--candidate-efi', type=Path, required=True, help='complete prepared candidate EFI directory')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--verify', action='store_true', help='verify an existing package against its frozen manifest')
    args = p.parse_args()
    out = args.output.resolve()
    if args.verify:
        manifest = json.loads((out/'manifest.json').read_text())
        for name in ('candidate', 'rollback'):
            if hashes(out/name) != manifest[name]:
                raise SystemExit(name + ' hash mismatch')
        print('PASS: candidate and rollback bytes match manifest')
        return
    if out.exists():
        p.error('output must not exist')
    trees = {'candidate': args.candidate_efi.resolve(), 'rollback': args.baseline_efi.resolve()}
    snapshots = {}
    for name, root in trees.items():
        if str(root).startswith('/Volumes/') or root == Path('/EFI'):
            p.error('use an offline captured copy, never live EFI')
        if root == out or root in out.parents or out in root.parents:
            p.error('output and inputs must be separate')
        snapshots[name] = hashes(root)
        config = plistlib.loads((root/'OC/config.plist').read_bytes())
        bundles = {}
        for info in (root/'OC/Kexts').rglob('Info.plist'):
            data = plistlib.loads(info.read_bytes())
            bundles[info.parent.parent.relative_to(root/'OC/Kexts').as_posix()] = data
        enabled = set()
        for entry in config['Kernel']['Add']:
            if not entry['Enabled']:
                continue
            bundle = entry['BundlePath']
            for value in (bundle, entry['ExecutablePath'], entry['PlistPath']):
                if Path(value).is_absolute() or '..' in Path(value).parts:
                    p.error(name + ': unsafe bundle path')
            if bundle not in bundles:
                p.error(name + ': enabled bundle missing: ' + bundle)
            enabled.add(bundles[bundle].get('CFBundleIdentifier'))
            for field in ('ExecutablePath', 'PlistPath'):
                if entry[field] and not (root/'OC/Kexts'/bundle/entry[field]).is_file():
                    p.error(name + ': missing ' + field + ': ' + bundle)
        for bundle, data in bundles.items():
            if data.get('CFBundleIdentifier') not in enabled:
                continue
            for dependency in data.get('OSBundleLibraries', {}):
                if not dependency.startswith('com.apple.') and dependency not in enabled:
                    p.error(name + ': disabled/missing dependency ' + dependency + ' for ' + bundle)
    out.mkdir(parents=True)
    for name, root in trees.items():
        shutil.copytree(root, out/name)
        if hashes(out/name) != snapshots[name] or hashes(root) != snapshots[name]:
            raise SystemExit('input changed while copying: ' + name)
    (out/'manifest.json').write_text(json.dumps(snapshots, indent=2, sort_keys=True)+'\n')
    print('PASS: frozen candidate, captured rollback and enabled dependency preflight; no installation performed')

if __name__ == '__main__':
    main()
