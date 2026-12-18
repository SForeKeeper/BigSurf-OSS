#!/usr/bin/env python3
"""Exercise production credential storage on isolated files; no service/radio access."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--arch', choices=('arm64', 'x86_64'), default=platform.machine())
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT/'refs' or ROOT/'refs' in output.parents:
        raise SystemExit('Never write inside refs/')
    output.mkdir(mode=0o700, parents=True, exist_ok=False)
    owned = ROOT/'userspace/BigSurfSupplicant'
    inputs = [owned/'SecretStore.c', owned/'SecretStore.h', owned/'credentialctl.c',
              owned/'tests/SecretStoreTests.c', Path(__file__).resolve()]
    hashes = {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}
    env = dict(os.environ, TMPDIR=str(output), ASAN_OPTIONS='detect_leaks=0:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    common = ['xcrun', 'clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-arch', args.arch,
              '-mmacosx-version-min=26.0', '-g', '-fsanitize=address,undefined',
              '-fno-omit-frame-pointer', str(owned/'SecretStore.c')]
    for source, binary in ((owned/'tests/SecretStoreTests.c', 'tests'), (owned/'credentialctl.c', 'credentialctl')):
        subprocess.run(common+[str(source), '-o', str(output/binary)], env=env, check=True)
    store = output/'store'; store.mkdir(mode=0o700)
    result = subprocess.run([str(output/'tests'), str(store)], env=env, text=True, capture_output=True, check=True)
    assert result.stdout.startswith('PASS SecretStoreTests\nchecks=')
    checks = []
    def cli(operation, directory=store, identifier='test', secret=None, success=True):
        # Secret input is intentionally absent from recorded commands/results.
        r = subprocess.run([str(output/'credentialctl'), operation, str(directory), identifier],
                           input=secret, env=env, capture_output=True)
        assert (r.returncode == 0) == success, (operation, r.returncode)
        if secret:
            assert secret not in r.stdout+r.stderr
        assert not r.stdout
    secret = b'fixture-quote"-slash\\-unicode-\xf0\x9f\x94\x91'
    cli('put', secret=secret)
    assert (store/'test').read_bytes() == secret and (store/'test').stat().st_mode & 0o7777 == 0o600
    checks.append('stdin provisioning preserves exact bytes, private mode and empty output')
    cli('put', secret=b'new-fixture')
    assert (store/'test').read_bytes() == b'new-fixture'
    assert not list(store.glob('.new-*'))
    checks.append('replacement commits new contents with no temporary files')
    cli('put', secret=b'', success=False)
    cli('put', secret=b'x'*1025, success=False)
    cli('put', secret=b'bad\0value', success=False)
    assert (store/'test').read_bytes() == b'new-fixture'
    checks.append('invalid lengths and NUL do not overwrite existing secret')
    alias = output/'alias';alias.symlink_to(store, target_is_directory=True)
    cli('put', directory=alias, secret=secret, success=False)
    unsafe = output/'unsafe';unsafe.mkdir(mode=0o777);unsafe.chmod(0o777)
    nested = unsafe/'store';nested.mkdir(mode=0o700)
    cli('put', directory=nested, secret=secret, success=False)
    assert not list(nested.iterdir())
    checks.append('symlink and writable ancestor rejected without filesystem mutation')
    cli('remove');assert not (store/'test').exists()
    cli('remove', success=False)
    checks.append('removal and absent-credential error')
    for p, h in hashes.items():
        assert hashlib.sha256(Path(p).read_bytes()).hexdigest() == h
    report = {'hardware_tested': False, 'service_installed': False, 'architecture': args.arch,
              'inputs': hashes, 'store_tests': result.stdout.strip(), 'cli_checks': checks,
              'verdict': 'pass'}
    (output/'tests.json').write_text(json.dumps(report, indent=2)+'\n')
    print(result.stdout.strip());print('PASS credential CLI checks='+str(len(checks)))


if __name__ == '__main__':
    main()
