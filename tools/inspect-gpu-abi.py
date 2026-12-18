#!/usr/bin/env python3
"""Inventory local graphics ABI evidence without loading code or contacting hardware.

Outputs proprietary binary metadata/symbols to a new private directory. This
is an evidence inventory, not a proof of Metal-provider compatibility. KDK
inputs are checked against the existing display profile. Extracted userspace
identity is recorded separately and is not inferred from its directory name.
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
from pathlib import Path
import struct
import subprocess
import uuid

ROOT = Path(__file__).resolve().parents[1]
KERNEL = {
    'accelerator': 'IOAcceleratorFamily2.kext/Contents/MacOS/IOAcceleratorFamily2',
    'iogpu': 'IOGPUFamily.kext/Contents/MacOS/IOGPUFamily',
    'intel': 'AppleIntelICLGraphics.kext/Contents/MacOS/AppleIntelICLGraphics',
}
USER = {
    'ioaccelerator': 'System/Library/PrivateFrameworks/IOAccelerator.framework/Versions/A/IOAccelerator',
    'metal': 'System/Library/Frameworks/Metal.framework/Versions/A/Metal',
    'intel_metal': 'System/Library/Extensions/AppleIntelICLGraphicsMTLDriver.bundle/Contents/MacOS/AppleIntelICLGraphicsMTLDriver',
    'iosurface': 'System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface',
    'quartzcore': 'System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore',
}


def release_evidence(root, userspace, output, entries, target):
    """Compare extraction identity to an independently mounted release image.

    Read data only. The caller mounts the image read-only; this function neither
    mounts media nor executes images. Cache layout: Apple's dyld_cache_format.h,
    mappingOffset/count at 16, dyld_cache_mapping_info records of 32 bytes.
    LC_UUID layout: Apple's mach-o/loader.h. UUID correspondence identifies the
    image; it does not certify every extractor fixup or any runtime interface.
    """
    version = plistlib.loads((root / 'System/Library/CoreServices/SystemVersion.plist').read_bytes())
    expected = target.split()
    if (version['ProductVersion'], version['ProductBuildVersion']) != (expected[1], expected[2]):
        raise ValueError('mounted release does not match target')
    local = userspace.parent / 'dyld'
    mounted = root / 'System/Library/dyld'
    base = 'dyld_shared_cache_x86_64h'
    files = sorted(p for p in local.glob(base + '*')
                   if p.name == base or re.fullmatch(re.escape(base) + r'\.\d{2}', p.name))
    if not files or files[0].name != base:
        raise ValueError('missing local x86 cache')
    mappings, hashes = [], {}
    for path in files + [local / (base + '.map')]:
        value = digest(path)
        if value != digest(mounted / path.name):
            raise ValueError('release cache mismatch: ' + path.name)
        hashes[path.name] = value
        if path.suffix == '.map':
            continue
        with path.open('rb') as stream:
            header = stream.read(24)
            if not header.startswith(b'dyld_v1 x86_64h'):
                raise ValueError('unsupported cache format')
            offset, count = struct.unpack_from('<II', header, 16)
            if count > 32 or offset + count * 32 > path.stat().st_size:
                raise ValueError('invalid cache mappings')
            stream.seek(offset)
            for _ in range(count):
                address, size, file_offset, _, _ = struct.unpack('<QQQII', stream.read(32))
                if file_offset + size > path.stat().st_size:
                    raise ValueError('mapping outside file')
                mappings.append((address, size, file_offset, path))
    map_text = (local / (base + '.map')).read_text()
    images = {}
    for name, relative in USER.items():
        match = re.search(r'^/' + re.escape(relative) + r'\n\s+__TEXT (0x[0-9A-Fa-f]+)',
                          map_text, re.MULTILINE)
        if not match:
            raise ValueError('image missing from cache map: ' + name)
        address = int(match.group(1), 16)
        candidates = [(a, s, o, p) for a, s, o, p in mappings if a <= address < a + s]
        if len(candidates) != 1:
            raise ValueError('ambiguous image mapping: ' + name)
        start, size, file_offset, path = candidates[0]
        with path.open('rb') as stream:
            stream.seek(file_offset + address - start)
            header = stream.read(32)
            magic, _, _, _, count, length, _, _ = struct.unpack('<8I', header)
            if magic != 0xfeedfacf or count > 4096 or length > 1024 * 1024 or address + 32 + length > start + size:
                raise ValueError('invalid Mach-O header: ' + name)
            commands = stream.read(length)
        offset, image_ids = 0, []
        for _ in range(count):
            if offset + 8 > len(commands):
                raise ValueError('truncated load command')
            command, length = struct.unpack_from('<II', commands, offset)
            if length < 8 or offset + length > len(commands):
                raise ValueError('invalid load command')
            if command == 0x1b:
                if length != 24:
                    raise ValueError('invalid UUID command')
                image_ids.append(str(uuid.UUID(bytes=commands[offset + 8:offset + 24])).upper())
            offset += length
        extracted = re.findall(r'UUID: ([0-9A-F-]+) \(x86_64h?\)',
                               (output / name / 'uuid.stdout').read_text())
        if len(image_ids) != 1 or extracted != image_ids:
            raise ValueError('extracted UUID mismatch: ' + name)
        images[name] = {'uuid': image_ids[0], 'cache': path.name,
                        'text_address': hex(address), 'extracted_sha256': entries[name]['sha256']}
    return {'verified': True, 'release_root': str(root), 'system_version': version,
            'cache_sha256': hashes, 'images': images,
            'scope': 'Release-image cache bytes and extracted Mach-O UUID correspondence; not runtime ABI or extractor fixup certification.'}


def digest(path):
    h = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def inspect(path, destination):
    entry = {'path': str(path), 'exists': path.is_file(), 'commands': []}
    if not entry['exists']:
        return entry
    entry.update(sha256=digest(path), bytes=path.stat().st_size)
    env = dict(os.environ, DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer')
    command = ['xcrun', 'lipo', '-archs', str(path)]
    try:
        result = subprocess.run(command, capture_output=True, timeout=120, env=env)
        (destination / 'architectures.stdout').write_bytes(result.stdout)
        (destination / 'architectures.stderr').write_bytes(result.stderr)
        entry['commands'].append({'argv': command, 'exit': result.returncode})
        architectures = result.stdout.decode('utf-8', errors='replace').split()
        # Intel's Metal driver can be x86_64h-only; requesting x86_64 from nm
        # then fails even though the target CPU supports the binary's subtype.
        architecture = next((a for a in ('x86_64h', 'x86_64') if a in architectures), None)
        entry['architectures'] = architectures
        entry['selected_architecture'] = architecture
        if result.returncode or architecture is None:
            return entry
    except (OSError, subprocess.TimeoutExpired) as error:
        entry['commands'].append({'argv': command, 'error': str(error)})
        return entry
    for label, arguments in (
        ('uuid', ['xcrun', 'dwarfdump', '--uuid']),
        ('symbols', ['xcrun', 'nm', '-arch', architecture, '-g']),
        ('libraries', ['xcrun', 'otool', '-arch', architecture, '-L']),
    ):
        command = arguments + [str(path)]
        try:
            result = subprocess.run(command, capture_output=True, timeout=120, env=env)
            (destination / (label + '.stdout')).write_bytes(result.stdout)
            (destination / (label + '.stderr')).write_bytes(result.stderr)
            entry['commands'].append({'argv': command, 'exit': result.returncode})
        except (OSError, subprocess.TimeoutExpired) as error:
            entry['commands'].append({'argv': command, 'error': str(error)})
    entry['unchanged'] = digest(path) == entry['sha256']
    return entry


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kdk', type=Path, default=ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload')
    parser.add_argument('--userspace', type=Path, default=ROOT / 'build/be201-userspace-25G241/cache-extracted')
    parser.add_argument('--release-root', type=Path, help='Optional independently mounted read-only release image')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.output.exists():
        parser.error('output must not exist')
    # The underlying KDK identity must match before collecting ABI evidence.
    profile = json.loads((ROOT / 'drivers/Display/target-profile.json').read_text())
    for relative, expected in profile['kdk_files'].items():
        path = args.kdk / relative
        if not path.is_file() or digest(path) != expected:
            parser.error('KDK identity mismatch: ' + relative)
    args.output.mkdir(parents=True, mode=0o700)
    entries = {}
    sources = {name: args.kdk / 'System/Library/Extensions' / relative
               for name, relative in KERNEL.items()}
    sources.update({name: args.userspace / relative for name, relative in USER.items()})
    for name, path in sources.items():
        destination = args.output / name
        destination.mkdir()
        entries[name] = inspect(path, destination)
    complete = all(e['exists'] and e.get('unchanged') and
                   all(c.get('exit') == 0 for c in e['commands'])
                   for e in entries.values())
    provenance = {'verified': False, 'reason': 'No release image supplied'}
    if args.release_root and complete:
        try:
            provenance = release_evidence(args.release_root, args.userspace, args.output, entries, profile['target'])
        except (OSError, ValueError, KeyError, struct.error) as error:
            provenance = {'verified': False, 'reason': str(error)}
    report = {'schema': 1, 'target': profile['target'], 'entries': entries,
              'inventory_complete': complete, 'hardware_accessed': False,
              'metal_contract_qualified': False,
              'userspace_release_provenance_verified': provenance['verified'],
              'release_evidence': provenance,
              'limitations': ['Symbols and UUIDs do not establish selector or structure ABI.',
                              'Release identity does not certify extractor fixups or private interfaces.',
                              'No provider, shader compiler or presentation path was executed.']}
    (args.output / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({'report': str(args.output / 'report.json'), 'inventory_complete': complete}))
    return 0 if complete and (not args.release_root or provenance['verified']) else 1


if __name__ == '__main__':
    raise SystemExit(main())
