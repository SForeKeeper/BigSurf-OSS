#!/usr/bin/env python3
"""Resolve captured Core Animation constants against AIR metadata and compile each stage."""
import argparse
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess

# Public MTLDataType scalar values; vector2/3/4 immediately follow each scalar.
TYPES = {'float': ('f', 3), 'half': ('e', 16), 'int': ('i', 29), 'uint': ('I', 33),
         'short': ('h', 37), 'ushort': ('H', 41), 'char': ('b', 45), 'uchar': ('B', 49), 'bool': ('?', 53)}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def decode_constant(record, declared):
    match = re.fullmatch(r'(float|half|int|uint|short|ushort|char|uchar|bool)([234])?', declared)
    if not match or 'capture_error' in record:
        raise ValueError(f'unsupported captured constant type {declared}')
    fmt, metal_type = TYPES[match[1]]
    count = int(match[2] or 1)
    if record['type'] != metal_type+count-1 or record['byte_order'] != 'little':
        raise ValueError(f'captured Metal type differs from AIR declaration {declared}')
    data = bytes.fromhex(record['bytes_hex'])
    if len(data) != struct.calcsize('<'+fmt*count):
        raise ValueError(f'constant size differs for {declared}')
    values = [int(v) if isinstance(v, bool) else v for v in struct.unpack('<'+fmt*count, data)]
    if not all(math.isfinite(v) for v in values):
        raise ValueError('nonfinite captured constants need an explicit CLI representation')
    return values[0] if count == 1 else values


def resolve_stage(record, stage, matrix):
    """Resolve one captured function record to its AIR function and typed constants."""
    candidates = [f for f in matrix['functions'] if f['stage'] == stage and f['name'] == record['source_name']]
    if len(candidates) != 1:
        raise ValueError('AIR source lookup missing or ambiguous')
    function = candidates[0]
    by_name = {c['name']: c for c in function['function_constants']}
    by_index = {str(c['index']): c for c in function['function_constants']}
    constants, ignored = {}, []
    if by_name and not record['specialization_observed']:
        raise ValueError('specialization creation was not observed')
    for key, value in record['captured_constants'].items():
        kind, name = key.split(':', 1)
        table = by_name if kind == 'name' else by_index if kind == 'index' else None
        if table is None:
            raise ValueError('unknown constant assignment kind')
        if name not in table:
            # Metal ignores values for constants the function does not declare; Core Animation
            # shares one constant-values object across its kernels.
            ignored.append(key); continue
        declaration = table[name]
        index = str(declaration['index'])
        decoded = decode_constant(value, declaration['type'])
        if index in constants and constants[index] != decoded:
            raise ValueError('conflicting named/indexed assignments')
        constants[index] = decoded
    result = {'entry': function['name'], 'file': function['file'], 'air_sha256': function['sha256'],
              'constants': constants, 'unset_indices': sorted(set(by_index)-set(constants))}
    if ignored:
        result['ignored_constants'] = sorted(ignored)
    return result


def export_stages(capture, matrix):
    stages, gaps = [], []
    for i, pipeline in enumerate(capture['pipelines']):
        for stage in ('vertex', 'fragment'):
            record = pipeline[stage]
            if not record:
                continue
            try:
                stages.append(dict(pipeline=i, stage=stage, **resolve_stage(record, stage, matrix)))
            except (ValueError, KeyError) as error:
                gaps.append({'pipeline': i, 'stage': stage, 'reason': str(error)})
    return stages, gaps


def export_kernel_stages(capture, matrix):
    """Resolve compute and tile pipeline functions, which the AIR corpus records as kernels."""
    stages, gaps = [], []
    for pipeline in capture.get('compute_pipelines', []):
        try:
            stages.append(dict(compute_pipeline=pipeline['id'], kind=pipeline['kind'],
                               **resolve_stage(pipeline['function'], 'kernel', matrix)))
        except (ValueError, KeyError) as error:
            gaps.append({'compute_pipeline': pipeline['id'], 'kind': pipeline.get('kind'), 'reason': str(error)})
    return stages, gaps



