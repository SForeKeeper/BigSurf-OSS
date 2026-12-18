#!/usr/bin/env python3
"""Build and host-test bigsurf-field (Field F2a, #881) into a fresh output directory; installs nothing.

  build --output DIR [--arch x86_64|native]   DIR/bigsurf-field (macOS 26.0, C++17, ad-hoc signed; the stall loop of
                                              tools/stall-recorder/bigsurf-stall.c compiled in with main renamed),
                                              DIR/org.bigsurf.field.plist
                                              and DIR/build.json
  test --output DIR                           the host tests (tests/FieldTests.cpp, tests/WindowTests.cpp against
                                              doubles), native arch

The plist starts the daemon with --clone <this checkout>, so the per-boot record names the installs of the clone it
was built in (the Surface's own clone). Filing (#876) is not scheduled: the owner asks an agent to run
`bigsurf.py field file RUN`.
Reads nothing from refs/.
"""
import argparse
import hashlib
import json
import os
import plistlib
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
STALL = ROOT / 'tools/stall-recorder'
MINIMUM_MACOS = '26.0'
LABEL = 'org.bigsurf.field'
BINARY = '/usr/local/libexec/bigsurf-field'
WARN = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-result']


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def fresh(output):
    output = output.resolve()
    if output == ROOT / 'refs' or ROOT / 'refs' in output.parents:
        raise SystemExit('Output cannot be inside refs/')
    if output.exists():
        raise SystemExit('Choose a fresh output directory')
    output.mkdir(parents=True)
    return output


def commit():
    r = subprocess.run(['git', '-C', str(ROOT), 'rev-parse', '--short=8', 'HEAD'], capture_output=True, text=True)
    return r.stdout.strip() or 'unknown'


def plist():
    return {'Label': LABEL,
            'ProgramArguments': [BINARY, 'run', '--clone', str(ROOT)],
            # as org.bigsurf.stall: without it launchd's light limits coalesce the 50 ms loop's timer (run Z5)
            'ProcessType': 'Interactive', 'RunAtLoad': True, 'KeepAlive': True, 'ThrottleInterval': 30,
            'StandardErrorPath': '/var/log/bigsurf-field.err'}


def choose_sdk():
    """A macOS 26 SDK when one is installed (the Surface runs 26), else the default."""
    for name in ('macosx26.5', 'macosx26'):
        r = subprocess.run(['xcrun', '--sdk', name, '--show-sdk-path'], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout.strip()
    tools = sorted(Path('/Library/Developer/CommandLineTools/SDKs').glob('MacOSX26*.sdk'), reverse=True)
    if tools:
        return str(tools[0].resolve())
    return subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()


def compile_binary(out, arch, defines=()):
    archs = [] if arch == 'native' else ['-arch', arch]
    common = archs + ['-isysroot', choose_sdk(), f'-mmacosx-version-min={MINIMUM_MACOS}', '-O2']
    stall_o = out.with_suffix('.stall.o')
    subprocess.run(['xcrun', 'clang', '-std=gnu17', *WARN, *common, '-Dmain=bigsurf_stall_main', '-c',
                    str(STALL / 'bigsurf-stall.c'), '-o', str(stall_o)], check=True)
    subprocess.run(['xcrun', 'clang++', '-std=c++17', *WARN, *common, *defines, '-I', str(HERE),
                    '-I', str(STALL), str(HERE / 'bigsurf-field.cpp'), str(stall_o), '-framework', 'IOKit',
                    '-framework', 'CoreFoundation', '-lz', '-o', str(out)], check=True)
    stall_o.unlink()


def build(args):
    output = fresh(args.output)
    binary = output / 'bigsurf-field'
    compile_binary(binary, args.arch, [f'-DBSF_COMMIT="{commit()}"'])
    subprocess.run(['codesign', '--force', '--sign', '-', str(binary)], check=True, capture_output=True)
    p = output / f'{LABEL}.plist'
    p.write_bytes(plistlib.dumps(plist()))
    subprocess.run(['plutil', '-lint', str(p)], check=True, stdout=subprocess.DEVNULL)
    manifest = {'component': 'bigsurf-field (#881)', 'arch': args.arch, 'minimum_macos': MINIMUM_MACOS,
                'sdk': choose_sdk(),
                'commit': commit(), 'binary_sha256': digest(binary), 'plist_sha256': digest(p),
                'inputs': {str(f.relative_to(ROOT)): digest(f) for f in
                           sorted(list(HERE.glob('*.hpp')) + list(HERE.glob('*.cpp')) +
                                  [STALL / 'bigsurf-stall.c', STALL / 'stall_core.h', Path(__file__).resolve()])}}
    (output / 'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(binary)


def test(args):
    output = fresh(args.output)
    for name in ('FieldTests', 'WindowTests'):   # WindowTests: F1 window and F6 telemetry cores (#872, #877)
        exe = output / name
        subprocess.run(['xcrun', 'clang++', '-std=c++17', *WARN, '-g', '-fsanitize=address,undefined', '-I',
                        str(HERE), '-I', str(STALL), str(HERE / f'tests/{name}.cpp'), '-lz', '-o', str(exe)],
                       check=True)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        (output / f'{name}.log').write_text(run.stdout + run.stderr)
        print(run.stdout.strip())
        if run.returncode:
            raise SystemExit(run.stderr.strip() or f'{name} failed; see ' + str(output / f'{name}.log'))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    b = sub.add_parser('build')
    b.add_argument('--output', type=Path, required=True)
    b.add_argument('--arch', default='x86_64', choices=('x86_64', 'native'))
    b.add_argument('--developer-dir', help='accepted from tools/bigsurf.py build; xcrun follows DEVELOPER_DIR')
    sub.add_parser('test').add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if getattr(args, 'developer_dir', None):
        os.environ['DEVELOPER_DIR'] = args.developer_dir
    {'build': build, 'test': test}[args.command](args)


if __name__ == '__main__':
    main()
