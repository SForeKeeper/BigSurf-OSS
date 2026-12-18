#!/usr/bin/env python3
"""Inventory AIR calls and execution coverage; this is not a correctness verdict."""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import re
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--llvm-dis', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    corpus = args.corpus.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    cases = json.loads((corpus/'cases.json').read_text())['cases']
    exercised = defaultdict(list)
    for case in cases:
        for key in ('entry',) if case['kind'] == 'compute' else ('vertex', 'fragment'):
            exercised[case['library'], case[key]].append(case['id'])
    libraries, functions = Counter(), []
    calls = defaultdict(set)
    for library in json.loads((corpus/'inventory.json').read_text()):
        for sliced in library['slices']:
            for function in sliced['functions']:
                air = corpus/function['file']
                if hashlib.sha256(air.read_bytes()).hexdigest() != function['sha256']:
                    raise ValueError(f'AIR integrity failed: {air}')
                result = subprocess.run([str(args.llvm_dis), str(air), '-o', '-'],
                                        capture_output=True, text=True, timeout=30)
                if result.returncode:
                    raise RuntimeError(f'{air}: {result.stderr}')
                ir = result.stdout
                # Static direct callees, including dead or unspecialized branches.
                # Keep signatures distinct; do not equate presence with execution.
                names = sorted(set(re.findall(r'\b(?:call|invoke)\b[^\n]*?@(?:"([^"]+)"|([\w.$-]+))\(', ir)))
                names = sorted({a or b for a, b in names})
                identity = f'{library["name"]}/{sliced["name"]}/{function["name"]}'
                for name in names:
                    calls[name].add(identity)
                libraries[library['name']] += 1
                functions.append(dict(function, library=library['name'], identity=identity,
                                      declared_execution_cases=exercised[sliced['file'], function['name']],
                                      direct_callees=names,
                                      function_constant_metadata_present='air.function_constants' in ir))
    report = {'schema': 1, 'meaning': 'Static inventory, not translation or execution acceptance',
              'llvm_dis_version': subprocess.check_output([str(args.llvm_dis), '--version'], text=True),
              'libraries': dict(libraries), 'functions': functions,
              'direct_callees': {key: sorted(value) for key, value in sorted(calls.items())},
              'uncovered_function_count': sum(not f['declared_execution_cases'] for f in functions),
              'limitations': ['Calls in dead branches are included; indirect calls are not enumerated.',
                              'No runtime-generated MSL or specialization expansion.',
                              'Declared cases do not imply successful execution or all variants covered.',
                              'Host OS libraries do not establish Surface OS coverage.']}
    (args.output/'inventory.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'libraries': dict(libraries), 'unique_direct_callees': len(calls),
                      'uncovered_functions': report['uncovered_function_count']}))


if __name__ == '__main__':
    main()
