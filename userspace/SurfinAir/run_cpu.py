#!/usr/bin/env python3
"""Run every declared N1 case through the N2 AIR→NIR CPU adapter."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import runpy
compare = runpy.run_path(str(Path(__file__).resolve().parent/'corpus/compare.py'))['compare']


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--cpu', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    corpus, cpu, output = args.corpus.resolve(), args.cpu.resolve(), args.output.resolve()
    for name, expected in json.loads((corpus/'files.json').read_text()).items():
        if digest(corpus/name) != expected:
            raise ValueError(f'corpus integrity failed: {name}')
    output.mkdir(parents=True, exist_ok=False)
    index = {}
    for library in json.loads((corpus/'inventory.json').read_text()):
        for sliced in library['slices']:
            index[sliced['file']] = {f['name']: f['file'] for f in sliced['functions']}
    results = []
    for case in json.loads((corpus/'cases.json').read_text())['cases']:
        for key in ('entry',) if case['kind'] == 'compute' else ('vertex', 'fragment'):
            case[key+'_air'] = index[case.get(key+'_library', case['library'])][case[key]]
        for linked in case.get('linked', []):
            linked['air'] = index[linked['library']][linked['function']]
        spec = output/(case['id']+'.json')
        spec.write_text(json.dumps(case, indent=2)+'\n')
        target = output/(case['id']+'.bin')
        argv = [str(cpu), str(corpus), str(spec), str(target)]
        try:
            run = subprocess.run(argv, capture_output=True, timeout=180,
                                 env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1', LP_NUM_THREADS='2'))
            code, stdout, stderr = run.returncode, run.stdout, run.stderr
        except subprocess.TimeoutExpired as error:
            code, stdout, stderr = 124, error.stdout or b'', (error.stderr or b'') + b'\nCPU case timeout\n'
        (output/(case['id']+'.stdout')).write_bytes(stdout)
        (output/(case['id']+'.stderr')).write_bytes(stderr)
        actual = target.read_bytes() if target.exists() else None
        expected = (corpus/case['expected']).read_bytes()
        native = (corpus/'outputs'/(case['id']+'.bin')).read_bytes()
        oracle_match=code==0 and compare(case,actual,expected)
        native_match=code==0 and compare(case,actual,native)
        native_oracle_match=compare(case,native,expected)
        passed=oracle_match and native_match and native_oracle_match
        results.append({'id': case['id'], 'pass': passed, 'matches_oracle':oracle_match, 'matches_native':native_match, 'native_matches_oracle':native_oracle_match, 'comparison':case.get('comparison','exact_bytes'),
                        'native_bytes_equal':actual==native, 'exit': code, 'argv': argv,
                        'expected_sha256': hashlib.sha256(expected).hexdigest(),
                        'native_sha256': hashlib.sha256(native).hexdigest(),
                        'actual_sha256': hashlib.sha256(actual).hexdigest() if actual is not None else None})
        print(f'{case["id"]}: {"PASS" if passed else "FAIL"} (exit {code})', flush=True)
    report = {'schema': 1, 'runner_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              'comparison_sha256': hashlib.sha256((Path(__file__).parent/'corpus/compare.py').read_bytes()).hexdigest(),
              'comparison_helpers_sha256': {name: hashlib.sha256((Path(__file__).parent/'corpus'/name).read_bytes()).hexdigest() for name in ['half_transcendental.py', 'fast_roots.py', 'fast_transcendentals.py', 'fast_binary.py', 'power_semantics.py']}, 'pass': bool(results) and all(r['pass'] for r in results),
              'cpu_sha256': digest(cpu), 'corpus_files_sha256': digest(corpus/'files.json'), 'cases': results}
    (output/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    raise SystemExit(0 if report['pass'] else 1)


if __name__ == '__main__':
    main()
