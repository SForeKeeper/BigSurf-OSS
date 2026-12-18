#!/usr/bin/env python3
"""Build an attended S0ix ESP kit from an existing ESP tree. Installs nothing."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TABLE = 'SSDT-BS-LPS0.aml'
SOURCE = ROOT / 'acpi' / 'SSDT-BS-LPS0.dsl'
HELPER = ROOT / 'tools' / 's0ix-run-helper.sh'
COMPONENTS = {
    'power': 'org.bigsurf.BigSurfPower',
    'xe': 'org.bigsurf.BigSurfXe',
    'gpio': 'org.bigsurf.LunarGPIO',
    'buttons': 'org.bigsurf.PlatformButtons',
    'wifi': 'org.bigsurf.BigSurfWiFi',
    'sched': 'org.bigsurf.BigSurfSched',
}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def main():
    generic = runpy.run_path(str(ROOT / 'tools' / 'prepare-kit.py'))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--name', required=True)
    parser.add_argument('--holder', required=True)
    parser.add_argument('--iasl', default='iasl')
    parser.add_argument('--ocvalidate', default=generic['OCVALIDATE'], type=Path)
    for component in COMPONENTS:
        parser.add_argument(f'--{component}-kext', required=True, type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    if output.exists():
        parser.error(f'the output {output} exists; a kit is written once')
    try:
        base_config, _ = generic['base_layout'](args.base)
        original = generic['read_plist'](base_config)
        if any(item['Path'].casefold() == TABLE.casefold() for item in original['ACPI']['Add']):
            parser.error(f'{base_config} already names {TABLE}; use the pre-S0ix base')
        if any(path.name.casefold() == TABLE.casefold() for path in (base_config.parent / 'ACPI').glob('*')):
            parser.error(f'{base_config.parent / "ACPI"} already contains {TABLE}')
        kexts = []
        for component, identifier in COMPONENTS.items():
            path = getattr(args, f'{component}_kext')
            if generic['read_plist'](path / 'Contents/Info.plist').get('CFBundleIdentifier') != identifier:
                parser.error(f'{path} must have bundle identifier {identifier}')
            kexts.append(path)

        output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='.prepare-s0ix-', dir=output.parent) as scratch:
            scratch = Path(scratch)
            result = subprocess.run([args.iasl, '-p', str(scratch / Path(TABLE).stem), str(SOURCE)],
                                    capture_output=True, text=True)
            if result.returncode:
                parser.error('iasl rejected the table:\n' + result.stdout + result.stderr)
            iasl_log = result.stdout + result.stderr
            aml = (scratch / TABLE).read_bytes()
            if aml[:4] != b'SSDT' or int.from_bytes(aml[4:8], 'little') != len(aml) or sum(aml) % 256:
                parser.error('iasl output failed SSDT signature, length or checksum validation')

            kit, meta = generic['prepare'](
                args.base, kexts, args.name, scratch / 'kit', holder=args.holder,
                risk='attended', description='Lunar Lake Deep Idle bring-up with the S0ix Power, Scheduler, Xe, input and Wi-Fi candidates.',
                identifiers=set(COMPONENTS.values()), ocvalidate=args.ocvalidate,
                order_after={COMPONENTS['sched']: (COMPONENTS['power'], 'org.bigsurf.BigSurfWatchdog')},
                refuse_boot_args=('bigsurf-s0ix=', 'bigsurf-s4='),
            )
            config_path = kit / 'config.plist'
            config = generic['read_plist'](config_path)
            config['ACPI']['Add'].append({'Comment': 'BigSurf attended Deep Idle test', 'Enabled': True, 'Path': TABLE})
            data = plistlib.dumps(config, sort_keys=False)
            config_path.write_bytes(data)
            (kit / 'ACPI').mkdir()
            (kit / 'ACPI' / TABLE).write_bytes(aml)
            result = subprocess.run([str(args.ocvalidate.resolve()), str(config_path)], capture_output=True, text=True)
            (kit / 'ocvalidate.log').write_text(result.stdout + result.stderr)
            if result.returncode:
                parser.error('ocvalidate rejected the ACPI-augmented kit:\n' + result.stdout + result.stderr)

            meta.update({'acpi_added': [TABLE], 'run_boot_arg': 'bigsurf-s0ix=1'})
            (kit / 'kit.json').write_text(json.dumps(meta, indent=2) + '\n')
            manifest_path = kit / 'manifest.json'
            manifest = json.loads(manifest_path.read_text())
            manifest['config_sha256'] = sha256(data)
            manifest['allowlist'] += [f'add ACPI/{TABLE}', 'add one ACPI.Add entry']
            manifest['acpi_files'] = {TABLE: sha256(aml)}
            manifest['acpi_source_sha256'] = sha256(SOURCE.read_bytes())
            (kit / 'iasl.log').write_text(iasl_log + 'SSDT signature, length and checksum verified.\n')

            helpers = kit / 'helpers'
            helpers.mkdir()
            script = HELPER.read_text()
            # run.sh keeps the persistent sleep switch and its cleanup in one
            # receipted process; split arm/sleep remain for attended diagnostics.
            for mode in ('pre', 'arm', 'sleep', 'run', 'post', 'disarm'):
                body = script.replace('#!/bin/sh\n', f'#!/bin/sh\nset -- {mode}\n', 1)
                (helpers / f'{mode}.sh').write_text(body)
            manifest['helpers'] = generic['hashes'](helpers)
            manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
            shutil.move(str(kit), output)
    except (generic['KitError'], KeyError, OSError, ValueError) as error:
        parser.error(str(error))
    print(output)


if __name__ == '__main__':
    main()
