#!/usr/bin/env python3
"""Locate the captured shadow mismatch before blending and attachment conversion."""
import argparse
import hashlib
import json
from pathlib import Path
import struct


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def analyze(root, output):
    prefix = root / 'shadow-prefix-isolation'
    half = root / 'shadow-half-source'
    native_runs = json.loads((prefix / 'runs.json').read_text())['runs']
    for run in native_runs:
        path = prefix / Path(run['argv'][3]).name
        if run['exit'] or sha(path) != run['sha256']:
            raise ValueError('native prefix execution/hash')
    half_runs = json.loads((half / 'provenance.json').read_text())['runs']
    for run in half_runs:
        path = half / Path(run['argv'][3]).name
        if run['exit'] or sha(path) != run['sha256']:
            raise ValueError('native half execution/hash')
    indices = [y * 256 + x for y in range(126) for x in range(206)]
    native = (half / 'native-0.rgba16').read_bytes()
    alternate = (half / 'native-1.rgba16').read_bytes()
    if len(native) != 256 * 128 * 8 or any(native[i*8:i*8+8] != alternate[i*8:i*8+8] for i in indices):
        raise ValueError('native half extent/defined-pixel initial-pattern agreement')
    native_values = list(struct.iter_unpack('<4e', native))
    report = {'diagnostic_only': True, 'defined_region': [0, 0, 206, 126], 'prefixes': {}, 'source': {}, 'hashes': {}}
    values = {'native': native_values}
    for backend, directory in [('cpu', 'cpu'), ('intel', 'intel-half-fetch')]:
        path = half / directory / 'ca-rounded-shadow-4.rgba16'
        runs = json.loads((half / directory / 'runs.json').read_text())['runs']
        if len(runs) != 1 or runs[0]['exit'] or runs[0]['output_sha256'] != sha(path):
            raise ValueError('portable half execution/hash')
        if len(path.read_bytes()) != 256 * 128 * 16:
            raise ValueError('primary plus auxiliary half output extent')
        spec = half / directory / 'ca-rounded-shadow-4.json'
        if sha(spec) != runs[0]['spec_sha256'] or sha(half / directory / 'initial.rgba16') != runs[0]['input_sha256']:
            raise ValueError('portable half input/spec hash')
        values[backend] = list(struct.iter_unpack('<4e', path.read_bytes()[:len(native)]))
        report['hashes'][backend + '_half'] = sha(path)
    for draw, width, height in [(4, 206, 126), (5, 218, 128)]:
        selected = [y * 256 + x for y in range(height) for x in range(width)]
        expected = (prefix / f'prefix-{draw}-initial-0.bgra').read_bytes()
        alternate = (prefix / f'prefix-{draw}-initial-1.bgra').read_bytes()
        if any(expected[i*4:i*4+4] != alternate[i*4:i*4+4] for i in selected):
            raise ValueError('prefix defined-pixel initial-pattern disagreement')
        report['prefixes'][str(draw)] = {}
        for backend in ('cpu', 'intel'):
            path = root / f'scenes-after-resource-{backend}/shadow/encoder-4' / f'ca-rounded-shadow-{draw}.bgra'
            data = path.read_bytes()[:len(expected)]
            counts = [sum(data[i*4+c] != expected[i*4+c] for i in selected) for c in range(4)]
            report['prefixes'][str(draw)][backend] = {'channel_differences_bgra': counts}
            report['hashes'][f'{backend}_prefix_{draw}'] = sha(path)
    for backend, colors in values.items():
        old = prefix / 'prefix-4-initial-0.bgra' if backend == 'native' else root / f'scenes-after-resource-{backend}/shadow/encoder-4/ca-rounded-shadow-4.bgra'
        expected = old.read_bytes()
        quantized = bytes(max(0, min(255, round(v * 255))) for color in colors for v in (color[2], color[1], color[0], color[3]))
        report['source'][backend] = {'half_channel_differences_rgba': [sum(colors[i][c] != native_values[i][c] for i in indices) for c in range(4)],
                                    'own_unorm_different_bytes': sum(quantized[i*4+c] != expected[i*4+c] for i in indices for c in range(4))}
    report['portable_half_different_pixels'] = sum(values['cpu'][i] != values['intel'][i] for i in indices)
    output.write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evaluation', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    analyze(args.evaluation, args.output)
