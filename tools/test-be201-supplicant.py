#!/usr/bin/env python3
"""Run upstream authentication/crypto tests in our verified host supplicant.

Starts only a private global control socket, with no interface or radio.
Terminates the exact child process before returning; never installs a daemon.
"""
import argparse
import hashlib
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--packaged', action='store_true', help='Exercise the packaged executable instead of the build-tree executable')
    args = parser.parse_args()
    build = args.build.resolve()
    manifest = json.loads((build/'build.json').read_text())
    binary = build/('package/bin/wpa_supplicant' if args.packaged else 'source/wpa_supplicant/wpa_supplicant')
    if args.packaged:
        files=manifest.get('package_files',{})
        if files.get('bin/wpa_supplicant')!=manifest['binary_sha256']:
            raise SystemExit('Build manifest does not identify a packaged supplicant')
        for relative,expected in files.items():
            path=(build/'package'/relative).resolve()
            if build/'package' not in path.parents or hashlib.sha256(path.read_bytes()).hexdigest()!=expected:
                raise SystemExit('Package differs from build manifest: '+relative)
    if hashlib.sha256(binary.read_bytes()).hexdigest() != manifest['binary_sha256']:
        raise SystemExit('Binary differs from build manifest')
    if manifest['driver'] not in ('none (host validation only)', 'bigsurf (scan and authentication-frame transport)',
                                 'bigsurf (scan, authentication and association transport)',
                                 'bigsurf (scan, authentication, association and EAPOL transport)',
                                 'bigsurf (scan, authentication, association, EAPOL, CCMP keys and port)',
                                 'bigsurf (scan, authentication, association, EAPOL, CCMP keys, port and local deauthentication)'):
        raise SystemExit('Unknown supplicant build configuration')
    config=(build/'source/wpa_supplicant/.config').read_bytes()
    if hashlib.sha256(config).hexdigest()!=manifest['configuration_sha256'] or b'CONFIG_MODULE_TESTS=y' not in config:
        raise SystemExit('Module-test configuration differs from build manifest')
    result = {'binary_sha256': manifest['binary_sha256'], 'hardware_tested': False,
              'architecture': manifest['architecture'], 'packaged_binary': args.packaged,
              'driver_integration_tested': False, 'module_tests': 'incomplete'}
    # Even when the binary contains a real backend, this command supplies no
    # -i/-c interface/configuration and never issues INTERFACE_ADD. Driver init
    # is not invoked by the global MODULE_TESTS command.
    # Darwin UNIX socket paths are short: use /tmp rather than the user TMPDIR.
    with tempfile.TemporaryDirectory(prefix='bs-wpa-', dir='/tmp') as temp:
        control = str(Path(temp)/'global')
        with (build/'module-tests.log').open('w') as log:
            child = subprocess.Popen([str(binary), '-g', control, '-dd'], stdout=log, stderr=subprocess.STDOUT)
            try:
                deadline = time.monotonic()+10
                while not Path(control).exists():
                    if child.poll() is not None:
                        raise RuntimeError('Supplicant exited before socket creation')
                    if time.monotonic() >= deadline:
                        raise TimeoutError('Supplicant control socket startup timeout')
                    time.sleep(0.05)
                with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client:
                    client.bind(str(Path(temp)/'client'))
                    client.settimeout(60)
                    client.connect(control)
                    client.send(b'MODULE_TESTS')
                    reply = client.recv(4096).decode().strip()
                    result['reply'] = reply
                    if reply != 'OK':
                        raise RuntimeError('Upstream module tests returned '+reply)
                    result['module_tests'] = 'pass'
            finally:
                if child.poll() is None:
                    child.terminate()
                try:
                    child.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait()
                result['child_reaped'] = True
                (build/'module-tests.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
