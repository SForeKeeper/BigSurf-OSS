#!/usr/bin/env python3
"""Compile each distinct generated template AIR through the portable frontend."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--templates', type=Path, required=True)
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=8)
    args = parser.parse_args()
    manifest = json.loads((args.templates/'manifest.json').read_text())
    targets = {}
    for variant in manifest['variants']:
        for function in variant['functions']:
            if sha(args.templates/function['file']) != function['sha256']:
                raise ValueError(f'AIR integrity: {function["file"]}')
            key = function['name']+':'+function['sha256']
            targets.setdefault(key, dict(function, variants=[]))['variants'].append(variant['variant'])
    args.output.mkdir(parents=True, exist_ok=False)

    def run(item):
        argv = [str(args.compiler.resolve()), str((args.templates/item['file']).resolve()), item['name']]
        try:
            result = subprocess.run(argv, capture_output=True, text=True, timeout=60,
                                    env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))
            code, stdout, stderr = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired:
            code, stdout, stderr = 124, '', 'timeout'
        return dict(item, exit=code, compiled=code == 0, stdout=stdout, stderr=stderr)

    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(run, targets.values()))
    report = {'schema': 1, 'scope': 'generated template compile coverage; no runtime/replay acceptance',
              'source_manifest_sha256': sha(args.templates/'manifest.json'), 'compiler_sha256': sha(args.compiler),
              'variants': len(manifest['variants']), 'unique_functions': len(results),
              'compiled_unique_functions': sum(r['compiled'] for r in results),
              'missing_air_variants': [v['variant'] for v in manifest['variants'] if not v['pass']],
              'exit_counts': dict(Counter(r['exit'] for r in results)), 'functions': results,
              'n3_acceptance': 'incomplete'}
    (args.output/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({k: report[k] for k in ('variants', 'unique_functions', 'compiled_unique_functions',
                                           'missing_air_variants', 'exit_counts')}))


if __name__ == '__main__':
    main()
