#!/usr/bin/env python3
"""Exercise real ctrl_iface SCAN and upstream mode-cache replacement; no radio.

Relinks the official build's production objects, replacing only DriverConnection.
"""
import argparse
import json
import os
from pathlib import Path
import shlex
import socket
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--crypto', type=Path, required=True)
    args = parser.parse_args()
    build = args.build.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    manifest = json.loads((build / 'build.json').read_text())
    arch = manifest['architecture']
    flags = ['-arch', arch, '-mmacosx-version-min=26.0']
    fixture = out / 'HwModesTransport.o'
    subprocess.run(['xcrun', 'clang', *flags, '-Wall', '-Wextra', '-Werror',
                    '-I' + str(ROOT / 'userspace/BigSurfSupplicant'),
                    '-I' + str(ROOT / 'kexts/BigSurfWiFi/src'), '-c',
                    str(Path(__file__).with_name('HwModesTransport.c')), '-o', str(fixture)], check=True)
    staged = build / 'source/wpa_supplicant'
    # Ask make for its link recipe only. Never compile or modify the official build.
    dry = subprocess.check_output(['make', '-n', '-B', 'V=1', 'wpa_supplicant',
                                   'CC=clang ' + ' '.join(flags)], cwd=staged, text=True)
    recipe = next(shlex.split(line) for line in dry.splitlines()
                  if line.startswith('clang ') and ' -o wpa_supplicant ' in line)
    replaced = 0
    for i, token in enumerate(recipe):
        if token.endswith('/DriverConnection.o'):
            recipe[i] = str(fixture)
            replaced += 1
    assert replaced == 1, 'replace exactly the IOKit transport object'
    binary = out / 'wpa_supplicant-hw-modes'
    recipe[recipe.index('-o') + 1] = str(binary)
    recipe += ['-L' + str(args.crypto.resolve() / 'prefix/lib')]
    subprocess.run(recipe, cwd=staged, check=True)
    # UNIX sockaddr paths must remain short even in a nested worktree.
    with tempfile.TemporaryDirectory(prefix='bs540-') as temporary:
        base = Path(temporary)
        scans = base / 'scans'
        revoke = base / 'revoke'
        config = base / 'wpa.conf'
        config.write_text('ctrl_interface=' + str(base / 'ctrl') + '\nupdate_config=0\n')
        env = dict(os.environ, BS_CHANNEL_SCANS=str(scans), BS_CHANNEL_REVOKE=str(revoke))
        log = (out / 'supplicant.log').open('w')
        process = subprocess.Popen([str(binary), '-D', 'bigsurf', '-i', 'en540', '-c', str(config), '-dd'],
                                   env=env, stdout=log, stderr=subprocess.STDOUT)
        control = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        control.bind(str(base / 'client'))
        control.settimeout(5)
        deadline = time.monotonic() + 10
        try:
            while not (base / 'ctrl/en540').exists():
                assert process.poll() is None, 'supplicant exited during initialization'
                assert time.monotonic() < deadline, 'control socket did not appear'
                time.sleep(0.02)
            control.connect(str(base / 'ctrl/en540'))

            events = []

            def command(text):
                control.send(text.encode())
                while True:
                    reply = control.recv(65536).decode()
                    if reply.startswith('<'):
                        events.append(reply)
                    else:
                        return reply

            def scan_completed():
                while not any('CTRL-EVENT-SCAN-RESULTS' in event for event in events):
                    event = control.recv(65536).decode()
                    assert event.startswith('<'), repr(event)
                    events.append(event)
                events.clear()

            def submitted(count):
                deadline = time.monotonic() + 5
                while True:
                    rows = scans.read_text().splitlines() if scans.exists() else []
                    if len(rows) >= count:
                        return rows
                    assert time.monotonic() < deadline, 'real backend scan request not reached'
                    time.sleep(0.02)

            assert command('ATTACH') == 'OK\n'
            initial_frequencies = command('GET_CAPABILITY freq')
            assert all(str(freq) in initial_frequencies for freq in (2412, 5180, 5280)) and '5300' not in initial_frequencies
            assert command('SCAN TYPE=ONLY freq=5180,5280') == 'OK\n'
            scan_completed()
            assert submitted(1) == ['5180,5280'], 'DFS/no-IR channel retained for passive scan'
            assert command('SCAN TYPE=ONLY freq=5180,5300') == 'OK\n'
            scan_completed()
            assert submitted(2)[1] == '5180', 'disabled channel filtered by real freq_range_to_channel_list'
            assert command('SCAN TYPE=ONLY freq=5300') == 'FAIL\n'
            assert command('SCAN TYPE=ONLY freq=5500') == 'FAIL\n'
            assert len(submitted(2)) == 2, 'no kernel request for disabled/absent-only ranges'
            revoke.touch()
            # Production emits channel-list change within its one-second poll.
            deadline = time.monotonic() + 5
            while '5280' in command('GET_CAPABILITY freq'):
                assert time.monotonic() < deadline, 'upstream mode cache did not refresh'
                time.sleep(0.05)
            assert command('SCAN TYPE=ONLY freq=5280') == 'FAIL\n'
            assert len(submitted(2)) == 2, 'revoked channel not submitted after upstream refresh'
            command('TERMINATE')
            process.wait(timeout=5)
            assert process.returncode == 0
            (out / 'result.json').write_text(json.dumps({'passed': 5, 'skipped': 0,
                'scope': 'real supplicant ctrl_iface, frequency filtering, backend scan2 and live mode-cache refresh; substituted device transport',
                'initial_frequencies': initial_frequencies, 'submitted_frequencies': scans.read_text().splitlines(),
                'hardware_tested': False}, indent=2) + '\n')
            print('PASS HwModes ctrl_iface cases=5 skipped=0')
        finally:
            control.close()
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)
            log.close()


if __name__ == '__main__':
    main()
