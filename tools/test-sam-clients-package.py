#!/usr/bin/env python3
"""Exercise offline qualification packaging using independent tiny EFI fixtures."""
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent
script = ROOT/'diagnostics/LPSS-SAM/lane-bc/prepare.py'
with tempfile.TemporaryDirectory(prefix='bigsurf-package-') as directory:
    area = Path(directory)
    for name in ('baseline', 'candidate'):
        root = area/name
        contents = root/'OC/Kexts/Test.kext/Contents'
        contents.mkdir(parents=True)
        (contents/'Info.plist').write_bytes(plistlib.dumps({
            'CFBundleIdentifier': 'test.bundle', 'OSBundleLibraries': {'com.apple.kpi.iokit': '1'}}))
        (root/'OC/config.plist').write_bytes(plistlib.dumps({'Kernel': {'Add': [{
            'Enabled': True, 'BundlePath': 'Test.kext', 'ExecutablePath': '', 'PlistPath': 'Contents/Info.plist'}]}}))
    args = [sys.executable, '-I', str(script), '--baseline-efi', str(area/'baseline'),
            '--candidate-efi', str(area/'candidate'), '--output', str(area/'package')]
    subprocess.run(args, check=True)
    subprocess.run(args + ['--verify'], check=True)
    (area/'package/candidate/OC/config.plist').write_bytes(b'changed')
    assert subprocess.run(args + ['--verify'], capture_output=True).returncode != 0
    config_path = area/'candidate/OC/config.plist'
    config = plistlib.loads(config_path.read_bytes())
    config['Kernel']['Add'][0]['BundlePath'] = '../escape'
    config_path.write_bytes(plistlib.dumps(config))
    args[-1] = str(area/'unsafe')
    assert subprocess.run(args, capture_output=True).returncode != 0
    config['Kernel']['Add'][0]['BundlePath'] = 'Test.kext'
    config_path.write_bytes(plistlib.dumps(config))
    info = area/'candidate/OC/Kexts/Test.kext/Contents/Info.plist'
    info.write_bytes(plistlib.dumps({'CFBundleIdentifier': 'test.bundle',
                                    'OSBundleLibraries': {'missing.provider': '1'}}))
    args[-1] = str(area/'missing')
    assert subprocess.run(args, capture_output=True).returncode != 0
print('PASS: exact copies, manifest verification, tampering/path escape/missing provider rejection')
