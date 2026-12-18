#!/usr/bin/env python3
"""Fetch only reviewed Wi-Fi stack source, verifying every Git blob through GitHub API.

Does not execute upstream build scripts or access refs/. Run this script with -I.

--from-ref DIR (#864 Repo R5b) takes the same pinned tree and blobs from the Git objects of the refs.lock checkout
DIR (refs/itlwm at the same commit; tools/fetch-refs.sh places it) instead of the GitHub API, for a machine
without `gh`. The objects are read as data and pass the same Merkle and blob checks; nothing in DIR is run.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import subprocess
import tarfile

REPO = 'OpenIntelWireless/itlwm'
COMMIT = '53c51c2cdd6e4b69beb91f310d74c53422b0f8bd'
TREE = 'c87b12dd74c81cb0e05d66f65d6f33efe181c6ef'
ROOT = Path(__file__).resolve().parent.parent
PREFIXES = ('itl80211/', 'include/ClientKit/')
SPECIAL = ('LICENSE', 'LICENSE.txt', 'COPYING')


def selected(path):
    p = PurePosixPath(path)
    return (path in SPECIAL or (path.startswith(PREFIXES) and
            p.suffix in ('.c', '.cpp', '.h', '.hpp'))) and '..' not in p.parts


def api(path):
    return subprocess.check_output(['gh', 'api', path])


def verify_tree(tree):
    if tree.get('truncated') or tree.get('sha') != TREE:
        raise ValueError('Unexpected or truncated pinned tree')
    entries = {x['path']: x for x in tree['tree']}
    if len(entries) != len(tree['tree']):
        raise ValueError('Duplicate Git tree paths')
    parents = {'': []}
    for path, entry in entries.items():
        parts = PurePosixPath(path).parts
        if not parts or '..' in parts or path.startswith('/'):
            raise ValueError('Invalid Git tree path')
        parent = '/'.join(parts[:-1])
        parents.setdefault(parent, []).append(entry)
        if entry['type'] == 'tree':
            parents.setdefault(path, [])
    for parent in sorted(parents, key=lambda p: p.count('/')+bool(p), reverse=True):
        children = sorted(parents[parent], key=lambda x: (PurePosixPath(x['path']).name+
                          ('/' if x['type']=='tree' else '')).encode())
        data = b''.join(x['mode'].lstrip('0').encode()+b' '+PurePosixPath(x['path']).name.encode()+
                        b'\0'+bytes.fromhex(x['sha']) for x in children)
        digest = hashlib.sha1(b'tree '+str(len(data)).encode()+b'\0'+data).hexdigest()
        if digest != (entries[parent]['sha'] if parent else TREE):
            raise ValueError(f'Git Merkle tree verification failed: {parent}')
    return entries


def git_objects(ref, *args, data=None):
    return subprocess.run(['git', '-C', str(ref), *args], input=data, capture_output=True, check=True).stdout


def from_ref(ref, output):
    """Write the selected blobs of the pinned tree from the Git objects of REF into OUTPUT (which must not exist),
    with git-tree.json and provenance.json; the same checks as the GitHub path."""
    if output.exists():
        raise SystemExit('Output exists; use a fresh destination rather than overwrite audited source')
    commit = git_objects(ref, 'cat-file', 'commit', COMMIT).decode()
    if commit.split('\n', 1)[0] != 'tree ' + TREE:
        raise SystemExit('Pinned commit does not reference the pinned Git tree')
    entries = []
    for line in git_objects(ref, 'ls-tree', '-r', '-t', '--full-tree', TREE).decode().splitlines():
        meta, path = line.split('\t', 1)
        mode, kind, sha = meta.split()
        entries.append({'mode': mode, 'path': path, 'sha': sha, 'type': kind})
    tree = {'sha': TREE, 'tree': entries, 'truncated': False}
    verify_tree(tree)
    expected = {x['path']: x['sha'] for x in entries if x['type'] == 'blob' and selected(x['path'])}
    batch = git_objects(ref, 'cat-file', '--batch', data=''.join(s + '\n' for s in expected.values()).encode())
    content, at = {}, 0
    for path, sha in expected.items():
        end = batch.index(b'\n', at)
        header = batch[at:end].decode().split()
        if len(header) != 3:
            raise SystemExit(f'Git object missing from the checkout: {path} ({sha})')
        name, kind, size = header
        data = batch[end + 1:end + 1 + int(size)]
        at = end + 2 + int(size)
        blob = hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()
        if name != sha or kind != 'blob' or blob != sha or len(data) > 4*1024*1024:
            raise SystemExit(f'Git blob verification failed: {path}')
        content[path] = data
    output.mkdir(parents=True)
    for path, data in content.items():
        destination = output/path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    manifest = {'repository': REPO, 'commit': COMMIT, 'source': 'refs.lock checkout (Git objects)',
                'files': {p: {'git_blob': expected[p], 'sha256': hashlib.sha256(d).hexdigest()}
                          for p, d in sorted(content.items())}}
    (output/'provenance.json').write_text(json.dumps(manifest, indent=2)+'\n')
    (output/'git-tree.json').write_text(json.dumps(tree, sort_keys=True)+'\n')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT/'build/be201-wifi-deps')
    parser.add_argument('--from-ref', type=Path, metavar='DIR',
                        help='read the pinned tree from the Git objects of this checkout (refs/itlwm) instead of the GitHub API')
    args = parser.parse_args()
    if args.from_ref:
        print(from_ref(args.from_ref, args.output))
        return
    if args.output.exists():
        raise SystemExit('Output exists; use a fresh destination rather than overwrite audited source')
    commit = json.loads(api(f'repos/{REPO}/git/commits/{COMMIT}'))
    if commit.get('sha') != COMMIT or commit.get('tree', {}).get('sha') != TREE:
        raise SystemExit('Pinned commit does not reference the pinned Git tree')
    tree = json.loads(api(f'repos/{REPO}/git/trees/{TREE}?recursive=1'))
    verify_tree(tree)
    expected = {x['path']: x['sha'] for x in tree['tree']
                if x['type'] == 'blob' and selected(x['path'])}
    archive = api(f'repos/{REPO}/tarball/{COMMIT}')
    content = {}
    with tarfile.open(fileobj=io.BytesIO(archive), mode='r:gz') as source:
        for member in source:
            path = str(PurePosixPath(*PurePosixPath(member.name).parts[1:]))
            if path not in expected:
                continue
            if not member.isfile() or member.issym() or member.islnk() or member.size > 4*1024*1024:
                raise SystemExit(f'Unsupported archive entry: {path}')
            data = source.extractfile(member).read()
            blob = hashlib.sha1(b'blob '+str(len(data)).encode()+b'\0'+data).hexdigest()
            if blob != expected[path] or path in content:
                raise SystemExit(f'Git blob verification failed: {path}')
            content[path] = data
    if content.keys() != expected.keys():
        raise SystemExit('Archive does not contain the exact selected Git tree')
    args.output.mkdir(parents=True)
    for path, data in content.items():
        destination = args.output/path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    manifest = {'repository': REPO, 'commit': COMMIT,
                'archive_sha256': hashlib.sha256(archive).hexdigest(),
                'files': {p: {'git_blob': expected[p], 'sha256': hashlib.sha256(d).hexdigest()}
                          for p, d in sorted(content.items())}}
    (args.output/'provenance.json').write_text(json.dumps(manifest, indent=2)+'\n')
    (args.output/'git-tree.json').write_text(json.dumps(tree, sort_keys=True)+'\n')
    print(args.output)


if __name__ == '__main__':
    main()
