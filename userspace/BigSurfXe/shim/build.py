#!/usr/bin/env python3
"""Build the xe noop drm-shim and bsxe-vkprobe of BigSurfXe D2 (PLAN §5.7 B2) against a finished B1 userland build.

Outputs in --output (a new directory):
  libbsxe_xe_noop_drm_shim.dylib  x86_64, for DYLD_INSERT_LIBRARIES: Mesa's Darwin drm-shim front end
                                  (src/drm-shim/drm_shim_darwin.c of the B1-patched tree, compiled with the exact
                                  flags B1's meson used for it), xe_shim_core.c in place of device.c, the adapter
                                  xe_noop_drm_shim.c and T1's fake xe (fake/fake_xe.c, unchanged)
  bsxe-vkprobe                    x86_64 probe that dlopens an ICD (probe/vkprobe.c), runs under Rosetta
  bsxe-wsiprobe                   x86_64 probe of the ICD's window-surface path on a CAMetalLayer in no window
                                  (probe/wsiprobe.m); it needs an ICD from a --platforms macos B1 build to pass
  fill.spv, fill_spv.h            probe/fill.comp compiled by glslangValidator and checked by spirv-val
  xe_shim_tests                   host unit tests of the adapter on the fake (tests/xe_shim_tests.c), native,
                                  ASan/UBSan; run here, result in tests.json (the build fails if they fail)
  build.json                      inputs (sha256), tools, flags, outputs (sha256, otool -L, undefined symbols)

Nothing here runs a GPU or touches a device; the matrix that uses these outputs is tools/tests/test_xe_drm_shim.py.
Run with python3 -I. The B1 build must pass (its build.json) and still hold src/, build/ and stage/.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent
ROOT = SOURCE.parents[1]
XCODE = Path('/Applications/Xcode.app/Contents/Developer')
B1_WORK = 'build/xe-userland.work'      # A-B1-3: B1 compiles in this fixed directory, then renames it
TARGET = 'x86_64-apple-macos14.4'       # B1's target and deployment minimum (§5.7 step 1)
WARNINGS = ['-Wall', '-Wextra', '-Werror', '-Wshadow', '-Wformat=2', '-Wconversion', '-Wno-sign-conversion',
            '-Wstrict-prototypes']
ADAPTER = [HERE / 'xe_noop_drm_shim.c', SOURCE / 'fake/fake_xe.c']
CORE = [HERE / 'xe_shim_core.c']
PROBE = [HERE / 'probe/vkprobe.c']
WSI_PROBE = [HERE / 'probe/wsiprobe.m']
UNIT_TESTS = [HERE / 'tests/xe_shim_tests.c', HERE / 'xe_noop_drm_shim.c', SOURCE / 'fake/fake_xe.c']
SANITIZE = ['-g', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
SHADER = HERE / 'probe/fill.comp'
HEADERS = [HERE / 'xe_shim.h', SOURCE / 'fake/fake_xe.h', SOURCE / 'xetool/bsxe_io.h', SOURCE / 'include/bsxe_drm_uapi.h',
           SOURCE / 'include/uapi/drm/drm.h', SOURCE / 'include/uapi/drm/xe_drm.h']
SHIM_NAME = 'libbsxe_xe_noop_drm_shim.dylib'
ALLOWED_LIBRARIES = ('/usr/lib/libSystem.B.dylib',)
# bsxe-wsiprobe owns a CAMetalLayer: the three frameworks its link line names and the Objective-C runtime.
WSI_PROBE_LIBRARIES = ALLOWED_LIBRARIES + (
    '/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore',
    '/System/Library/Frameworks/Metal.framework/Versions/A/Metal',
    '/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation',
    '/usr/lib/libobjc.A.dylib')


def latest_userland():
    """The newest passing B1 build, build/xe-userland-NNN with build.json "pass": true (build/xe-userland-002 if
    none passed). BigSurf Mesa patches land as new builds, so the default follows them."""
    builds = []
    for path in (ROOT / 'build').glob('xe-userland-[0-9][0-9][0-9]'):
        try:
            if json.loads((path / 'build.json').read_text()).get('pass') is True:
                builds.append(path)
        except (OSError, ValueError):
            continue
    return max(builds, key=lambda p: p.name) if builds else ROOT / 'build/xe-userland-002'


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def tool_version(argv):
    try:
        out = subprocess.run(argv, capture_output=True, text=True, check=False)
    except FileNotFoundError:
        return None
    text = (out.stdout or out.stderr).strip().splitlines()
    return text[0] if text else None


def mesa_flags(userland):
    """The compile flags B1's meson used for drm_shim_darwin.c, with B1's work-directory paths moved to userland.

    Returns (cwd, flags): flags are relative to cwd (B1's build/mesa directory), without -c/-o/-M* and the source.
    """
    commands = json.loads((userland / 'build/mesa/compile_commands.json').read_text())
    entry = next(e for e in commands if e['file'].endswith('src/drm-shim/drm_shim_darwin.c'))
    work = str(ROOT / B1_WORK)
    argv = shlex.split(entry['command'].replace(work, str(userland)))
    flags, skip = [], False
    for arg in argv[1:]:
        if skip:
            skip = False
            continue
        if arg in ('-o', '-MQ', '-MF', '-c'):
            skip = arg != '-c'
            continue
        if arg in ('-MD',) or arg.endswith('drm_shim_darwin.c'):
            continue
        flags.append(arg)
    cwd = Path(entry['directory'].replace(work, str(userland)))
    return cwd, flags


def run(argv, env, cwd=None):
    subprocess.run([str(a) for a in argv], env=env, cwd=cwd, check=True)


def build(output, userland):
    output = output.resolve()
    userland = userland.resolve()
    b1 = json.loads((userland / 'build.json').read_text())
    if not b1.get('pass'):
        raise SystemExit(f'{userland}: B1 build did not pass')
    arch = b1.get('identity', {}).get('target', {}).get('arch', 'x86_64')
    target = f'{arch}-apple-macos14.4'
    mesa = userland / 'src/mesa'
    front_end = mesa / 'src/drm-shim/drm_shim_darwin.c'
    archives = [userland / 'build/mesa/src/util/libmesa_util.a', userland / 'build/mesa/src/c11/impl/libmesa_util_c11.a']
    for path in [front_end, mesa / 'src/drm-shim/drm_shim.h', mesa / 'include/vulkan/vulkan_core.h', *archives]:
        if not path.exists():
            raise SystemExit(f'missing B1 input {path}')
    output.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, TMPDIR=str(output))
    if 'DEVELOPER_DIR' not in env and XCODE.is_dir():
        env['DEVELOPER_DIR'] = str(XCODE)
    sdk = subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True, env=env).strip()
    cwd, flags = mesa_flags(userland)
    clang = ['xcrun', 'clang']
    objects = []

    # Mesa-side units: the front end and the core, both with B1's flags (they include Mesa's util headers).
    for src in [front_end, *CORE]:
        obj = output / (src.stem + '.o')
        run([*clang, *flags, f'-I{HERE}', '-c', src, '-o', obj], env, cwd)
        objects.append(obj)
    # BigSurf side: the adapter and the fake, with the 6.14 uAPI headers only.
    common = ['-target', target, '-isysroot', sdk, '-std=c17', '-O2', '-g', '-fvisibility=hidden', *WARNINGS]
    for src in ADAPTER:
        obj = output / (src.stem + '.o')
        run([*clang, *common, '-c', src, '-o', obj], env)
        objects.append(obj)
    shim = output / SHIM_NAME
    run([*clang, '-target', target, '-isysroot', sdk, '-dynamiclib', '-Wl,-dead_strip',
         f'-Wl,-install_name,@rpath/{SHIM_NAME}', *objects, *archives, '-o', shim], env)

    glslang, spirv_val = shutil.which('glslangValidator'), shutil.which('spirv-val')
    if not glslang or not spirv_val:
        raise SystemExit('glslangValidator and spirv-val are required (OD3 host tools)')
    spv = output / 'fill.spv'
    run([glslang, '-V', '--target-env', 'vulkan1.1', '-o', spv, SHADER], env)
    run([spirv_val, '--target-env', 'vulkan1.1', spv], env)
    words = Path(spv).read_bytes()
    if len(words) % 4:
        raise SystemExit('fill.spv is not a whole number of words')
    ints = [int.from_bytes(words[i:i + 4], 'little') for i in range(0, len(words), 4)]
    body = ',\n'.join('    ' + ', '.join(f'0x{w:08x}u' for w in ints[i:i + 6]) for i in range(0, len(ints), 6))
    (output / 'fill_spv.h').write_text(
        f'/* generated by userspace/BigSurfXe/shim/build.py from probe/fill.comp; sha256 {digest(spv)} */\n'
        f'static const uint32_t fill_spv[] = {{\n{body}\n}};\n#define fill_spv_words {len(ints)}u\n')
    probe = output / 'bsxe-vkprobe'
    run([*clang, *common, f'-I{mesa / "include"}', f'-I{output}', *PROBE, '-o', probe], env)
    wsi_probe = output / 'bsxe-wsiprobe'
    run([*clang, *common, '-fobjc-arc', f'-I{mesa / "include"}', *WSI_PROBE, '-o', wsi_probe,
         '-framework', 'QuartzCore', '-framework', 'Metal', '-framework', 'Foundation'], env)

    unit = output / 'xe_shim_tests'
    run([*clang, '-std=c17', *WARNINGS, *SANITIZE, *UNIT_TESTS, '-o', unit], env)
    test_env = dict(env, ASAN_OPTIONS='detect_leaks=0:halt_on_error=1:abort_on_error=1',
                    UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    result = subprocess.run([str(unit)], env=test_env, capture_output=True, text=True)
    try:
        counts = json.loads(result.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        counts = None
    unit_passed = result.returncode == 0 and bool(counts) and counts.get('FAIL') == 0 and counts.get('PASS', 0) > 0
    (output / 'tests.json').write_text(json.dumps({
        'scope': 'adapter unit tests on the fake xe (no Mesa); the ANV matrix is tools/tests/test_xe_drm_shim.py',
        'hardware_tested': False, 'sanitizers': 'address,undefined', 'exit_code': result.returncode,
        'counts': counts, 'stderr': result.stderr, 'passed': unit_passed}, indent=2) + '\n')
    if not unit_passed:
        raise SystemExit(f'xe_shim_tests failed: {result.stdout}{result.stderr}')

    outputs = {}
    for path in [shim, probe, wsi_probe]:
        libraries = [line.strip() for line in subprocess.check_output(
            ['xcrun', 'otool', '-L', str(path)], text=True, env=env).splitlines()[1:]]
        names = [lib.split(' (')[0] for lib in libraries]
        if path == shim and names[0] == f'@rpath/{SHIM_NAME}':
            names = names[1:]
        unexpected = [n for n in names if n not in (WSI_PROBE_LIBRARIES if path == wsi_probe else ALLOWED_LIBRARIES)]
        if unexpected:
            raise SystemExit(f'{path.name}: unexpected linked libraries {unexpected}')
        archs = subprocess.check_output(['lipo', '-archs', str(path)], text=True, env=env).split()
        if archs != [arch]:
            raise SystemExit(f'{path.name}: architectures {archs}, expected {arch}')
        undefined = sorted(line.split()[-1] for line in subprocess.check_output(
            ['xcrun', 'nm', '-u', str(path)], text=True, env=env).splitlines() if line.strip())
        if path == shim and any('drm' in s.lower() and not s.startswith('_drm_shim') for s in undefined):
            raise SystemExit(f'{path.name}: imports a libdrm symbol: the shim must not link libdrm')
        outputs[path.name] = {'sha256': digest(path), 'bytes': path.stat().st_size, 'linked_libraries': libraries,
                              'undefined': undefined}
    outputs['fill.spv'] = {'sha256': digest(spv), 'bytes': spv.stat().st_size, 'words': len(ints)}
    manifest = {
        'schema': 'bsxe-xe-shim-build/1', 'plan': 'PLAN §5.7 B2', 'hardware_tested': False, 'installed': False,
        'target': target,
        'userland': {'path': str(userland), 'b1_input_digest': b1.get('input_digest'),
                     'b1_identity': b1.get('identity', {}).get('sources')},
        'tools': {'clang': tool_version(['xcrun', 'clang', '--version']), 'glslangValidator': tool_version(
            [glslang, '--version']), 'spirv-val': tool_version([spirv_val, '--version']),
                  'developer_dir': env.get('DEVELOPER_DIR', ''), 'sdk': sdk},
        'mesa_front_end_flags': flags, 'bigsurf_flags': common,
        'inputs': {**{str(p.relative_to(ROOT)): digest(p) for p in sorted(set(ADAPTER + CORE + PROBE + WSI_PROBE + HEADERS +
                                                                              UNIT_TESTS + [SHADER, Path(__file__).resolve()]))},
                   **{str(p.relative_to(userland)): digest(p) for p in [front_end, mesa / 'src/drm-shim/drm_shim.h',
                                                                        *archives]}},
        'outputs': outputs, 'unit_tests': {'counts': counts, 'passed': unit_passed},
    }
    (output / 'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='new output directory')
    parser.add_argument('--userland', type=Path, default=latest_userland(), help='finished B1 build directory')
    args = parser.parse_args()
    manifest = build(args.output, args.userland)
    print(json.dumps({k: v['sha256'] for k, v in manifest['outputs'].items()}, indent=2))


if __name__ == '__main__':
    main()
