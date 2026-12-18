#!/usr/bin/env python3
"""Build and host-test bsxe-xe, the raw xe-uAPI tool of BigSurfXe; never runs it on a device.

Production: bsxe-xe for x86_64 and arm64, each checked with lipo, plus a universal binary; links only libSystem,
IOKit and CoreFoundation. The deployment target is sources.lock's `target macos-min` (14.4), the one libdrm and
Mesa, bsxe-vk and the probe bundle use; every slice's LC_BUILD_VERSION minos is checked. Host tests: the fake xe's own unit tests, io_iokit.c's errno map and EINTR
repeat, io_fd.c's live UAPI v1-v3 parser (scripted sysctl records), and bsxe-xe-fake (the tool linked with the host fake,
BSXE_WITH_FAKE), all under ASan/UBSan, natively and as x86_64 under Rosetta when it is present, and the ABI probe on both architectures (the two tables must be identical). Writes build.json and tests.json to --output.

Run with python3 -I. The toolchain is DEVELOPER_DIR, defaulting to /Applications/Xcode.app/Contents/Developer.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent
ROOT = SOURCE.parents[1]
XCODE = Path('/Applications/Xcode.app/Contents/Developer')
LOCK = SOURCE / 'sources.lock'
WARNINGS = ['-Wall', '-Wextra', '-Werror', '-Wshadow', '-Wformat=2', '-Wconversion', '-Wno-sign-conversion',
            '-Wstrict-prototypes', '-Werror=unguarded-availability-new']
C_FLAGS = ['-std=c17', *WARNINGS]
SANITIZE = ['-g', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
TOOL = [SOURCE / 'xetool/bsxe_xe.c', SOURCE / 'xetool/bsxe_json.c', SOURCE / 'xetool/io_fd.c',
        SOURCE / 'xetool/io_iokit.c']
FAKE = [SOURCE / 'fake/fake_xe.c', SOURCE / 'fake/io_fake.c']
FAKE_TESTS = [SOURCE / 'tests/fake_xe_tests.c', SOURCE / 'fake/fake_xe.c']
ABI_PROBE = [SOURCE / 'tests/abi_probe.c']
IOKIT_TESTS = [SOURCE / 'xetool/io_iokit_tests.c']   # includes io_iokit.c with scripted IOKit stand-ins
IOFD_TESTS = [SOURCE / 'xetool/io_fd_tests.c']       # includes io_fd.c with scripted sysctl records
HEADERS = [SOURCE / 'include/uapi/drm/drm.h', SOURCE / 'include/uapi/drm/xe_drm.h',
           SOURCE / 'include/bsxe_drm_uapi.h', SOURCE / 'xetool/bsxe_io.h', SOURCE / 'xetool/bsxe_json.h',
           SOURCE / 'fake/fake_xe.h']
FRAMEWORKS = ['-framework', 'IOKit', '-framework', 'CoreFoundation']
ALLOWED_LIBRARIES = ('IOKit.framework', 'CoreFoundation.framework', 'libSystem')


def macos_min():
    """sources.lock's `target macos-min` row (tab separated), as vk/build.py and bundle/build.py read it."""
    for line in LOCK.read_text().splitlines():
        fields = line.split('\t')
        if fields[:2] == ['target', 'macos-min']:
            return fields[2]
    raise SystemExit('sources.lock has no target macos-min row')


