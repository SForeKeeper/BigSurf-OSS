#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate and evaluate desktop specialization targets without hiding refusals.

Shadow-selector policy adapted from air2ir3 tools/sweep.py at
55865cc84c1523d48fa469fff693c2164bf9c1b9; license in ../frontend/LICENSE.
The generator is maintained here; no reference-repository code is imported.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time

DESKTOP = {'SkyLight', 'CoreDisplay', 'QuartzCore'}
RADII = [0, 12, 23, 24, 34, 46, 51, 56, 68, 102, 112]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def shadow_selectors(names):
    thresholds = sorted(int(n.rsplit('_', 1)[1]) for n in names if n.startswith('is_radius_ge_'))
    radii = sorted(set(RADII) | {1} | set(thresholds))
    rims = [None, 'is_rim_state_hard_square', 'is_rim_state_hard_round', 'is_rim_state_soft']
    rim_radii = [f'is_rim_radius_eq_{i}' for i in range(5)] + ['is_rim_radius_uncommon']
    inner_radii = [f'is_inner_rim_radius_{i}' for i in range(5) if f'is_inner_rim_radius_{i}' in names]
    for radius in radii:
        for horizontal in (0, 1):
            for rim in rims:
                for rim_radius in rim_radii if rim else [None]:
                    for inner in (0, 1) if 'is_rim_state_inner' in names else (0,):
                        for inner_radius in inner_radii if inner and inner_radii else [None]:
                            values = {name: 0 for name in names}
                            selected = {'is_horizontal': horizontal}
                            selected.update({f'is_radius_eq_{n}': int(radius == n) for n in RADII})
                            selected.update({f'is_radius_ge_{n}': int(radius >= n) for n in thresholds})
                            if rim:
                                selected[rim] = selected[rim_radius] = 1
                            if inner:
                                selected['is_rim_state_inner'] = 1
                            if inner_radius:
                                selected[inner_radius] = 1
                            values.update({name: value for name, value in selected.items() if name in names})
                            yield values


