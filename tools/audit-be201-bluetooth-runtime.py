#!/usr/bin/env python3
"""Audit built Bluetooth bundles against KDK exports without installing/loading them."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--kdk', type=Path, default=ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    env = dict(os.environ, DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer')
    manifest = json.loads((args.build / 'build.json').read_text())
    errors = []
    report = {'hardware_tested': False, 'native_lifecycle_executed': False,
              'audit_sha256': digest(Path(__file__).resolve()),
              'build_manifest_sha256': digest(args.build / 'build.json'),
              'providers': {}, 'bundles': {}, 'errors': errors}

    def symbols(path, flags):
        return set(subprocess.check_output(['xcrun', 'nm', '-arch', 'x86_64', flags, str(path)],
                                          env=env, text=True, stderr=subprocess.PIPE).splitlines())

    for relative, expected in manifest['inputs'].items():
        path = ROOT / relative
        if not path.is_file() or digest(path) != expected:
            errors.append('Source differs from built input: ' + relative)
    providers = {}
    # KPI pseudoextensions advertise exports using undefined/indirect symbols.
    # For real kexts only defined symbols can satisfy an import.
    for name in ('IOKit', 'BSDKernel', 'Libkern', 'Mach', 'Unsupported', 'Private'):
        bundle = args.kdk / ('System/Library/Extensions/System.kext/PlugIns/' + name + '.kext')
        info = plistlib.loads((bundle / 'Info.plist').read_bytes())
        providers[info['CFBundleIdentifier']] = (bundle / name, info, True)
    for name in ('IOPCIFamily', 'AppleConvergedPCI'):
        bundle = args.kdk / ('System/Library/Extensions/' + name + '.kext/Contents')
        info = plistlib.loads((bundle / 'Info.plist').read_bytes())
        providers[info['CFBundleIdentifier']] = (bundle / 'MacOS' / name, info, False)
    candidates = {}
    for name, evidence in manifest['bundles'].items():
        contents = args.build / (name + '.kext/Contents')
        info = plistlib.loads((contents / 'Info.plist').read_bytes())
        binary = contents / 'MacOS' / info['CFBundleExecutable']
        if digest(binary) != evidence['binary_sha256']:
            errors.append('Binary differs from build manifest: ' + name)
        if info['OSBundleLibraries'] != evidence['dependencies']:
            errors.append('Dependencies differ from build manifest: ' + name)
        subprocess.run(['xcrun', 'lipo', str(binary), '-verify_arch', 'x86_64'], env=env, check=True)
        providers[info['CFBundleIdentifier']] = (binary, info, False)
        candidates[name] = (binary, info)
    kernel = args.kdk / 'System/Library/Kernels/kernel'
    kernel_exports = symbols(kernel, '-gUj')
    report['kernel_sha256'] = digest(kernel)
    exports = {}
    for identifier, (binary, info, pseudo) in providers.items():
        exports[identifier] = symbols(binary, '-gj' if pseudo else '-gUj')
        report['providers'][identifier] = {'path': str(binary), 'sha256': digest(binary),
            'version': info['CFBundleVersion'], 'compatible': info.get('OSBundleCompatibleVersion'),
            'symbolset': pseudo, 'export_count': len(exports[identifier])}
    for name, (binary, info) in candidates.items():
        imports = symbols(binary, '-uj')
        resolution = {symbol: sorted(identifier for identifier in info['OSBundleLibraries']
                                    if symbol in exports.get(identifier, set())) for symbol in imports}
        missing = sorted(symbol for symbol, origins in resolution.items() if not origins)
        missing_backing = sorted(symbol for symbol, origins in resolution.items()
                                 if origins and all(origin.startswith('com.apple.kpi.') for origin in origins)
                                 and symbol not in kernel_exports)
        if missing or missing_backing:
            errors.append('Unresolved declared interface or kernel backing: ' + name)
        if name == 'BigSurfBluetooth':
            if any('AppleConverged' in symbol or 'BigSurfBTNative' in symbol for symbol in imports):
                errors.append('Transport imports native adapter symbols')
            if any(identifier in info['OSBundleLibraries'] for identifier in
                   ('com.apple.driver.AppleConvergedPCI', 'org.bigsurf.BigSurfBluetoothNative')):
                errors.append('Transport depends on native adapter')
        report['bundles'][name] = {'binary_sha256': digest(binary), 'imports': len(imports),
            'missing_declared_exports': missing, 'missing_kernel_backing': missing_backing,
            'resolution': dict(sorted(resolution.items()))}
    native = candidates.get('BigSurfBluetoothNative')
    if native:
        core = candidates['BigSurfBluetooth'][1]
        info = native[1]
        if info['OSBundleLibraries'].get(core['CFBundleIdentifier']) != core['CFBundleVersion']:
            errors.append('Native/backend ABI version mismatch')
        match = info['IOKitPersonalities']['BigSurfBTNativeAdapter']
        if match.get('IOProviderClass') != 'BigSurfBluetooth' or match.get('IOPropertyMatch') != {
                'FirmwareRunning': True, 'PacketABIVersion': 1, 'RuntimeState': 2}:
            errors.append('Native adapter is not restricted to the online backend ABI')
    report['verdict'] = 'fail' if errors else 'pass'
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({'verdict': report['verdict'], 'bundles': {
        name: item['imports'] for name, item in report['bundles'].items()}, 'errors': errors}))
    if errors:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