MACOS_MIN = macos_min()
TARGETS = {arch: f'{arch}-apple-macos{MACOS_MIN}' for arch in ('x86_64', 'arm64')}


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def toolchain_env(output):
    env = dict(os.environ, TMPDIR=str(output), ASAN_OPTIONS='detect_leaks=0:halt_on_error=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
    if 'DEVELOPER_DIR' not in env and XCODE.is_dir():
        env['DEVELOPER_DIR'] = str(XCODE)
    return env


def compile_link(output, name, target, sources, extra, env, link=()):
    command = ['xcrun', 'clang']
    if target:
        command += ['-target', target]
    binary = output / name
    command += C_FLAGS + list(extra) + [str(s) for s in sources] + list(link) + ['-o', str(binary)]
    subprocess.run(command, env=env, check=True)
    return binary


def run(binary, env, prefix=(), args=()):
    result = subprocess.run([*prefix, str(binary), *args], env=env, text=True, capture_output=True)
    return {'command': [*prefix, binary.name, *args], 'exit_code': result.returncode, 'stdout': result.stdout,
            'stderr': result.stderr}


def rosetta_available():
    return platform.machine() == 'arm64' and subprocess.run(
        ['arch', '-x86_64', '/usr/bin/true'], capture_output=True).returncode == 0


def build(output):
    output.mkdir(parents=True, exist_ok=False)
    env = toolchain_env(output)
    native = platform.machine()
    hosts = [(native, None, ())]
    if native == 'arm64' and rosetta_available():
        hosts.append(('x86_64', TARGETS['x86_64'], ('arch', '-x86_64')))
    tests, abi = [], {}
    for arch, target, prefix in hosts:
        suffix = '' if target is None else f'-{arch}'
        unit = compile_link(output, f'fake_xe_tests{suffix}', target, FAKE_TESTS, SANITIZE, env)
        result = run(unit, env, prefix)
        try:
            counts = json.loads(result['stdout'].strip().splitlines()[-1])
        except (ValueError, IndexError):
            counts = None
        tests.append(dict(result, name='fake_xe_tests', architecture=arch, sanitizers='address,undefined',
                          counts=counts, passed=result['exit_code'] == 0 and bool(counts) and counts.get('FAIL') == 0))
        compile_link(output, f'bsxe-xe-fake{suffix}', target, TOOL + FAKE, SANITIZE + ['-DBSXE_WITH_FAKE'], env,
                     FRAMEWORKS)
        for name, sources in (('io_iokit_tests', IOKIT_TESTS), ('io_fd_tests', IOFD_TESTS)):
            unit = compile_link(output, f'{name}{suffix}', target, sources, SANITIZE, env, FRAMEWORKS)
            result = run(unit, env, prefix)
            try:
                counts = json.loads(result['stdout'].strip().splitlines()[-1])
            except (ValueError, IndexError):
                counts = None
            tests.append(dict(result, name=name, architecture=arch, sanitizers='address,undefined', counts=counts,
                              passed=result['exit_code'] == 0 and bool(counts) and counts.get('FAIL') == 0))
        probe = compile_link(output, f'abi_probe{suffix}', target, ABI_PROBE, ['-O0'], env)
        result = run(probe, env, prefix)
        abi[arch] = json.loads(result['stdout'])
    abi_equal = len({json.dumps({k: v for k, v in table.items() if k != 'arch'}, sort_keys=True)
                     for table in abi.values()}) == 1
    (output / 'abi.json').write_text(json.dumps(abi, indent=2, sort_keys=True) + '\n')
    (output / 'tests.json').write_text(json.dumps({
        'scope': 'host fake xe, IOKit transport and UAPI-stats parser unit tests plus the ABI probe; bsxe-xe-fake is '
                 'exercised by tools/tests/test_bsxe_xe_tool.py; no kernel or hardware execution',
        'hardware_tested': False, 'abi_equal_across_arches': abi_equal,
        'runs': tests}, indent=2) + '\n')
    for test in tests:
        print(test['stdout'], end='')
        print(test['stderr'], end='')
    if not all(test['passed'] for test in tests):
        raise SystemExit('fake xe, io_iokit or io_fd unit tests failed')
    if not abi_equal:
        raise SystemExit('ABI tables differ between architectures')

    slices = {}
    for arch, target in TARGETS.items():
        binary = compile_link(output, f'bsxe-xe-{arch}', target, TOOL, ['-O2'], env, FRAMEWORKS)
        subprocess.run(['lipo', str(binary), '-verify_arch', arch], check=True, env=env)
        archs = subprocess.check_output(['lipo', '-archs', str(binary)], text=True, env=env).split()
        if archs != [arch]:
            raise SystemExit(f'{binary.name}: unexpected architectures {archs}')
        libraries = [line.strip() for line in subprocess.check_output(
            ['xcrun', 'otool', '-L', str(binary)], text=True, env=env).splitlines()[1:]]
        unexpected = [lib for lib in libraries if not any(name in lib for name in ALLOWED_LIBRARIES)]
        if unexpected:
            raise SystemExit(f'{binary.name}: unexpected linked libraries {unexpected}')
        imports = sorted(line.split()[-1] for line in subprocess.check_output(
            ['xcrun', 'nm', '-u', str(binary)], text=True, env=env).splitlines() if line.strip())
        if any('fake' in symbol for symbol in imports):
            raise SystemExit(f'{binary.name}: production binary references the fake')
        build_version = subprocess.check_output(['xcrun', 'vtool', '-show-build', str(binary)], text=True,
                                                env=env).strip().splitlines()
        minos = [line.split()[1] for line in build_version if line.split()[:1] == ['minos']]
        if minos != [MACOS_MIN]:
            raise SystemExit(f'{binary.name}: LC_BUILD_VERSION minos {minos}, sources.lock wants {MACOS_MIN}')
        slices[arch] = {'binary': binary.name, 'target': target, 'sha256': digest(binary),
                        'size': binary.stat().st_size, 'linked_libraries': libraries, 'imports': imports,
                        'minos': MACOS_MIN, 'build_version': build_version}
    universal = output / 'bsxe-xe'
    subprocess.run(['lipo', '-create', '-output', str(universal)] + [str(output / s['binary']) for s in slices.values()],
                   check=True, env=env)
    manifest = {
        'binary': 'bsxe-xe', 'sha256': digest(universal), 'slices': slices,
        'compiler': subprocess.check_output(['xcrun', 'clang', '--version'], text=True, env=env).splitlines()[0],
        'developer_dir': env.get('DEVELOPER_DIR', ''),
        'sdk': subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True, env=env).strip(),
        'sdk_version': subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-version'], text=True,
                                               env=env).strip(),
        'flags': C_FLAGS, 'macos_min': MACOS_MIN, 'abi': abi[native],
        'host_binaries_sha256': {p.name: digest(p) for p in sorted(output.glob('bsxe-xe-fake*')) if p.is_file()},
        'tests': [{k: t[k] for k in ('name', 'architecture', 'sanitizers', 'passed', 'counts')} for t in tests],
        'hardware_tested': False, 'installed': False,
        'inputs': {str(p.relative_to(ROOT)): digest(p) for p in sorted(set(TOOL + FAKE + FAKE_TESTS + ABI_PROBE +
                                                                           IOKIT_TESTS + IOFD_TESTS + HEADERS +
                                                                           [LOCK, Path(__file__).resolve()]))},
    }
    (output / 'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='new directory for binaries and reports')
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT / 'refs' or ROOT / 'refs' in output.parents:
        raise SystemExit('output must not be inside refs/')
    manifest = build(output)
    print(f"bsxe-xe {manifest['sha256']} ({', '.join(manifest['slices'])}); host tests passed")


if __name__ == '__main__':
    main()
