#!/usr/bin/env python3
"""Build explicit opt-in macOS 12+ user observer; never installs or runs it."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
ROOT = Path(__file__).resolve().parent.parent
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--output', required=True, type=Path)
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=False)
inputs = [ROOT/'drivers/SAMClients/low-power-observer.mm', ROOT/'drivers/SAMClients/LowPowerPolicy.hpp', Path(__file__).resolve()]
def hashes():
    return {str(path): hashlib.sha256(path.read_bytes()).hexdigest() for path in inputs}
frozen = hashes()
env = dict(os.environ, DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer')
binary = a.output/'sam-low-power-observer'
command = ['/usr/bin/xcrun', 'clang++', '-std=c++14', '-target', 'x86_64-apple-macos12.0',
           '-fobjc-arc', '-fblocks', '-Wall', '-Wextra', '-Werror', '-framework', 'Foundation',
           '-framework', 'IOKit', str(inputs[0]), '-o', str(binary)]
subprocess.run(command, check=True, env=env)
subprocess.run(['/usr/bin/lipo', str(binary), '-verify_arch', 'x86_64'], check=True)
if hashes() != frozen:
    raise SystemExit('inputs changed during build')
(a.output/'manifest.json').write_text(json.dumps({'inputs': frozen, 'argv': command,
    'sdk': subprocess.check_output(['/usr/bin/xcrun', '--show-sdk-path'], env=env, text=True).strip(),
    'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest()}, indent=2)+'\n')
print(binary)
