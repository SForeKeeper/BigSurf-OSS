#!/usr/bin/env python3
"""Build and host-test the Chrome GPU-sandbox launcher (tools/chrome-gpu-launcher, #691) into
a fresh output directory; never installs or starts anything.

  build --output DIR   DIR/Chrome (BigSurf GPU).app, x86_64, macOS 26.0, ad-hoc signed with the
                       hardened runtime (as tools/build-ace.py signs BigSurf Ace.app), and
                       DIR/build.json
  test --output DIR    the decision tests (tests/main.swift against Decision.swift), x86_64,
                       run under Rosetta on arm64

Reads nothing from refs/.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT/'tools/chrome-gpu-launcher'
MINIMUM_MACOS = '26.0'
TARGET = 'x86_64-apple-macos' + MINIMUM_MACOS
APP = 'Chrome (BigSurf GPU).app'
EXECUTABLE = 'ChromeGPULauncher'
APP_ID = 'org.bigsurf.chrome-gpu-launcher'


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def choose_sdk():
    """A macOS 26 SDK when one is installed (the Surface runs 26), else the default."""
    for name in ('macosx26.5', 'macosx26'):
        try:
            return subprocess.check_output(['xcrun', '--sdk', name, '--show-sdk-path'], text=True,
                                           stderr=subprocess.DEVNULL).strip()
        except subprocess.CalledProcessError:
            pass
    tools = sorted(Path('/Library/Developer/CommandLineTools/SDKs').glob('MacOSX26*.sdk'), reverse=True)
    if tools:
        return str(tools[0].resolve())
    return subprocess.check_output(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip()


def swiftc(sdk, output, sources, frameworks, env):
    subprocess.run(['xcrun', 'swiftc', '-sdk', sdk, '-target', TARGET, '-swift-version', '5',
                    '-warnings-as-errors', '-O', *map(str, sources), *frameworks, '-o', str(output)],
                   env=env, check=True)


def fresh(output):
    output = output.resolve()
    if output == ROOT/'refs' or ROOT/'refs' in output.parents:
        raise SystemExit('Output cannot be inside refs/')
    if output.exists():
        raise SystemExit('Choose a fresh output directory')
    output.mkdir(parents=True, mode=0o700)
    return output


def build(args):
    output = fresh(args.output)
    env = dict(os.environ, TMPDIR=str(output))
    sdk = choose_sdk()
    app = output/APP
    (app/'Contents/MacOS').mkdir(parents=True)
    binary = app/'Contents/MacOS'/EXECUTABLE
    swiftc(sdk, binary, [SRC/'Decision.swift', SRC/'main.swift'], ['-framework', 'AppKit'], env)
    subprocess.run(['lipo', str(binary), '-verify_arch', 'x86_64'], check=True)
    shutil.copyfile(SRC/'Info.plist', app/'Contents/Info.plist')
    (app/'Contents/PkgInfo').write_bytes(b'APPL????')
    subprocess.run(['plutil', '-lint', str(app/'Contents/Info.plist')], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['codesign', '--force', '--sign', '-', '--timestamp=none', '--options', 'runtime',
                    '--identifier', APP_ID, str(app)], env=env, check=True)
    subprocess.run(['codesign', '--verify', '--strict', str(app)], check=True)
    info = subprocess.run(['codesign', '-dvvv', str(app)], capture_output=True, text=True, check=True).stderr
    if 'Signature=adhoc' not in info or 'flags=0x10002(adhoc,runtime)' not in info:
        raise SystemExit('Unexpected code signature on ' + str(app))
    cdhash = re.search(r'^CDHash=([0-9a-f]+)$', info, re.M).group(1)
    manifest = {'component': 'Chrome GPU-sandbox launcher (#691)', 'architecture': 'x86_64',
                'minimum_macos': MINIMUM_MACOS, 'sdk': sdk, 'app': APP, 'identifier': APP_ID,
                'signature': 'ad-hoc, hardened runtime', 'cdhash': cdhash, 'executable_sha256': digest(binary),
                'inputs': {str(p.relative_to(ROOT)): digest(p)
                           for p in sorted(SRC.rglob('*')) + [Path(__file__).resolve()] if p.is_file()}}
    (output/'build.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(app)
    print('CDHash', cdhash)


def test(args):
    output = fresh(args.output)
    env = dict(os.environ, TMPDIR=str(output))
    binary = output/'decision-tests'
    swiftc(choose_sdk(), binary, [SRC/'Decision.swift', SRC/'tests/main.swift'], [], env)
    run = subprocess.run(['arch', '-x86_64', str(binary)], capture_output=True, text=True, timeout=60)
    (output/'tests.log').write_text(run.stdout + run.stderr)
    if run.returncode != 0 or not run.stdout.startswith('PASS'):
        raise SystemExit('Tests failed; see ' + str(output/'tests.log'))
    print(run.stdout.strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    for name in ('build', 'test'):
        sub.add_parser(name).add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if os.geteuid() == 0:
        raise SystemExit('Run without root')
    {'build': build, 'test': test}[args.command](args)


if __name__ == '__main__':
    main()
