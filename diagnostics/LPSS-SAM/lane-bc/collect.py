#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only local target evidence. Never changes power, profiles, EFI or drivers."""
import argparse
import datetime
import hashlib
import json
from pathlib import Path
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--manifest', type=Path, required=True)
p.add_argument('--performed', default='none', help='manual actions actually performed before this capture')
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=False)
commands = {
    'ioreg': ['/usr/sbin/ioreg', '-l', '-w', '0'],
    'battery': ['/usr/bin/pmset', '-g', 'batt'],
    'pm': ['/usr/bin/pmset', '-g', 'log'],
    'power': ['/usr/sbin/system_profiler', 'SPPowerDataType'],
    'kernel': ['/usr/bin/log', 'show', '--last', '15m', '--style', 'compact', '--predicate', 'process == "kernel"'],
    'panic_inventory': ['/bin/ls', '-lt', '/Library/Logs/DiagnosticReports'],
    'system': ['/usr/bin/sw_vers'],
}
results = {}
for name, command in commands.items():
    try:
        result = subprocess.run(command, capture_output=True, timeout=90)
        (a.output/(name+'.txt')).write_bytes(result.stdout + result.stderr)
        results[name] = {'argv': command, 'exit': result.returncode}
    except (OSError, subprocess.TimeoutExpired) as error:
        results[name] = {'argv': command, 'error': str(error)}
manifest = a.manifest.read_bytes()
(a.output/'candidate-manifest.json').write_bytes(manifest)
(a.output/'capture.json').write_text(json.dumps({'utc': datetime.datetime.now(datetime.timezone.utc).isoformat(), 'manifest_sha256': hashlib.sha256(manifest).hexdigest(), 'manual_actions_performed': a.performed, 'commands': results}, indent=2)+'\n')
print('Captured; inspect command failures in capture.json. Evidence may contain machine identifiers; keep private.')
