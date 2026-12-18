#!/usr/bin/env python3
"""Record observed desktop pipeline contracts and detect new contracts explicitly."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path

_spec = importlib.util.spec_from_file_location('registry_evaluate_ca', Path(__file__).with_name('evaluate_ca.py'))
_ca = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_ca)

FIELDS = {'alpha_to_coverage', 'attachments', 'attributes', 'binding_reflection_observed',
          'bindings', 'created', 'depth_format', 'fragment', 'id', 'label', 'layouts',
          'samples', 'scene', 'stencil_format', 'vertex'}
KERNEL_FIELDS = {'binding_reflection_observed', 'bindings', 'created', 'details', 'function', 'id', 'kind', 'label', 'scene'}
KERNEL_DETAILS = {'compute': {'max_total_threads_per_threadgroup', 'stage_input_descriptor',
                              'threadgroup_size_is_multiple_of_execution_width'},
                  'tile': {'attachments', 'max_total_threads_per_threadgroup', 'samples', 'threadgroup_size_matches_tile_size'}}
# Collector schema 8 is the first to record compute and tile pipelines and dispatches.
KERNEL_CAPTURE_SCHEMA = 8


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def key(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':'), allow_nan=False).encode()).hexdigest()


def checked_file(root, name, digest):
    path = root / name
    if Path(name).is_absolute() or '..' in Path(name).parts or not path.is_file() or sha(path) != digest:
        raise ValueError('artifact integrity: '+name)
    return path


def canonical_pipeline(pipeline, stages):
    if set(pipeline) != FIELDS:
        raise ValueError('pipeline descriptor fields changed: '+str(sorted(set(pipeline) ^ FIELDS)))
    if not pipeline['created'] or not pipeline['binding_reflection_observed']:
        raise ValueError('pipeline creation or binding reflection missing')
    if set(stages) != {'vertex', 'fragment'}:
        raise ValueError('resolved vertex/fragment stages required')
    result = {name: pipeline[name] for name in ['alpha_to_coverage', 'depth_format', 'stencil_format', 'samples']}
    for name in ['attachments', 'attributes', 'layouts']:
        rows = pipeline[name]
        if len({r['index'] for r in rows}) != len(rows):
            raise ValueError('duplicate descriptor index: '+name)
        result[name] = sorted(rows, key=lambda r: r['index'])
    result['bindings'] = [sorted(rows, key=lambda r: (r['type'], r['index'], r['name'])) for rows in pipeline['bindings']]
    result['stages'] = {}
    for name, stage in stages.items():
        # Preserve unset constants, including defaults/unused values, explicitly.
        result['stages'][name] = {field: stage[field] for field in ['entry', 'air_sha256', 'constants', 'unset_indices']}
    return result


def canonical_kernel(pipeline, stage):
    """Compute/tile contracts carry a kind, so render contract keys are unchanged."""
    if set(pipeline) != KERNEL_FIELDS or pipeline['kind'] not in KERNEL_DETAILS:
        raise ValueError('kernel pipeline descriptor fields changed: '+str(sorted(set(pipeline) ^ KERNEL_FIELDS)))
    if not pipeline['created'] or not pipeline['binding_reflection_observed']:
        raise ValueError('pipeline creation or binding reflection missing')
    details = pipeline['details']
    if set(details) != KERNEL_DETAILS[pipeline['kind']]:
        raise ValueError('kernel pipeline details changed: '+pipeline['kind'])
    details = dict(details)
    if 'attachments' in details:
        if len({a['index'] for a in details['attachments']}) != len(details['attachments']):
            raise ValueError('duplicate descriptor index: attachments')
        details['attachments'] = sorted(details['attachments'], key=lambda a: a['index'])
    return {'kind': pipeline['kind'], 'details': details,
            'bindings': sorted(pipeline['bindings'], key=lambda b: (b['type'], b['index'], b['name'])),
            'stages': {'kernel': {field: stage[field] for field in ['entry', 'air_sha256', 'constants', 'unset_indices']}}}


def collect_kernels(capture, matrix, corpus, report_hash, profile_key, pipelines, gaps):
    """Register compute/tile contracts; dispatches are their required observations."""
    if capture.get('schema', 0) < KERNEL_CAPTURE_SCHEMA:
        gaps.append({'capture_report_sha256': report_hash, 'reason': 'capture predates compute/tile pipeline capture'})
        return
    for call in capture['uncaptured_pipeline_calls']:
        gaps.append({'capture_report_sha256': report_hash, 'reason': 'uncaptured pipeline entry point: '+call['selector'],
                     'scene': call['scene']})
    stages, errors = _ca.export_kernel_stages(capture, matrix)
    gaps.extend(dict(error, capture_report_sha256=report_hash) for error in errors)
    resolved = {}
    for stage in stages:
        checked_file(corpus, stage['file'], stage['air_sha256'])
        resolved[stage['compute_pipeline']] = stage
    ids = [p['id'] for p in capture['compute_pipelines']]
    if len(set(ids)) != len(ids):
        raise ValueError('duplicate compute pipeline id')
    for dispatch in capture['compute_dispatches']:
        if dispatch['pipeline_id'] not in ids:
            gaps.append({'capture_report_sha256': report_hash, 'dispatch': dispatch['id'], 'scene': dispatch['scene'],
                         'reason': 'dispatch references unrecorded pipeline'})
    for pipeline in capture['compute_pipelines']:
        try:
            if pipeline.get('id') not in resolved:
                raise ValueError('resolved kernel stage required')
            contract = canonical_kernel(pipeline, resolved[pipeline['id']])
        except ValueError as error:
            gaps.append({'capture_report_sha256': report_hash, 'compute_pipeline': pipeline.get('id'), 'reason': str(error)})
            continue
        entry = pipelines.setdefault(key(contract), {'contract': contract, 'observations': []})
        entry['observations'].append({'capture_report_sha256': report_hash, 'pipeline_id': pipeline['id'],
                                      'profile_key': profile_key, 'creation_scene': pipeline['scene'], 'draws': [],
                                      'dispatches': [{'id': d['id'], 'scene': d['scene']} for d in capture['compute_dispatches']
                                                     if d['pipeline_id'] == pipeline['id']]})


def collect(captures, matrix_path, corpus):
    if not captures:
        raise ValueError("at least one capture required")
    matrix = json.loads(matrix_path.read_text())
    if sha(corpus/'files.json') != matrix['corpus_files_sha256']:
        raise ValueError('matrix and corpus differ')
    pipelines, profiles, provenance, gaps = {}, {}, [], []
    for root in captures:
        report = json.loads((root/'report.json').read_text())
        if not report['capture_pass'] or 'capture.json' not in report['artifacts']:
            raise ValueError('capture report failed or omitted capture.json')
        for name, digest in report['artifacts'].items():
            checked_file(root/'capture', name, digest)
        capture = json.loads((root/'capture/capture.json').read_text())
        profile = {field: capture[field] for field in ['os', 'device', 'capability_profile']}
        profile_key = key(profile); profiles[profile_key] = profile
        report_hash = sha(root/'report.json')
        provenance.append({'report_sha256': report_hash, 'capture_sha256': sha(root/'capture/capture.json')})
        stages, errors = _ca.export_stages(capture, matrix)
        gaps.extend(dict(error, capture_report_sha256=report_hash) for error in errors)
        resolved = {}
        for stage in stages:
            checked_file(corpus, stage['file'], stage['air_sha256'])
            resolved[(stage['pipeline'], stage['stage'])] = stage
        if not capture['pipelines']:
            gaps.append({'capture_report_sha256': report_hash, 'reason': 'no observed pipelines'})
        ids = [p['id'] for p in capture['pipelines']]
        if len(set(ids)) != len(ids):
            raise ValueError('duplicate pipeline id')
        for draw in capture['draws']:
            if draw['pipeline_id'] not in ids:
                raise ValueError('draw references missing pipeline')
        for index, pipeline in enumerate(capture['pipelines']):
            try:
                contract = canonical_pipeline(pipeline, {name: resolved[(index, name)] for name in ('vertex', 'fragment') if (index, name) in resolved})
            except ValueError as error:
                gaps.append({'capture_report_sha256': report_hash, 'pipeline': index, 'reason': str(error)})
                continue
            identity = key(contract)
            entry = pipelines.setdefault(identity, {'contract': contract, 'observations': []})
            entry['observations'].append({'capture_report_sha256': report_hash, 'pipeline_id': pipeline['id'],
                                          'profile_key': profile_key, 'creation_scene': pipeline['scene'],
                                          'draws': [{'id': d['id'], 'scene': d.get('scene')} for d in capture['draws'] if d['pipeline_id'] == pipeline['id']]})
        collect_kernels(capture, matrix, corpus, report_hash, profile_key, pipelines, gaps)
    return {'schema': 1, 'scope': 'observed pipeline contracts; acceptance workload and feature gates remain separate',
            'generator_sha256': sha(Path(__file__)), 'resolver_sha256': sha(Path(_ca.__file__)),
            'matrix_sha256': sha(matrix_path), 'corpus_files_sha256': sha(corpus/'files.json'),
            'profiles': profiles, 'captures': provenance, 'pipelines': pipelines, 'gaps': gaps,
            'n3_acceptance': 'incomplete'}


def compare(baseline, observed):
    for registry in (baseline, observed):
        if registry['schema'] != 1:
            raise ValueError('registry schema')
        for identity, entry in registry['pipelines'].items():
            if identity != key(entry['contract']):
                raise ValueError('pipeline key integrity')
        for identity, profile in registry['profiles'].items():
            if identity != key(profile):
                raise ValueError('profile key integrity')
    new = sorted(set(observed['pipelines'])-set(baseline['pipelines']))
    profiles = sorted(set(observed['profiles'])-set(baseline['profiles']))
    return {'schema': 1, 'new_pipeline_keys': new, 'new_profile_keys': profiles,
            'observed_pipeline_count': len(observed['pipelines']),
            'known_pipeline_count': len(baseline['pipelines']), 'capture_gaps': observed['gaps'],
            'baseline_gaps': baseline['gaps'],
            'registry_match': not (new or profiles or observed['gaps'] or baseline['gaps']),
            'n3_acceptance': 'incomplete'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, action='append', required=True)
    parser.add_argument('--matrix', type=Path, required=True)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    observed = collect(args.capture, args.matrix, args.corpus)
    args.output.mkdir(parents=True, exist_ok=False)
    (args.output/'registry.json').write_text(json.dumps(observed, indent=2, sort_keys=True)+'\n')
    if args.baseline:
        result = compare(json.loads(args.baseline.read_text()), observed)
        result['baseline_sha256'] = sha(args.baseline)
        result['observed_sha256'] = sha(args.output/'registry.json')
        (args.output/'comparison.json').write_text(json.dumps(result, indent=2, sort_keys=True)+'\n')
        print(json.dumps({k: v for k, v in result.items() if k not in ['capture_gaps', 'baseline_gaps']}))
        return 0 if result['registry_match'] else 1
    print(json.dumps({'pipelines': len(observed['pipelines']), 'profiles': len(observed['profiles']), 'gaps': len(observed['gaps'])}))
    return 0 if not observed['gaps'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