def generate(matrix, profiles=None):
    profiles = profiles or {}
    jobs, seen, gaps = [], {}, []

    def add(function, group, values):
        constants = {str(c['index']): values[c['name']] for c in function['function_constants'] if c['name'] in values}
        data = {'file': function['file'], 'air_sha256': function['sha256'], 'entry': function['name'], 'constants': constants}
        profile = profiles.get((function['sha256'], function['name']))
        if profile is not None:
            data['resource_profile'] = profile['resource_profile']
        key = hashlib.sha256(json.dumps(data, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
        if key in seen:
            if group not in seen[key]['groups']:
                seen[key]['groups'].append(group)
            return
        item = dict(data, key=key, library=function['library'], groups=[group])
        if profile is not None:
            item['profile_basis'] = profile['basis']
        jobs.append(item); seen[key] = item

    for function in matrix['functions']:
        if function['library'] not in DESKTOP:
            continue
        constants = function['function_constants']
        add(function, 'base', {})
        if not constants:
            continue
        names = [c['name'] for c in constants]
        if function['library'] == 'SkyLight' and all(c['type'] == 'bool' for c in constants) and len(constants) <= 14:
            for mask in range(1 << len(constants)):
                add(function, 'skylight-boolean-stress', {name: (mask >> i) & 1 for i, name in enumerate(names)})
        elif function['library'] == 'SkyLight' and function['name'] in (
                'ShadowHorizontalBlurFragment', 'ShadowVerticalBlurFragment', 'ShadowVerticalBlurRGBAFragment'):
            for values in shadow_selectors(names):
                add(function, 'shadow-structured', values)
        elif function['library'] == 'CoreDisplay' and function['name'] == 'GPUPass':
            if set(names) != {'availableFeatures', 'optionalFeatures'}:
                raise ValueError('GPUPass metadata differs from the pinned generator contract')
            for available in range(32):
                for optional in range(32):
                    add(function, 'gpupass-masks', {'availableFeatures': available, 'optionalFeatures': optional})
        else:
            gaps.append({'function': function['identity'], 'reason': 'actual pipeline constants required; no invented defaults'})
    return jobs, gaps


def classify(code, stderr):
    if code == 0: return 'compiled'
    if code == 124: return 'timeout'
    if code != 2: return 'crash-or-unexpected-exit'
    for token, category in [('constexpr sampler', 'constexpr-sampler'), ('imageblock', 'imageblock'),
                            ('unset function constant', 'unset-constant'), ('framebuffer fetch', 'framebuffer-fetch'),
                            ('unsupported scalar type', 'scalar-type')]:
        if token in stderr: return category
    return 'other-diagnostic'



def load_profiles(path, matrix):
    if path is None:
        return {}
    data = json.loads(path.read_text())
    if not isinstance(data, dict) or data.get('schema') != 1 or not isinstance(data.get('profiles'), list):
        raise ValueError('resource profile file requires schema1 and profiles list')
    known = {(f['sha256'], f['name']) for f in matrix['functions'] if f['library'] in DESKTOP}
    profiles = {}
    for record in data['profiles']:
        if not isinstance(record, dict):
            raise ValueError('resource profile record must be an object')
        key = (record.get('air_sha256'), record.get('entry'))
        if key not in known or key in profiles:
            raise ValueError('unknown or duplicate AIR/entry resource profile')
        if not isinstance(record.get('resource_profile'), dict) or not isinstance(record.get('basis'), str) or not record['basis'].strip():
            raise ValueError('resource profile requires object and explicit basis')
        profiles[key] = record
    return profiles


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--matrix', type=Path, required=True)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--compiler', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--resource-profiles', type=Path, help='explicit AIR-hash/entry profiles; no inferred defaults')
    args = parser.parse_args()
    matrix = json.loads(args.matrix.read_text())
    if sha(args.corpus/'files.json') != matrix['corpus_files_sha256']:
        raise ValueError('matrix and corpus differ')
    profiles = load_profiles(args.resource_profiles, matrix)
    jobs, gaps = generate(matrix, profiles)
    for file, digest in {(j['file'], j['air_sha256']) for j in jobs}:
        if sha(args.corpus/file) != digest:
            raise ValueError(f'AIR integrity: {file}')
    args.output.mkdir(parents=True, exist_ok=False)
    groups = Counter(group for job in jobs for group in job['groups'])
    manifest = {'schema': 1, 'matrix_sha256': sha(args.matrix), 'groups': dict(groups), 'targets': jobs,
                'resource_profiles_sha256': sha(args.resource_profiles) if args.resource_profiles else None,
                'missing_specializations': gaps,
                'missing_input_groups': ['captured QuartzCore pipeline constants', 'runtime MSL templates',
                                         'captured formats/blends/resource inputs'],
                'scope': 'compiler stress and structured selectors; runtime legality/replay is not established'}
    (args.output/'targets.json').write_text(json.dumps(manifest, indent=2)+'\n')
    print(json.dumps({'targets': len(jobs), 'groups': dict(groups), 'missing_specializations': len(gaps)}), flush=True)
    if not args.compiler:
        return

    def run(job):
        argv = [str(args.compiler.resolve()), str((args.corpus/job['file']).resolve()), job['entry'],
                json.dumps(job['constants'], sort_keys=True, separators=(',', ':'))]
        if 'resource_profile' in job:
            argv.append(json.dumps(job['resource_profile'], sort_keys=True, separators=(',', ':')))
        started = time.monotonic()
        try:
            result = subprocess.run(argv, capture_output=True, text=True, timeout=60,
                                    env=dict(os.environ, AIR2IR3_NIR_VALIDATE='1'))
            code, stdout, stderr = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired:
            code, stdout, stderr = 124, '', 'compile timeout'
        return {'key': job['key'], 'groups': job['groups'], 'exit': code,
                'classification': classify(code, stderr), 'stdout': stdout, 'stderr': stderr,
                'elapsed_seconds': time.monotonic()-started}

    counts, group_counts, completed = Counter(), {group: Counter() for group in groups}, 0
    with (args.output/'results.jsonl').open('w') as stream, ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for result in pool.map(run, jobs):
            stream.write(json.dumps(result)+'\n')
            counts[result['classification']] += 1
            for group in result['groups']:
                group_counts[group][result['classification']] += 1
            completed += 1
            if completed % 1000 == 0:
                stream.flush()
                print(json.dumps({'completed': completed, 'of': len(jobs), 'counts': dict(counts)}), flush=True)
    report = {'schema': 1, 'evaluation_complete': completed == len(jobs), 'n3_acceptance': 'incomplete',
              'compiler_sha256': sha(args.compiler), 'targets_sha256': sha(args.output/'targets.json'),
              'results_sha256': sha(args.output/'results.jsonl'), 'counts': dict(counts),
              'groups': {g: dict(c) for g, c in group_counts.items()}, 'total': completed}
    (args.output/'summary.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps(report))


if __name__ == '__main__':
    main()
