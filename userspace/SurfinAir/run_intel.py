#!/usr/bin/env python3
"""Compare N3 Intel compute output with native Metal and independent expected bytes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import runpy
compare = runpy.run_path(str(Path(__file__).resolve().parent/'corpus/compare.py'))['compare']


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument("--graphics", action="store_true", help="include every graphics case; unsupported cases fail")
    parser.add_argument("--case", action="append", default=[], help="explicit case IDs for focused runs; other cases remain excluded")
    args = parser.parse_args()
    corpus, build, output = args.corpus.resolve(), args.build.resolve(), args.output.resolve()
    record = json.loads((build/'build.json').read_text())
    for name in ('executable', 'driver'):
        if sha(Path(record[name])) != record[name+'_sha256']:
            raise ValueError(f'build integrity: {name}')
    if sha(build/'baseline.spv') != record.get('baseline_spirv_sha256'):
        raise ValueError('baseline SPIR-V integrity; rebuild if its digest is missing')
    for name, digest in json.loads((corpus/'files.json').read_text()).items():
        if sha(corpus/name) != digest:
            raise ValueError(f'corpus integrity: {name}')
    output.mkdir(parents=True, exist_ok=False)
    index = {s['file']: {f['name']: f['file'] for f in s['functions']}
             for lib in json.loads((corpus/'inventory.json').read_text()) for s in lib['slices']}
    cases = json.loads((corpus/'cases.json').read_text())['cases']
    compute = [c for c in cases if c['kind'] == 'compute']
    selected = cases if args.graphics else compute
    if args.case:
        unknown = set(args.case)-{c['id'] for c in cases}
        if unknown: raise ValueError(f'unknown cases: {sorted(unknown)}')
        selected = [c for c in cases if c['id'] in args.case]
    baseline = next(c for c in compute if c['id'] == 'bigsurf-fill')
    results = []
    for route, case in [('system-spirv', baseline), ('local-spirv', baseline)] + [('direct-nir', c) for c in selected]:
        keys = ('entry',) if case['kind'] == 'compute' else ('vertex', 'fragment')
        for key in keys: case[key+'_air'] = index[case.get(key+'_library', case['library'])][case[key]]
        for linked in case.get('linked', []): linked['air'] = index[linked['library']][linked['function']]
        name = route+'-'+case['id']
        spec, target = output/(name+'.json'), output/(name+'.bin')
        spec.write_text(json.dumps(case, indent=2)+'\n')
        argv = [record['executable'], str(corpus), str(spec), str(target)]
        if route != 'direct-nir':
            argv.append(str(build/'baseline.spv'))
        icd = '/usr/share/vulkan/icd.d/intel_icd.json' if route == 'system-spirv' else record['icd']
        env = dict(os.environ, VK_DRIVER_FILES=icd, AIR2IR3_NIR_VALIDATE='1')
        env.pop('VK_ICD_FILENAMES', None)
        try:
            run = subprocess.run(argv, capture_output=True, timeout=90, env=env)
            code, stdout, stderr = run.returncode, run.stdout, run.stderr
        except subprocess.TimeoutExpired as error:
            code, stdout, stderr = 124, error.stdout or b'', (error.stderr or b'')+b'\nProcess timeout\n'
        (output/(name+'.stdout')).write_bytes(stdout)
        (output/(name+'.stderr')).write_bytes(stderr)
        actual = target.read_bytes() if target.exists() else None
        expected = (corpus/case['expected']).read_bytes()
        native = (corpus/'outputs'/(case['id']+'.bin')).read_bytes()
        oracle_match=code==0 and compare(case,actual,expected)
        native_match=code==0 and compare(case,actual,native)
        native_oracle_match=compare(case,native,expected)
        passed=oracle_match and native_match and native_oracle_match
        results.append({'id': case['id'], 'route': route, 'pass': passed, 'matches_oracle':oracle_match, 'matches_native':native_match, 'native_matches_oracle':native_oracle_match, 'comparison':case.get('comparison','exact_bytes'),
                        'native_bytes_equal':actual==native, 'exit': code, 'argv': argv,
                        'icd': icd, 'icd_sha256': sha(Path(icd)),
                        'expected_sha256': hashlib.sha256(expected).hexdigest(),
                        'native_sha256': hashlib.sha256(native).hexdigest(),
                        'actual_sha256': hashlib.sha256(actual).hexdigest() if actual is not None else None})
        print(f'{name}: {"PASS" if passed else "FAIL"} (exit {code})', flush=True)
        # Stop on the first failure; do not continue GPU submissions after a hang.
        if code != 0:
            break
    report = {'schema': 1, 'runner_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
              'baseline_spirv_sha256': record['baseline_spirv_sha256'],
              'comparison_sha256': hashlib.sha256((Path(__file__).parent/'corpus/compare.py').read_bytes()).hexdigest(),
              'comparison_helpers_sha256': {name: hashlib.sha256((Path(__file__).parent/'corpus'/name).read_bytes()).hexdigest() for name in ['half_transcendental.py', 'fast_roots.py', 'fast_transcendentals.py', 'fast_binary.py', 'power_semantics.py']}, 'pass': len(results) == len(selected)+2 and all(r['pass'] for r in results),
              'build_sha256': sha(build/'build.json'), 'corpus_files_sha256': sha(corpus/'files.json'),
              'excluded_cases': [c['id'] for c in cases if c not in selected],
              'excluded_graphics_cases': [c['id'] for c in cases if c['kind'] != 'compute' and c not in selected], 'cases': results}
    (output/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    raise SystemExit(0 if report['pass'] else 1)


if __name__ == '__main__':
    main()
