#!/usr/bin/env python3
"""Join parsed AIR operations, resources, specialization metadata and checked execution evidence."""
import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import subprocess
import runpy
compare = runpy.run_path(str(Path(__file__).resolve().parent/'compare.py'))['compare']

DESKTOP = {'SkyLight', 'CoreDisplay', 'QuartzCore'}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def execution_evidence(corpus, directory, backend, cases):
    report_path = directory/('validation.json' if backend == 'native' else 'results.json')
    report = json.loads(report_path.read_text())
    if backend != 'native' and report['corpus_files_sha256'] != sha(corpus/'files.json'):
        raise ValueError(f'{backend}: evidence belongs to a different corpus')
    passed = set()
    for row in report['cases']:
        if backend == 'intel' and row['route'] != 'direct-nir':
            continue
        name = row['id']
        if name in passed or name not in cases:
            raise ValueError(f'{backend}: duplicate/unknown case {name}')
        if not row['pass']:
            continue
        actual_path = directory/('outputs/'+name+'.bin' if backend == 'native' else
                                 ('direct-nir-' if backend == 'intel' else '')+name+'.bin')
        actual = actual_path.read_bytes()
        expected = (corpus/cases[name]['expected']).read_bytes()
        native_path = corpus/'outputs'/(name+'.bin')
        digest = sha(corpus/cases[name]['expected'])
        if row['actual_sha256'] != sha(actual_path) or row['expected_sha256'] != digest or not compare(cases[name], actual, expected):
            raise ValueError(f'{backend}: output evidence mismatch for {name}')
        if backend != 'native' and (row['exit'] != 0 or row['native_sha256'] != sha(native_path) or not compare(cases[name], actual, native_path.read_bytes())):
            raise ValueError(f'{backend}: invalid passing case {name}')
        passed.add(name)
    return passed, {'report': str(report_path), 'sha256': sha(report_path)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--inspector', type=Path, required=True)
    parser.add_argument('--cpu-results', type=Path)
    parser.add_argument('--intel-results', type=Path)
    parser.add_argument('--inventory-only', action='store_true',
                        help='inspect installed AIR without claiming execution coverage')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if args.inventory_only:
        if args.cpu_results or args.intel_results:
            parser.error('--inventory-only cannot include execution reports')
    elif not args.cpu_results or not args.intel_results:
        parser.error('execution evaluation requires --cpu-results and --intel-results')
    corpus = args.corpus.resolve()
    for name, expected in json.loads((corpus/'files.json').read_text()).items():
        if sha(corpus/name) != expected:
            raise ValueError(f'corpus integrity: {name}')
    cases, evidence, provenance = {}, {}, {}
    if not args.inventory_only:
        cases = {c['id']: c for c in json.loads((corpus/'cases.json').read_text())['cases']}
        for backend, directory in [('native', corpus), ('cpu', args.cpu_results), ('intel', args.intel_results)]:
            evidence[backend], provenance[backend] = execution_evidence(corpus, directory, backend, cases)
    claims_path = Path(__file__).with_name('semantic_claims.json')
    claims = json.loads(claims_path.read_text())['cases']
    exercised = defaultdict(list)
    for case in cases.values():
        for key in ('entry',) if case['kind'] == 'compute' else ('vertex', 'fragment'):
            exercised[case.get(key+'_library', case['library']), case[key]].append(case['id'])
    functions, operation_functions, operation_cases = [], defaultdict(list), defaultdict(set)
    args.output.mkdir(parents=True, exist_ok=False)
    for library in json.loads((corpus/'inventory.json').read_text()):
        for sliced in library['slices']:
            for function in sliced['functions']:
                run = subprocess.run([str(args.inspector.resolve()), str(corpus/function['file']), function['name']],
                                     capture_output=True, text=True, timeout=30)
                if run.returncode:
                    raise RuntimeError(f'{function["name"]}: {run.stderr}')
                parsed = json.loads(run.stdout)
                identity = f'{library["name"]}/{sliced["name"]}/{function["name"]}'
                case_ids = exercised[sliced['file'], function['name']]
                operations = {f'llvm:{name}' for name in parsed['opcodes']}
                operations.update(('air:' if name.startswith('air.') else 'intrinsic:')+name
                                  for name in parsed['direct_callees'] if name.startswith(('air.', 'llvm.')))
                for operation in operations:
                    if library['name'] in DESKTOP:
                        operation_functions[operation].append(identity)
                    operation_cases[operation].update(case_ids)
                constants = [{'global': r[0], 'type': r[1], 'name': r[2], 'index': r[3]}
                             for r in parsed['air_metadata'].get('air.function_constants', [])]
                functions.append(dict(function, library=library['name'], identity=identity, library_file=sliced['file'],
                                      cases=case_ids, function_constants=constants, inspection=parsed))
    matrix = {}
    for operation, owners in sorted(operation_functions.items()):
        explicit = {name for name, claim in claims.items() if operation in claim['operations']}
        # Claims absent from the actual AIR are reported, never credited.
        matched = explicit & operation_cases[operation]
        matrix[operation] = {
            'desktop_functions': sorted(owners), 'present_in_declared_cases': sorted(operation_cases[operation]),
            'explicit_claims': {name: claims[name]['scope'] for name in sorted(matched)},
            'claimed_but_absent_from_air': sorted(explicit - matched),
            'passing_presence': {backend: sorted(operation_cases[operation] & passed) for backend, passed in evidence.items()},
            'passing_semantic_cases': {backend: sorted(matched & passed) for backend, passed in evidence.items()}}
    summary = {'desktop_functions': sum(f['library'] in DESKTOP for f in functions),
               'llvm_opcodes': sum(k.startswith('llvm:') for k in matrix),
               'air_signatures': sum(k.startswith('air:') for k in matrix),
               'llvm_intrinsic_signatures': sum(k.startswith('intrinsic:') for k in matrix),
               'indirect_calls': sum(f['inspection']['indirect_calls'] for f in functions if f['library'] in DESKTOP),
               'desktop_functions_with_constants': sum(bool(f['function_constants']) for f in functions if f['library'] in DESKTOP),
               'explicit_semantic_operations_by_backend': {b: sum(bool(r['passing_semantic_cases'][b]) for r in matrix.values()) for b in evidence},
               'operations_without_explicit_semantic_case': sum(not r['explicit_claims'] for r in matrix.values())}
    report = {'schema': 1, 'scope': 'unspecialized module inventory; passing presence is not semantic coverage',
              'acceptance': 'incomplete', 'inventory_only': args.inventory_only, 'summary': summary, 'functions': functions, 'operations': matrix,
              'evidence': provenance, 'corpus_files_sha256': sha(corpus/'files.json'),
              'inspector_sha256': sha(args.inspector), 'semantic_claims_sha256': sha(claims_path),
              'os': json.loads((corpus/'provenance.json').read_text())['os']}
    (args.output/'matrix.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
