#!/usr/bin/env python3
"""Build BigSurfMTLDriver (and shaderfill/vtstub) on-device against pinned Khronos Vulkan headers
from userspace/BigSurfXe/sources.lock, pairing with the unchanged validated companion dylibs from
an existing BigSurfMTLDriver.bundle so tools/stage-metal-plugin.py can prepare and install it.

Never reads from refs/. Run with python3 -I.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parent.parent
METAL = ROOT / 'userspace/BigSurfMetal'
VIDEO = ROOT / 'userspace/BigSurfVideo'
LOCK = ROOT / 'userspace/BigSurfXe/sources.lock'
CACHE = ROOT / 'build/vulkan-src-cache'
MIN_OS = '14.4'
TARGET = 'x86_64-apple-darwin'
BUNDLE = 'BigSurfMTLDriver.bundle'

AL_SALT_SOURCES = (
    'nvmtl_addr_post.h',
    'nvmtl_readonly_metadata.h',
    'nvmtl_physical_bounds.h',
    'nvmtl_independent_helpers.h',
)
COMPANION_REQUIRED = ('libdrm.2.dylib', 'libvulkan_intel.dylib', 'libnvmtl_translate.dylib')
COMPANION_OPTIONAL = ('libbigsurf_air2nir.dylib', 'libbsvdec_vt.dylib', 'libbsvenc_vt.dylib')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def al_salt():
    # Match userspace/BigSurfMetal/build.py so a plugin-only build can reuse lowered shaders
    # exactly when the four translation passes that produced them are unchanged.
    h = hashlib.sha256()
    for name in AL_SALT_SOURCES:
        h.update(name.encode() + b'\0' + (METAL / 'plugin' / name).read_bytes())
    return h.hexdigest()


def read_vulkan_headers_pin():
    for line in LOCK.read_text().splitlines():
        parts = line.split('\t')
        if len(parts) >= 4 and parts[0] == 'archive' and parts[1] == 'vulkan-headers':
            return parts[2].strip(), parts[3].strip()
    raise SystemExit('vulkan-headers archive pin not found in ' + str(LOCK))


def ensure_vulkan_headers(work_dir):
    url, expected = read_vulkan_headers_pin()
    CACHE.mkdir(parents=True, exist_ok=True)
    archive = CACHE / Path(url).name
    if not archive.is_file() or sha(archive) != expected:
        tmp = archive.with_suffix('.tmp')
        urllib.request.urlretrieve(url, tmp)
        got = sha(tmp)
        if got != expected:
            tmp.unlink(missing_ok=True)
            raise SystemExit(f'vulkan-headers sha256 mismatch: got {got}, want {expected}')
        tmp.replace(archive)
    extract = work_dir / 'vulkan-headers'
    extract.mkdir(parents=True)
    with tarfile.open(archive, 'r:gz') as tf:
        tf.extractall(extract)
    roots = [p for p in extract.iterdir() if p.is_dir()]
    if len(roots) != 1 or not (roots[0] / 'include/vulkan/vulkan.h').is_file():
        raise SystemExit('unexpected vulkan-headers archive layout')
    return roots[0] / 'include', archive.name, expected


def run_cmd(cmd, commands):
    commands.append([str(c) for c in cmd])
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f'command failed ({r.returncode}): {cmd}\n{r.stdout}{r.stderr}')
    return r.stdout


def build(base_bundle, output):
    """Use an existing driver stack for an offline plugin build in a fresh directory.

    Build the three local binaries, copy their runtime dependencies, then inventory the
    finished bundle. stage-metal-plugin.py checks the file hashes before signing its copy.
    """
    base_bundle = Path(base_bundle).resolve()
    output = Path(output).resolve()
    if output.exists():
        raise SystemExit(f'output already exists: {output}')
    if ROOT / 'refs' in output.parents or output == ROOT / 'refs':
        raise SystemExit('output cannot be inside refs/')
    base_macos = base_bundle / 'Contents/MacOS'
    if not (base_macos / 'BigSurfMTLDriver').is_file():
        raise SystemExit(f'base bundle missing BigSurfMTLDriver: {base_bundle}')
    for name in COMPANION_REQUIRED:
        if not (base_macos / name).is_file():
            raise SystemExit(f'base bundle missing required companion {name}: {base_bundle}')

    # A detached shell may inherit a deleted per-session TMPDIR. Clang needs a live
    # scratch directory even when its output file is an absolute path.
    os.environ['TMPDIR'] = tempfile.gettempdir()
    commands = []
    output.mkdir(parents=True)
    include, vk_archive, vk_sha = ensure_vulkan_headers(output)
    bundle = output / BUNDLE / 'Contents'
    macos = bundle / 'MacOS'
    macos.mkdir(parents=True)

    (bundle / 'Info.plist').write_bytes(plistlib.dumps({
        'CFBundleIdentifier': 'org.bigsurf.BigSurfMTLDriver',
        'CFBundleExecutable': 'BigSurfMTLDriver',
        'CFBundleName': 'BigSurfMTLDriver',
        'CFBundlePackageType': 'BNDL',
        'CFBundleVersion': '1',
        'NSPrincipalClass': 'BigSurfMTLDevice',
        'LSMinimumSystemVersion': MIN_OS,
    }, sort_keys=True))

    plugin = macos / 'BigSurfMTLDriver'
    run_cmd([
        'xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-bundle', '-fobjc-arc', '-O2',
        '-Wno-protocol', '-Wno-incomplete-implementation', f'-ffile-prefix-map={ROOT}=/src',
        f'-DNVMTL_AL_SALT="{al_salt()}"',
        '-I', include, METAL / 'plugin/NVMTLDevice.m', '-o', plugin,
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
        '-framework', 'IOKit', '-framework', 'CoreFoundation',
    ], commands)

    stub = macos / 'libbsvstub.dylib'
    run_cmd([
        'xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-dynamiclib', '-O2',
        '-Wall', '-Wextra', '-Werror', f'-ffile-prefix-map={ROOT}=/src',
        '-install_name', '@rpath/libbsvstub.dylib', VIDEO / 'vt/bsv_stub.c', '-o', stub,
        '-framework', 'CoreFoundation', '-framework', 'CoreMedia', '-framework', 'CoreVideo',
        '-framework', 'VideoToolbox',
    ], commands)

    filler = macos / 'bigsurf-shaderfill'
    run_cmd([
        'xcrun', 'clang', '-target', f'x86_64-apple-macos{MIN_OS}', '-fobjc-arc', '-O2',
        '-Wall', '-Wextra', '-Werror', f'-ffile-prefix-map={ROOT}=/src',
        METAL / 'fill/shaderfill.m', '-o', filler,
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOKit',
        '-framework', 'CoreFoundation',
    ], commands)

    copied = {}
    for name in COMPANION_REQUIRED + COMPANION_OPTIONAL:
        src = base_macos / name
        if src.is_file():
            dst = macos / name
            shutil.copyfile(src, dst)
            dst.chmod(src.stat().st_mode & 0o777)
            copied[name] = sha(dst)

    base_res = base_bundle / 'Contents/Resources'
    res = bundle / 'Resources'
    build_id = base_res / 'libbigsurf_air2nir.build-id'
    if build_id.is_file():
        res.mkdir(exist_ok=True)
        shutil.copyfile(build_id, res / 'libbigsurf_air2nir.build-id')
    if (METAL / 'fill/a32-records-v1').is_dir():
        res.mkdir(exist_ok=True)
        shutil.copytree(METAL / 'fill/a32-records-v1', res / 'a32-records-v1')

    shutil.rmtree(output / 'vulkan-headers')

    base_undef = set(run_cmd(['xcrun', 'nm', '-u', base_macos / 'BigSurfMTLDriver'], commands).splitlines())
    new_undef = set(run_cmd(['xcrun', 'nm', '-u', plugin], commands).splitlines())
    added_undef = sorted(new_undef - base_undef)
    removed_undef = sorted(base_undef - new_undef)

    census = {}
    for binary in sorted(macos.iterdir()):
        if not binary.is_file():
            continue
        census[binary.name] = {
            'sha256': sha(binary),
            'archs': run_cmd(['xcrun', 'lipo', '-archs', binary], commands).strip(),
            'dependencies': run_cmd(['xcrun', 'otool', '-L', binary], commands),
            'load_commands': run_cmd(['xcrun', 'otool', '-l', binary], commands),
            'undefined': run_cmd(['xcrun', 'nm', '-u', binary], commands),
        }
        if census[binary.name]['archs'] != 'x86_64':
            raise RuntimeError(f'{binary.name} is not x86_64')

    files = {str(p.relative_to(output)): sha(p) for p in sorted((output / BUNDLE).rglob('*')) if p.is_file()}
    record = {
        'schema': 1,
        'pass': True,
        'mode': 'plugin-repackage',
        'target': TARGET,
        'macos_min': MIN_OS,
        'al_salt': al_salt(),
        'base_bundle': str(base_bundle),
        'vulkan_headers': {'archive': vk_archive, 'sha256': vk_sha},
        'companion_sha256': copied,
        'plugin_undefined_diff': {'added': added_undef, 'removed': removed_undef},
        'commands': commands,
        'census': census,
        'files': files,
    }
    (output / 'build.json').write_text(json.dumps(record, indent=2) + '\n')
    print(output / BUNDLE)
    print('BigSurfMTLDriver sha256:', census['BigSurfMTLDriver']['sha256'])
    if added_undef:
        print('Added undefined symbols:', added_undef)
    if removed_undef:
        print('Removed undefined symbols:', removed_undef)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--base-bundle', type=Path, default=Path('/Library/GPUBundles/BigSurfMTLDriver.bundle'),
                   help='existing validated BigSurfMTLDriver.bundle supplying unchanged companion dylibs')
    p.add_argument('--output', type=Path, required=True, help='fresh output build directory')
    a = p.parse_args()
    if os.geteuid() == 0:
        raise SystemExit('Run without root')
    build(a.base_bundle, a.output)


if __name__ == '__main__':
    main()
