#!/usr/bin/env python3
"""Read Surface HID descriptors and driver topology; never send HID/SAM requests."""
import argparse
import hashlib
import json
import pathlib
import platform
import subprocess


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('output', type=pathlib.Path)
    args = p.parse_args()
    if platform.system() != 'Linux':
        p.error('run on the Surface under Linux with its Type Cover attached')
    if args.output.exists():
        p.error('output must be new')
    args.output.mkdir(parents=True, mode=0o700)
    records = []
    for dev in sorted(pathlib.Path('/sys/bus/hid/devices').glob('*')):
        # Linux surface_hid publishes BUS_HOST (0019), Microsoft vendor 045E.
        if not dev.name.upper().startswith('0019:045E:'):
            continue
        dst = args.output / dev.name
        dst.mkdir(mode=0o700)
        record = {'device': dev.name, 'path': str(dev.resolve()), 'files': {}}
        for name in ('uevent', 'report_descriptor'):
            try:
                data = (dev / name).read_bytes()
                (dst / name).write_bytes(data)
                record['files'][name] = {'bytes': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
            except OSError as exc:
                record['files'][name] = {'error': str(exc)}
        records.append(record)
    commands = {}
    for name, command in [('pci', ['lspci', '-nnk']), ('kernel', ['uname', '-a'])]:
        try:
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
            (args.output / (name + '.txt')).write_bytes(result.stdout)
            commands[name] = result.returncode
        except OSError as exc:
            commands[name] = str(exc)
    (args.output / 'manifest.json').write_text(json.dumps({'devices': records, 'commands': commands}, indent=2) + '\n')
    failures = not records or any('error' in r['files'].get('report_descriptor', {}) for r in records)
    print('Capture incomplete' if failures else 'Descriptors captured', args.output)
    return 1 if failures else 0


if __name__ == '__main__':
    raise SystemExit(main())
