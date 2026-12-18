#!/usr/bin/env python3
"""Derive compile resource profiles for compute/tile kernels from captured dispatches.

Each profile carries the imageblock geometry and written-texture formats that Core
Animation actually used. Kernels whose dispatches disagree are refused, and kernels
that were never dispatched get no profile, so nothing is invented.
"""
import argparse
import hashlib
import json
from pathlib import Path
import runpy

_ca = runpy.run_path(str(Path(__file__).with_name('evaluate_ca.py')))
FORMATS = {80: 'bgra8unorm', 115: 'rgba16float'}
DEFAULT_TILE = 32  # tileWidth/Height 0 = device default; see kernel_graph.py


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def profiles(captures, matrix, base=()):
    found = {}
    for root in captures:
        capture = json.loads((root/'capture/capture.json').read_text())
        stages, gaps = _ca['export_kernel_stages'](capture, matrix)
        if gaps:
            raise ValueError(f'unresolved kernel stages in {root}: {gaps}')
        stages = {s['compute_pipeline']: s for s in stages}
        for dispatch in capture['compute_dispatches']:
            pipeline = capture['compute_pipelines'][dispatch['pipeline_id']]
            stage = stages[pipeline['id']]
            reflected = {(b['type'], b['index']): b for b in pipeline['bindings'] if b['used']}
            formats = {}
            for slot, texture in dispatch['bindings']['textures'].items():
                binding = reflected.get((2, int(slot)))
                if binding is not None and binding['access'] != 0:
                    if texture['format'] not in FORMATS:
                        raise ValueError(f"written texture format {texture['format']} in {stage['entry']}")
                    formats[slot] = FORMATS[texture['format']]
            if dispatch['kind'] == 'tile':
                if dispatch['tile_size'] not in ([0, 0], [DEFAULT_TILE, DEFAULT_TILE]):
                    raise ValueError('tile geometry')
                used = {int(s) for s in dispatch['bindings']['textures']}
                slot = next(i for i in range(16) if i not in used)
                block = {'width': DEFAULT_TILE, 'height': DEFAULT_TILE, 'implicit_slot': slot}
                formats[str(slot)] = 'rgba16float'
            elif dispatch['bindings'].get('imageblock'):
                width, height = dispatch['bindings']['imageblock']
                block = {'width': width, 'height': height}
            else:
                block = None
            profile = ({'imageblock': block} if block else {}) | ({'storage_formats': dict(sorted(formats.items()))} if formats else {})
            key = (stage['air_sha256'], stage['entry'])
            if key in found and found[key]['resource_profile'] != profile:
                raise ValueError(f"dispatches of {stage['entry']} disagree on resources")
            found[key] = {'air_sha256': stage['air_sha256'], 'entry': stage['entry'], 'resource_profile': profile,
                          'basis': f"captured {dispatch['kind']} dispatch in {root.name} scene {dispatch['scene']}"}
    records = [r for r in base if (r['air_sha256'], r['entry']) not in found]
    return {'schema': 1, 'profiles': records + [found[k] for k in sorted(found, key=lambda k: k[1])]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, action='append', required=True)
    parser.add_argument('--matrix', type=Path, required=True)
    parser.add_argument('--base', type=Path, help='existing profiles (for example coherent fetch) kept unless a capture supersedes them')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    base = json.loads(args.base.read_text())['profiles'] if args.base else []
    result = profiles(args.capture, json.loads(args.matrix.read_text()), base)
    result['sources'] = {str(p/'report.json'): sha(p/'report.json') for p in args.capture}
    args.output.write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps({'profiles': len(result['profiles'])}))


if __name__ == '__main__':
    main()
