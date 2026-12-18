#!/usr/bin/env python3
"""Report the fast-math flags of every installed desktop call to selected AIR intrinsics.

Runs the maintained AIR inspector over each hash-verified desktop function and
collects `direct_callee_fast_math` rows for callees with the given prefixes. A
call carrying nsz (alone or within `fast`) leaves the sign of a zero result
unspecified, so only strict call sites can observe a signed-zero difference.
"""
import argparse
import hashlib
import json
import subprocess
from pathlib import Path

DESKTOP = ('SkyLight', 'CoreDisplay', 'QuartzCore')


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def usage(matrix, corpus, inspector, prefixes):
    if sha(corpus/'files.json') != matrix['corpus_files_sha256']:
        raise ValueError('matrix and corpus differ')
    rows = []
    for function in matrix['functions']:
        if function['library'] not in DESKTOP:
            continue
        if not any(name.startswith(p) for name in function['inspection']['direct_callees'] for p in prefixes):
            continue
        air = corpus/function['file']
        if sha(air) != function['sha256']:
            raise ValueError('AIR integrity: '+function['file'])
        inspection = json.loads(subprocess.run([str(inspector), str(air), function['name']], check=True,
                                               capture_output=True, text=True).stdout)
        flags = inspection.get('direct_callee_fast_math')
        if flags is None:
            raise ValueError('inspector does not record fast-math flags')
        for callee, sets in sorted(flags.items()):
            if any(callee.startswith(p) for p in prefixes):
                rows.append({'library': function['library'], 'function': function['name'], 'air_sha256': function['sha256'],
                             'callee': callee, 'flags': sets})
    def zero_sign_specified(flags):
        return 'fast' not in flags and 'nsz' not in flags.split()
    strict = [r for r in rows if any(zero_sign_specified(f) for f in r['flags'])]
    return {'schema': 1, 'prefixes': prefixes, 'inspector_sha256': sha(inspector), 'matrix_corpus_files_sha256': matrix['corpus_files_sha256'],
            'call_sites': rows, 'zero_sign_specified_call_sites': strict}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--matrix', type=Path, required=True)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--inspector', type=Path, required=True)
    parser.add_argument('--prefix', action='append', required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    report = usage(json.loads(args.matrix.read_text()), args.corpus, args.inspector, args.prefix)
    report['matrix_sha256'] = sha(args.matrix)
    args.output.write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'call_sites': len(report['call_sites']), 'zero_sign_specified': len(report['zero_sign_specified_call_sites'])}))


if __name__ == '__main__':
    main()