def apply_backend_contract(stages, contract, capture_sha256):
    result = [dict(stage) for stage in stages]
    if contract is not None:
        if not isinstance(contract, dict) or contract.get('schema') != 1 or contract.get('capture_sha256') != capture_sha256 or not isinstance(contract.get('stages'), list):
            raise ValueError('backend contract must bind this capture hash and provide schema1 stages')
        lookup = {(stage['pipeline'], stage['stage']): stage for stage in result}
        seen = set()
        for record in contract['stages']:
            if not isinstance(record, dict) or type(record.get('pipeline')) is not int or record.get('stage') not in ('vertex', 'fragment'):
                raise ValueError('invalid backend contract stage identity')
            key = (record['pipeline'], record['stage'])
            if key not in lookup or key in seen:
                raise ValueError('unknown or duplicate backend contract stage')
            stage = lookup[key]
            if record.get('air_sha256') != stage['air_sha256']:
                raise ValueError('backend contract AIR hash differs')
            if not isinstance(record.get('resource_profile'), dict) or not isinstance(record.get('basis'), str) or not record['basis'].strip():
                raise ValueError('backend contract requires resource profile and basis')
            stage['resource_profile'] = record['resource_profile']
            stage['profile_basis'] = record['basis']
            seen.add(key)
    for stage in result:
        identity = {key: stage[key] for key in ('air_sha256', 'entry', 'constants')}
        if 'resource_profile' in stage:
            identity['resource_profile'] = stage['resource_profile']
        stage['compile_key'] = hashlib.sha256(json.dumps(identity, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, required=True, help='collector output root with report.json and capture/')
    parser.add_argument('--matrix', type=Path, required=True)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--compiler', type=Path)
    parser.add_argument('--backend-contract', type=Path, help='capture-bound per-stage compiler resource promises')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    provenance = json.loads((args.capture/'report.json').read_text())
    if not provenance['capture_pass']:
        raise ValueError('capture did not pass its checks')
    for name, digest in provenance['artifacts'].items():
        if sha(args.capture/'capture'/name) != digest:
            raise ValueError(f'capture integrity: {name}')
    capture = json.loads((args.capture/'capture/capture.json').read_text())
    matrix = json.loads(args.matrix.read_text())
    if sha(args.corpus/'files.json') != matrix['corpus_files_sha256']:
        raise ValueError('matrix and corpus differ')
    stages, gaps = export_stages(capture, matrix)
    contract = json.loads(args.backend_contract.read_text()) if args.backend_contract else None
    stages = apply_backend_contract(stages, contract, sha(args.capture/'report.json'))
    kernel_stages, kernel_gaps = export_kernel_stages(capture, matrix)
    args.output.mkdir(parents=True, exist_ok=False)
    results = []
    for stage in stages+kernel_stages:
        air = args.corpus/stage['file']
        if sha(air) != stage['air_sha256']:
            raise ValueError(f'AIR integrity: {air}')
        if args.compiler:
            argv = [str(args.compiler.resolve()), str(air.resolve()), stage['entry'], json.dumps(stage['constants'], sort_keys=True)]
            if 'resource_profile' in stage:
                argv.append(json.dumps(stage['resource_profile'], sort_keys=True))
            try:
                run = subprocess.run(argv, capture_output=True, text=True, timeout=60,
                                     env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))
                result = dict(stage, exit=run.returncode, compiled=run.returncode == 0, stdout=run.stdout, stderr=run.stderr)
            except subprocess.TimeoutExpired:
                result = dict(stage, exit=124, compiled=False, stdout='', stderr='timeout')
            results.append(result)
    report = {'schema': 1, 'scope': 'captured pipeline specialization compilation; no resource/pixel replay',
              'capability_profile': capture['capability_profile'], 'capture_sha256': sha(args.capture/'report.json'),
              'backend_contract_sha256': sha(args.backend_contract) if args.backend_contract else None,
              'matrix_sha256': sha(args.matrix), 'compiler_sha256': sha(args.compiler) if args.compiler else None,
              'stages': stages, 'kernel_stages': kernel_stages, 'capture_gaps': gaps+kernel_gaps, 'results': results,
              'n3_acceptance': 'incomplete', 'compiled': sum(r['compiled'] for r in results)}
    (args.output/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'stages': len(stages), 'kernel_stages': len(kernel_stages), 'capture_gaps': len(gaps+kernel_gaps), 'compiled': report['compiled'],
                      'diagnostics': dict(Counter(r['stderr'].strip() for r in results if not r['compiled']))}))


if __name__ == '__main__':
    main()
