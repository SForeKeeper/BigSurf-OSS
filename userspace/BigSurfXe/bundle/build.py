#!/usr/bin/env python3
"""Build the BigSurfXe userland kit: unsandboxed tools plus BigSurfXeProbe.app; never runs a GPU.

Inputs: a passing B1 build (--userland, default the newest passing build/xe-userland-NNN: stage/lib libdrm and
ANV, the ICD manifest), a bsxe-xe build (xetool/build.py) and a bsxe-vk build (vk/build.py). --xe-build and
--vk-build reuse finished build directories; without them both are built into <output>/xe-build and
<output>/vk-build. Every input is checked against its own build.json before it is copied.

Output <output>/kit/ is what tools/stage-xe.py push-userland copies to ~/bigsurf-xe/<kit id>/ on the Surface (kit
id = the output directory's name):

  bin/bsxe-xe, bin/bsxe-vk                 x86_64 slices; bsxe-vk's LC_RPATH @executable_path/../lib finds libdrm
  lib/libdrm.2.dylib, lib/libvulkan_intel.dylib, share/vulkan/icd.d/intel_icd.x86_64.json   B1's bytes, unchanged
  BigSurfXeProbe.app/Contents/
    Info.plist                             org.bigsurf.BigSurfXeProbe, LSMinimumSystemVersion from sources.lock
    MacOS/BigSurfXeProbe                   the wrapper (probe.c), entitlements.plist: app-sandbox plus the
                                           temporary-exception.iokit-user-client-class array
                                           ["IOAccelBigSurfXeDRMClient"]; verified on the signed app
  BigSurfXeProbe-noexc.app                 control for the HW4 negative proof: same files, bundle id
                                           org.bigsurf.BigSurfXeProbeNoexc, entitlements-noexc.plist (app-sandbox only)
    MacOS/bsxe-vk, MacOS/bsxe-xe           the same slices, ad hoc signed without entitlements
    Frameworks/libdrm.2.dylib, Frameworks/libvulkan_intel.dylib   B1's dylibs, ad hoc signed (no other change)
    Resources/intel_icd.x86_64.json        library_path ../Frameworks/libvulkan_intel.dylib
  kit.json                                 schema, kit id, SHA-256 of every other file, sources

The ICD has no LC_RPATH; it is dlopened by bsxe-vk, whose LC_RPATH
(@executable_path/../lib and ../Frameworks) dyld also searches for the ICD's @rpath/libdrm.2.dylib, so neither
layout needs DYLD_LIBRARY_PATH, which `arch -x86_64` strips (V1 finding). Everything in the kit is x86_64 only, so
on an arm64 Mac it runs under Rosetta without `arch`. Signing is ad hoc (codesign -s -), no hardened runtime, no
timestamp. Writes <output>/build.json. Run with python3 -I.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent
ROOT = SOURCE.parents[1]
LOCK = SOURCE / 'sources.lock'
XCODE = Path('/Applications/Xcode.app/Contents/Developer')
APP = 'BigSurfXeProbe.app'
BUNDLE_ID = 'org.bigsurf.BigSurfXeProbe'
EXECUTABLE = 'BigSurfXeProbe'
ENTITLEMENTS = HERE / 'entitlements.plist'
ENTITLEMENTS_NOEXC = HERE / 'entitlements-noexc.plist'
APP_NOEXC = 'BigSurfXeProbe-noexc.app'
BUNDLE_ID_NOEXC = 'org.bigsurf.BigSurfXeProbeNoexc'
EXCEPTION_KEY = 'com.apple.security.temporary-exception.iokit-user-client-class'
USER_CLIENT_CLASS = 'IOAccelBigSurfXeDRMClient'
WANT_ENTITLEMENTS = {'com.apple.security.app-sandbox': True, EXCEPTION_KEY: [USER_CLIENT_CLASS]}
WANT_ENTITLEMENTS_NOEXC = {'com.apple.security.app-sandbox': True}
PROBE = [HERE / 'probe.c', HERE / 'headless.c']
WARNINGS = ['-Wall', '-Wextra', '-Werror', '-Wshadow', '-Wformat=2', '-Wconversion', '-Wno-sign-conversion',
            '-Wstrict-prototypes', '-Werror=unguarded-availability-new']
C_FLAGS = ['-std=c17', *WARNINGS, '-O2']
ALLOWED_PROBE_LIBRARIES = ('/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation', '/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit', '/usr/lib/libSystem.B.dylib')
STAGE_LIBS = ('libdrm.2.dylib', 'libvulkan_intel.dylib')
ICD = 'share/vulkan/icd.d/intel_icd.x86_64.json'
KIT_SCHEMA = 1


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def tree_hashes(root, skip=()):
    root = Path(root)
    out = {}
    for path in sorted(root.rglob('*')):
        rel = path.relative_to(root).as_posix()
        if path.is_symlink():
            raise SystemExit(f'symlink in kit: {rel}')
        if path.is_file() and rel not in skip:
            out[rel] = digest(path)
    return out


def latest_userland():
    builds = []
    for path in (ROOT / 'build').glob('xe-userland-[0-9][0-9][0-9]'):
        try:
            if json.loads((path / 'build.json').read_text()).get('pass') is True:
                builds.append(path)
        except (OSError, ValueError):
            continue
    if not builds:
        raise SystemExit('no passing build/xe-userland-NNN; pass --userland')
    return max(builds, key=lambda p: p.name)


def macos_min():
    for line in LOCK.read_text().splitlines():
        fields = line.split('\t')
        if fields[:2] == ['target', 'macos-min']:
            return fields[2]
    raise SystemExit('sources.lock has no target macos-min row')


def toolchain_env(output):
    env = dict(os.environ, TMPDIR=str(output))
    if 'DEVELOPER_DIR' not in env and XCODE.is_dir():
        env['DEVELOPER_DIR'] = str(XCODE)
    return env


def run(command, env, **kw):
    return subprocess.run([str(c) for c in command], env=env, check=True, **kw)


def archs(path, env):
    return subprocess.check_output(['lipo', '-archs', str(path)], text=True, env=env).split()


def linked(path, env):
    return [l.strip().split(' (')[0] for l in subprocess.check_output(
        ['xcrun', 'otool', '-L', str(path)], text=True, env=env).splitlines()[1:] if l.strip()]


def rpaths(path, env):
    text = subprocess.check_output(['xcrun', 'otool', '-l', str(path)], text=True, env=env)
    return re.findall(r'cmd LC_RPATH\n\s+cmdsize \d+\n\s+path (\S+)', text)


def check_userland(userland):
    info = json.loads((userland / 'build.json').read_text())
    if info.get('pass') is not True:
        raise SystemExit(f'{userland}: build.json does not pass')
    stage = userland / 'stage'
    for rel in [f'lib/{n}' for n in STAGE_LIBS] + [ICD]:
        if not (stage / rel).is_file() or (stage / rel).is_symlink():
            raise SystemExit(f'{stage / rel} missing or a symlink')
    icd = json.loads((stage / ICD).read_text())
    if icd['ICD']['library_path'] != '../../../lib/libvulkan_intel.dylib':
        raise SystemExit(f'unexpected ICD library_path {icd["ICD"]["library_path"]!r}')
    patches = sorted(Path(k).name for k in info.get('input_files', {}) if k.startswith('patches/libdrm/'))
    if '9001-bigsurf-provider.patch' not in patches:
        # without K3's provider patch libdrm looks for NullMoth's NMXAccel and the sandboxed route cannot work
        raise SystemExit(f'{userland}: libdrm lacks 9001-bigsurf-provider.patch (a B1 build before K3)')
    return info, stage, icd, patches


def tool_build(kind, given, output, userland, env):
    """(directory, build.json) of a bsxe-xe or bsxe-vk build; builds one into output/<kind>-build when not given."""
    if given is None:
        given = output / f'{kind}-build'
        argv = [sys.executable, '-I', str(SOURCE / ('xetool' if kind == 'xe' else 'vk') / 'build.py'),
                '--output', str(given)]
        if kind == 'vk':
            argv += ['--userland', str(userland)]
        run(argv, env, stdout=subprocess.DEVNULL)
    given = Path(given).resolve()
    record = json.loads((given / 'build.json').read_text())
    slice_ = record['slices']['x86_64']
    binary = given / slice_['binary']
    if digest(binary) != slice_['sha256']:
        raise SystemExit(f'{binary} differs from its build.json')
    if archs(binary, env) != ['x86_64']:
        raise SystemExit(f'{binary} is not a thin x86_64 binary')
    if slice_['target'] != f'x86_64-apple-macos{macos_min()}':
        # every kit binary shares sources.lock's deployment target; an older bsxe-xe build had 26.0
        raise SystemExit(f'{binary} targets {slice_["target"]}, sources.lock wants macOS {macos_min()}')
    return given, record, binary


def copy(src, dst, mode=0o644):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)
    os.chmod(dst, mode)


def sign(path, env, entitlements=None, identifier=None):
    command = ['codesign', '--force', '--sign', '-', '--timestamp=none']
    if identifier:
        command += ['--identifier', identifier]
    if entitlements:
        command += ['--entitlements', str(entitlements)]
    run(command + [str(path)], env, capture_output=True)


def entitlements_of(path, env):
    """The signed entitlements of `path` as a dict ({} when it has none)."""
    done = subprocess.run(['codesign', '-d', '--entitlements', '-', '--xml', str(path)], capture_output=True, env=env)
    if done.returncode:
        raise SystemExit(f'codesign -d {path}: {done.stderr.decode(errors="replace")}')
    data = done.stdout.strip()
    return plistlib.loads(data) if data else {}


def code_flags(path, env):
    text = subprocess.run(['codesign', '-dv', str(path)], capture_output=True, text=True, env=env).stderr
    match = re.search(r'flags=(0x[0-9a-f]+)\(([^)]*)\)', text)
    ident = re.search(r'^Identifier=(\S+)', text, re.M)
    return {'flags': match.group(1) if match else None, 'names': match.group(2).split(',') if match else [],
            'identifier': ident.group(1) if ident else None}


def build(output, userland, xe_given, vk_given):
    output.mkdir(parents=True, exist_ok=False)
    env = toolchain_env(output)
    min_os = macos_min()
    b1, stage, icd, libdrm_patches = check_userland(userland)
    xe_dir, xe_record, xe_bin = tool_build('xe', xe_given, output, userland, env)
    vk_dir, vk_record, vk_bin = tool_build('vk', vk_given, output, userland, env)
    if not set(rpaths(vk_bin, env)) >= {'@executable_path/../lib', '@executable_path/../Frameworks'}:
        raise SystemExit(f'{vk_bin} lacks the LC_RPATHs the kit layout relies on')

    probe = output / EXECUTABLE
    command = ['xcrun', 'clang', '-target', f'x86_64-apple-macos{min_os}', *C_FLAGS, *PROBE, '-framework', 'IOKit', '-framework', 'CoreFoundation', '-o', probe]
    run(command, env)
    if not set(linked(probe, env)) <= set(ALLOWED_PROBE_LIBRARIES) or not any('IOKit.framework' in x for x in linked(probe, env)):
        raise SystemExit(f'{probe.name} links {linked(probe, env)}')

    kit = output / 'kit'
    copy(xe_bin, kit / 'bin/bsxe-xe', 0o755)
    copy(vk_bin, kit / 'bin/bsxe-vk', 0o755)
    for name in STAGE_LIBS:
        copy(stage / 'lib' / name, kit / 'lib' / name, 0o755)
    copy(stage / ICD, kit / ICD)

    apps = ((APP, BUNDLE_ID, ENTITLEMENTS), (APP_NOEXC, BUNDLE_ID_NOEXC, ENTITLEMENTS_NOEXC))
    bundle_icd = {'file_format_version': icd['file_format_version'],
                  'ICD': dict(icd['ICD'], library_path='../Frameworks/libvulkan_intel.dylib')}
    info_plists = {}
    for app_name, bundle_id, entitlements in apps:
        app = kit / app_name
        contents = app / 'Contents'
        info_plist = {'CFBundleDevelopmentRegion': 'en', 'CFBundleExecutable': EXECUTABLE,
                      'CFBundleIdentifier': bundle_id, 'CFBundleInfoDictionaryVersion': '6.0',
                      'CFBundleName': EXECUTABLE, 'CFBundlePackageType': 'APPL', 'CFBundleShortVersionString': '1.0',
                      'CFBundleVersion': '1', 'LSBackgroundOnly': True, 'LSMinimumSystemVersion': min_os}
        info_plists[app_name] = info_plist
        (contents / 'MacOS').mkdir(parents=True)
        (contents / 'Info.plist').write_bytes(plistlib.dumps(info_plist, sort_keys=True))
        copy(probe, contents / 'MacOS' / EXECUTABLE, 0o755)
        copy(xe_bin, contents / 'MacOS/bsxe-xe', 0o755)
        copy(vk_bin, contents / 'MacOS/bsxe-vk', 0o755)
        for name in STAGE_LIBS:
            copy(stage / 'lib' / name, contents / 'Frameworks' / name, 0o755)
        (contents / 'Resources').mkdir()
        (contents / 'Resources/intel_icd.x86_64.json').write_text(
            json.dumps(bundle_icd, indent=4, sort_keys=True) + '\n')

        # Inside out: nested code first, the bundle (its main executable carries the entitlements) last.
        for name in STAGE_LIBS:
            sign(contents / 'Frameworks' / name, env)
        for tool in ('bsxe-xe', 'bsxe-vk'):
            sign(contents / 'MacOS' / tool, env, identifier=f'{bundle_id}.{tool}')
        sign(app, env, entitlements=entitlements)
        run(['codesign', '--verify', '--strict', '--deep', '--verbose=1', app], env, capture_output=True)

    signing = {}
    for app_name, _, entitlements in apps:
        app = kit / app_name
        for rel in ['', 'Contents/MacOS/bsxe-xe', 'Contents/MacOS/bsxe-vk'] + [
                f'Contents/Frameworks/{n}' for n in STAGE_LIBS]:
            path = app / rel if rel else app
            signing[f'{app_name}/{rel}' if rel else app_name] = dict(
                code_flags(path, env), entitlements=entitlements_of(path, env))
    # The files and the signed apps must both carry exactly the intended entitlements (codesign -d --entitlements).
    for app_name, entitlements, wanted in ((APP, ENTITLEMENTS, WANT_ENTITLEMENTS),
                                           (APP_NOEXC, ENTITLEMENTS_NOEXC, WANT_ENTITLEMENTS_NOEXC)):
        if plistlib.loads(entitlements.read_bytes()) != wanted:
            raise SystemExit(f'{entitlements.name} must hold exactly {sorted(wanted)}')
        if signing[app_name]['entitlements'] != wanted:
            raise SystemExit(f'{app_name} signed entitlements {signing[app_name]["entitlements"]}, want {wanted}')
    for rel, record in signing.items():
        if rel not in (APP, APP_NOEXC) and record['entitlements']:
            raise SystemExit(f'{rel} must carry no entitlements, has {record["entitlements"]}')
        if 'runtime' in record['names'] or 'adhoc' not in record['names']:
            raise SystemExit(f'{rel}: flags {record["flags"]}({",".join(record["names"])}), want adhoc only')
    for path in [p for p in kit.rglob('*') if p.is_file() and os.access(p, os.X_OK)]:
        if archs(path, env) != ['x86_64']:
            raise SystemExit(f'{path.relative_to(kit)} is not thin x86_64')

    kit_id = output.name
    files = tree_hashes(kit)
    kit_json = {'schema': KIT_SCHEMA, 'tool': 'userspace/BigSurfXe/bundle/build.py', 'id': kit_id,
                'remote_dir': f'bigsurf-xe/{kit_id}', 'bundle_id': BUNDLE_ID, 'app': APP,
                'control_app': APP_NOEXC, 'control_bundle_id': BUNDLE_ID_NOEXC,
                'files': files,
                'sources': {'userland': str(userland), 'userland_input_digest': b1.get('input_digest'),
                            'libdrm_patches': libdrm_patches,
                            'xe_build': str(xe_dir), 'xe_sha256': xe_record['slices']['x86_64']['sha256'],
                            'vk_build': str(vk_dir), 'vk_sha256': vk_record['slices']['x86_64']['sha256'],
                            'stage_sha256': {f'lib/{n}': digest(stage / 'lib' / n) for n in STAGE_LIBS}},
                'hardware_tested': False, 'installed': False}
    (kit / 'kit.json').write_text(json.dumps(kit_json, indent=2) + '\n')
    record = {'tool': 'userspace/BigSurfXe/bundle/build.py', 'kit': str(kit), 'kit_id': kit_id,
              'kit_json_sha256': digest(kit / 'kit.json'), 'files': files, 'signing': signing,
              'info_plist': info_plists, 'bundle_icd': bundle_icd, 'probe_command': [str(c) for c in command],
              'probe_linked_libraries': linked(probe, env), 'vk_rpaths': rpaths(vk_bin, env),
              'compiler': subprocess.check_output(['xcrun', 'clang', '--version'], text=True,
                                                  env=env).splitlines()[0],
              'developer_dir': env.get('DEVELOPER_DIR', ''), 'macos_min': min_os,
              'hardware_tested': False, 'installed': False,
              'inputs': {str(p.relative_to(ROOT)): digest(p) for p in sorted(PROBE + [ENTITLEMENTS, ENTITLEMENTS_NOEXC, LOCK,
                                                                                     Path(__file__).resolve()])}}
    (output / 'build.json').write_text(json.dumps(record, indent=2, default=str) + '\n')
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='new directory; its name is the kit id')
    parser.add_argument('--userland', type=Path, help='finished B1 build (default: newest passing)')
    parser.add_argument('--xe-build', type=Path, help='finished xetool/build.py output to reuse')
    parser.add_argument('--vk-build', type=Path, help='finished vk/build.py output to reuse')
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT / 'refs' or ROOT / 'refs' in output.parents:
        raise SystemExit('output must not be inside refs/')
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', output.name):
        raise SystemExit('output name (the kit id): letters, digits, ".", "_" and "-", at most 64')
    if shutil.which('xcrun') is None or shutil.which('codesign') is None:
        raise SystemExit('xcrun and codesign required (Xcode)')
    userland = (args.userland or latest_userland()).resolve()
    record = build(output, userland, args.xe_build, args.vk_build)
    print(f"{record['kit_id']}: {len(record['files'])} files; {APP} entitlements "
          f"{sorted(record['signing'][APP]['entitlements'])}")


if __name__ == '__main__':
    main()
