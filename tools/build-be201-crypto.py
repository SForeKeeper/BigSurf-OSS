#!/usr/bin/env python3
"""Build pinned static OpenSSL libraries locally, without installing a service.

The official release is staged independently of the read-only refs checkout.
All build and header/library outputs remain in a fresh output directory.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
VERSION = '3.5.9'
COMMIT = '45e844fa2a14ec92d146bd8f5778ac130b6625fb'
ARCHIVE_SHA256 = '603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a'
URL = 'https://github.com/openssl/openssl/releases/download/openssl-3.5.9/openssl-3.5.9.tar.gz'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--archive', type=Path)
    parser.add_argument('--arch', choices=('arm64', 'x86_64'), default='x86_64')
    args = parser.parse_args()
    output = args.output.resolve()
    refs = (ROOT/'refs').resolve()
    if output == refs or refs in output.parents or output.exists():
        raise SystemExit('Choose a fresh output directory outside refs/')
    output.mkdir(parents=True)
    archive = output/'openssl.tar.gz'
    if args.archive:
        shutil.copyfile(args.archive, archive)
    else:
        with urllib.request.urlopen(URL, timeout=60) as response:
            archive.write_bytes(response.read())
    if digest(archive) != ARCHIVE_SHA256:
        raise SystemExit('OpenSSL release checksum mismatch')
    source = output/'source'
    source.mkdir()
    sources = {}
    with tarfile.open(archive, 'r:gz') as release:
        for member in release:
            parts = PurePosixPath(member.name).parts
            if not parts or parts[0] != 'openssl-'+VERSION or '..' in parts or member.name.startswith('/'):
                raise SystemExit('Unsafe release member: '+member.name)
            if member.isdir():
                continue
            relative = PurePosixPath(*parts[1:])
            if not member.isfile() or len(parts)<2 or member.size>32*1024*1024 or str(relative) in sources:
                raise SystemExit('Unexpected release member: '+member.name)
            data = release.extractfile(member).read()
            destination = source/relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_bytes(data)
            destination.chmod(0o755 if member.mode & 0o111 else 0o644)
            sources[str(relative)] = hashlib.sha256(data).hexdigest()
    prefix = output/'prefix'
    env = dict(os.environ, DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer', TMPDIR=str(output))
    target = 'darwin64-'+args.arch+'-cc'
    commands = [
        ['perl', 'Configure', target, 'no-shared', 'no-module', 'no-tests',
         '--prefix='+str(prefix), '--openssldir=/etc/ssl', '-mmacosx-version-min=11.0'],
        ['make', '-j4', 'build_libs'],
    ]
    with (output/'build.log').open('w') as log:
        for command in commands:
            subprocess.run(command, cwd=source, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
    (prefix/'include/openssl').mkdir(parents=True)
    (prefix/'lib').mkdir()
    for header in (source/'include/openssl').glob('*.h'):
        shutil.copyfile(header, prefix/'include/openssl'/header.name)
    for name in ('libssl.a', 'libcrypto.a'):
        shutil.copyfile(source/name, prefix/'lib'/name)
        subprocess.run(['xcrun', 'lipo', str(prefix/'lib'/name), '-verify_arch', args.arch], env=env, check=True)
    shutil.copyfile(source/'LICENSE.txt', prefix/'LICENSE.txt')
    manifest = {
        'version': 'OpenSSL '+VERSION, 'commit': COMMIT, 'archive_sha256': ARCHIVE_SHA256,
        'architecture': args.arch, 'minimum_macos': '11.0', 'linkage': 'static', 'provider_modules': False,
        'commands': commands, 'source_hashes': sources,
        'tool_sha256': digest(Path(__file__).resolve()),
        'files': {str(p.relative_to(prefix)): digest(p) for p in sorted(prefix.rglob('*')) if p.is_file()},
        'hardware_tested': False, 'upstream_tests_run': False,
    }
    (output/'build.json').write_text(json.dumps(manifest, indent=2)+'\n')
    print(prefix)


if __name__ == '__main__':
    main()
