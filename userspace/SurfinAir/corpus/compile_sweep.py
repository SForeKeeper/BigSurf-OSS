#!/usr/bin/env python3
"""Report every installed desktop AIR base variant, including refused translations."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    results = []
    for lib in json.loads((args.corpus/'inventory.json').read_text()):
        if lib['name'] not in ('SkyLight', 'CoreDisplay', 'QuartzCore'):
            continue
        for sliced in lib['slices']:
            for function in sliced['functions']:
                path = args.corpus/function['file']
                if hashlib.sha256(path.read_bytes()).hexdigest() != function['sha256']:
                    raise ValueError(f'AIR integrity: {path}')
                argv = [str(args.compiler.resolve()), str(path.resolve()), function['name']]
                try:
                    run = subprocess.run(argv, capture_output=True, text=True, timeout=30,
                                         env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))
                    code, stdout, stderr = run.returncode, run.stdout, run.stderr
                except subprocess.TimeoutExpired:
                    code, stdout, stderr = 124, '', 'timeout'
                results.append({'library': lib['name'], 'function': function['name'], 'air_sha256': function['sha256'],
                                'argv': argv, 'exit': code, 'compiled': code == 0, 'stdout': stdout, 'stderr': stderr})
    report = {'schema': 1, 'scope': 'Base variants with no function constants; no backend compile or execution',
              'compiler_sha256': hashlib.sha256(args.compiler.read_bytes()).hexdigest(),
              'total': len(results), 'compiled': sum(r['compiled'] for r in results), 'functions': results}
    (args.output/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({k: report[k] for k in ('scope', 'total', 'compiled')}))


if __name__ == '__main__':
    main()
