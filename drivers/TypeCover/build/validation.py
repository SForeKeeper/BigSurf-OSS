"""Candidate-owned validation; never imports upstream build code."""
import hashlib
from pathlib import Path
import re
import tarfile


def version(value):
    match = re.fullmatch(r'(\d+)(?:\.(\d+))?(?:\.(\d+))?(?:(d|a|b|fc)(\d+))?', value)
    if not match:
        raise ValueError('invalid kext version: '+repr(value))
    major, minor, patch, stage, build = match.groups()
    return (int(major), int(minor or 0), int(patch or 0),
            {None:4, 'fc':3, 'b':2, 'a':1, 'd':0}[stage], int(build or 0))


def validate_versions(infos):
    providers = {}
    for info in infos:
        if info.get('CFBundlePackageType') != 'KEXT':
            raise ValueError('missing/invalid kext package type')
        if info.get('CFBundleInfoDictionaryVersion') != '6.0':
            raise ValueError('missing/invalid bundle info dictionary version')
        current = version(info['CFBundleVersion'])
        compatible = version(info.get('OSBundleCompatibleVersion', info['CFBundleVersion']))
        if compatible > current:
            raise ValueError('compatible version exceeds current: '+info['CFBundleIdentifier'])
        if info['CFBundleIdentifier'] in providers:
            raise ValueError('duplicate bundle identifier')
        providers[info['CFBundleIdentifier']] = (compatible, current)
    for info in infos:
        for dependency, requested in info['OSBundleLibraries'].items():
            required = version(requested)
            if dependency.startswith('com.apple.'):
                continue # The target kernel supplies these; hardware load remains a gate.
            if dependency not in providers:
                raise ValueError('missing dependency: '+dependency)
            lower, upper = providers[dependency]
            if not lower <= required <= upper:
                raise ValueError('dependency version outside provider range: '+dependency)


def verify_tree(archive, tree):
    tree = Path(tree)
    expected = set()
    with tarfile.open(archive) as pinned:
        for member in pinned.getmembers():
            parts = Path(member.name).parts[1:]
            if not parts:
                continue
            if '..' in parts or Path(*parts).is_absolute():
                raise ValueError('unsafe archive member')
            path = Path(*parts)
            if member.isdir():
                continue
            if not member.isfile():
                raise ValueError('nonregular archive member rejected: '+str(path))
            expected.add(path.as_posix())
            extracted = tree/path
            if extracted.is_symlink() or not extracted.is_file():
                raise ValueError('missing/nonregular dependency member: '+str(path))
            if hashlib.sha256(pinned.extractfile(member).read()).digest() != hashlib.sha256(extracted.read_bytes()).digest():
                raise ValueError('changed dependency member: '+str(path))
    actual = {p.relative_to(tree).as_posix() for p in tree.rglob('*') if not p.is_dir() or p.is_symlink()}
    if actual != expected:
        raise ValueError('extra or missing extracted dependency files: '+repr(sorted(actual ^ expected)))
