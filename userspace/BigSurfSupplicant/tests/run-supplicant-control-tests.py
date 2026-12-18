#!/usr/bin/env python3 -I
"""Build and run the SupplicantControl tests against the staged upstream wpa_ctrl.

Run with `python3 -I`. Reads the verified staged release tree produced by
tools/build-be201-supplicant.py (never refs/). Every staged file that is compiled
or included is hash-checked against build.json and, for the compiled units,
against constants pinned here, before any compile step. Fixtures live in a
fresh short owner-private directory under build/; evidence goes to a fresh
build/supplicant-control-tests-NNN. Never contacts a supplicant or radio.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[3]
SOURCE = ROOT / 'userspace/BigSurfSupplicant'
# Staged upstream files compiled into the adapter (wpa_supplicant 2.12 at the
# pinned commit). Must also equal build.json's source_hashes entries.
PINNED = {
    'src/common/wpa_ctrl.c': '482839d354b9c53e19e6a766ff5be054980607dd94e53efee9762dbda40f0f26',
    'src/common/wpa_ctrl.h': 'fd533934181c2e1395d3a1c78f6ae1dc6ec43033552679b1e773018cd8ce06d6',
    'src/utils/os_unix.c': 'a162b1cfcc45bfa0e0f5c85e7e5906fe037b825bc8ab2a2b2a62a4366620862c',
}
UPSTREAM_UNITS = ('src/common/wpa_ctrl.c', 'src/utils/os_unix.c')
LOCAL_UNITS = ('SupplicantControl.c', 'SecretStore.c', 'ServiceConfig.c', 'tests/SupplicantControlTests.c')
LOCAL_HEADERS = ('SupplicantControl.h', 'SecretStore.h', 'ServiceConfig.h', 'MlScanInfo.h')
DEFINES = ['-D_DARWIN_C_SOURCE', '-DCONFIG_CTRL_IFACE', '-DCONFIG_CTRL_IFACE_UNIX',
           # Only reached for a non-absolute client path, which the adapter never
           # passes; a root-owned unwritable directory makes that fail closed.
           '-DCONFIG_CTRL_IFACE_CLIENT_DIR="/var/empty"']
WARNINGS = ['-Wall', '-Wextra', '-Werror']


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def fail(message):
    print('refusing: ' + message, file=sys.stderr)
    sys.exit(2)


def run(command, log, env=None, timeout=300):
    started = time.monotonic()
    result = subprocess.run(command, cwd=ROOT, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, timeout=timeout)
    elapsed = time.monotonic() - started
    with log.open('a') as handle:
        handle.write('$ ' + ' '.join(command) + '\n' + result.stdout +
                     'exit %d (%.2f s)\n\n' % (result.returncode, elapsed))
    return result, elapsed


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--evidence', default='build/supplicant-control-tests-002')
    parser.add_argument('--fixtures', default='build/scf-002')
    parser.add_argument('--staged', default='build/be201-supplicant-efede3b')
    arguments = parser.parse_args()
    evidence, fixtures, build = (ROOT / arguments.evidence, ROOT / arguments.fixtures,
                                 ROOT / arguments.staged)
    staged = build / 'source'
    for path in (evidence, fixtures):
        if ROOT / 'build' not in path.parents or path.exists():
            fail('%s must be a fresh path under build/' % path)
    if (ROOT / 'refs') in staged.resolve().parents:
        fail('staged source must not come from refs/')

    # Pin the manifest to the build tool's release identity (read as text).
    tool = (ROOT / 'tools/build-be201-supplicant.py').read_text()
    commit = re.search(r"^COMMIT = '([0-9a-f]{40})'$", tool, re.M).group(1)
    archive = re.search(r"^ARCHIVE_SHA256 = '([0-9a-f]{64})'$", tool, re.M).group(1)
    manifest = json.loads((build / 'build.json').read_text())
    if manifest.get('commit') != commit or manifest.get('archive_sha256') != archive:
        fail('build.json release identity differs from tools/build-be201-supplicant.py')
    hashes = manifest['source_hashes']
    for relative, expected in PINNED.items():
        file = staged / relative
        if file.is_symlink() or not file.is_file():
            fail('missing staged ' + relative)
        if hashes.get(relative) != expected or sha256(file) != expected:
            fail('hash mismatch for staged ' + relative)

    evidence.mkdir(mode=0o700)
    fixtures.mkdir(mode=0o700)
    os.chmod(fixtures, 0o700)
    log = evidence / 'commands.log'
    includes = ['-I' + str(SOURCE), '-I' + str(staged / 'src'), '-I' + str(staged / 'src/utils'),
                '-I' + str(staged / 'src/common')]
    base = ['clang', '-std=c11', '-mmacosx-version-min=26.0'] + DEFINES + WARNINGS + includes

    # Preprocess only to enumerate dependencies; verify every staged one.
    dependencies = set()
    for unit in [str(staged / u) for u in UPSTREAM_UNITS] + [str(SOURCE / u) for u in LOCAL_UNITS]:
        result, _ = run(base + ['-DBS_SUPPLICANT_CONTROL_TESTING', '-MM', '-MT', 'x', unit], log)
        if result.returncode:
            fail('dependency scan failed for ' + unit)
        for token in result.stdout.replace('\\\n', ' ').split()[1:]:
            dependencies.add(Path(token).resolve())
    staged_resolved = staged.resolve()
    verified = {}
    for dependency in sorted(dependencies):
        if staged_resolved in dependency.parents:
            relative = dependency.relative_to(staged_resolved).as_posix()
            if relative not in hashes or sha256(dependency) != hashes[relative]:
                fail('staged dependency not in or differs from build.json: ' + relative)
            verified[relative] = hashes[relative]
        elif SOURCE.resolve() not in dependency.parents and not str(dependency).startswith(
                ('/Library/Developer/', '/Applications/Xcode', '/usr/include')):
            fail('unexpected dependency ' + str(dependency))
    inputs = {
        'build.json': sha256(build / 'build.json'),
        'tools/build-be201-supplicant.py': sha256(ROOT / 'tools/build-be201-supplicant.py'),
        'release_commit': commit, 'release_archive_sha256': archive,
        'staged_dependencies_verified_against_build_json': verified,
        'local': {name: sha256(SOURCE / name) for name in LOCAL_UNITS + LOCAL_HEADERS},
        'runner': sha256(Path(__file__)),
    }
    (evidence / 'input-hashes.json').write_text(json.dumps(inputs, indent=2, sort_keys=True) + '\n')

    local_units = [SOURCE / u for u in LOCAL_UNITS]
    upstream_units = [staged / u for u in UPSTREAM_UNITS]
    # Upstream headers/units carry unused parameters; only those two units get
    # -Wno-unused-parameter. All BigSurf units build with -Wall -Wextra -Werror.
    upstream_extra = ['-Wno-unused-parameter']
    configurations = [
        ('arm64-asan-ubsan', ['-arch', 'arm64', '-O1', '-g', '-fno-omit-frame-pointer',
                              '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                              '-DBS_SUPPLICANT_CONTROL_TESTING'], True),
        ('arm64-production-transport', ['-arch', 'arm64', '-O2'], True),
        ('x86_64-injection', ['-arch', 'x86_64', '-O2', '-DBS_SUPPLICANT_CONTROL_TESTING'], True),
    ]
    summary = {'host': {'machine': platform.machine(), 'mac_ver': platform.mac_ver()[0],
                        'clang': subprocess.run(['clang', '--version'], stdout=subprocess.PIPE,
                                                text=True).stdout.splitlines()[0]},
               'runs': {}}
    status = 0
    for index, (name, flags, execute) in enumerate(configurations):
        binary = evidence / ('SupplicantControlTests-' + name)
        objects, result = [], None
        for unit in local_units + upstream_units:
            target = evidence / ('%s-%s.o' % (name, unit.stem))
            extra = upstream_extra if unit in upstream_units else []
            result, _ = run(base + flags + extra + ['-c', str(unit), '-o', str(target)], log)
            if result.returncode:
                break
            objects.append(str(target))
        if result.returncode == 0:
            link = ['clang', '-mmacosx-version-min=26.0'] + [f for f in flags if f.startswith(('-arch', 'arm64', 'x86_64', '-fsanitize'))]
            result, _ = run(link + objects + ['-o', str(binary)], log)
        entry = {'compile_exit': result.returncode, 'compile_output': result.stdout.strip()}
        # Production-mode adapter object alone (no test hook), for the record.
        obj = evidence / ('SupplicantControl-' + name + '.o')
        objflags = [f for f in flags if not f.startswith('-fsanitize') and f != '-DBS_SUPPLICANT_CONTROL_TESTING']
        oresult, _ = run(base + objflags + ['-c', str(SOURCE / 'SupplicantControl.c'), '-o', str(obj)], log)
        entry['production_object_exit'] = oresult.returncode
        if oresult.returncode == 0:
            entry['production_object_sha256'] = sha256(obj)
            text = obj.read_bytes()
            entry['command_literals'] = sorted({m.decode() for m in re.findall(
                rb'(?:STATUS|LIST_NETWORKS|GET_NETWORK[ -~]*|SELECT_NETWORK[ -~]*|ENABLE_NETWORK[ -~]*|'
                rb'DISCONNECT|RECONFIGURE|SCAN TYPE=ONLY|BSS [ -~]*|SET[ _][ -~]*|SAVE_CONFIG|'
                rb'PASSPHRASE|psk|FLUSH[ -~]*)(?=\x00)', text)})
            # The only SET literals are the two fixed radio commands; FLUSH
            # (upstream radio_disable(0)) must never be emitted.
            unexpected = [literal for literal in entry['command_literals']
                          if literal.startswith('FLUSH') or (literal.startswith(('SET ', 'SET_'))
                          and literal not in ('SET radio_disabled 1', 'SET radio_disabled 0'))]
            entry['unexpected_command_literals'] = unexpected
            if unexpected or not {'SET radio_disabled 1', 'SET radio_disabled 0'} <= set(entry['command_literals']):
                status = 1
        if result.returncode == 0 and execute:
            entry['binary_sha256'] = sha256(binary)
            run_dir = fixtures / str(index)
            run_dir.mkdir(mode=0o700)
            os.chmod(run_dir, 0o700)
            env = {'PATH': '/usr/bin:/bin', 'BS_CONTROL_FIXTURE_BASE': str(run_dir),
                   'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                   'UBSAN_OPTIONS': 'print_stacktrace=1:halt_on_error=1'}
            command = ([str(binary)] if name.startswith('arm64') else ['arch', '-x86_64', str(binary)])
            tresult, elapsed = run(command, log, env=env)
            entry.update({'test_exit': tresult.returncode, 'test_seconds': round(elapsed, 2),
                          'test_output': tresult.stdout.strip().splitlines()})
            match = re.search(r'PASS \((\d+) checks\)', tresult.stdout)
            entry['checks'] = int(match.group(1)) if match else None
            if tresult.returncode:
                status = 1
        if result.returncode or oresult.returncode:
            status = 1
        summary['runs'][name] = entry
    (evidence / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    for name, entry in summary['runs'].items():
        print('%-28s compile=%s object=%s test=%s checks=%s %ss' % (
            name, entry['compile_exit'], entry['production_object_exit'], entry.get('test_exit'),
            entry.get('checks'), entry.get('test_seconds')))
    print('evidence: ' + str(evidence))
    return status


if __name__ == '__main__':
    sys.exit(main())
