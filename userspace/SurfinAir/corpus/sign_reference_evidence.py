#!/usr/bin/env python3
"""Bind strict-sign reference diagnostics to current outputs without waiving failures."""
import argparse
import hashlib
import json
from pathlib import Path
import struct


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def explain(corpus, profiles, cpu, intel):
    provenance = json.loads((profiles / 'provenance.json').read_text())
    for name, digest in provenance['files'].items():
        if Path(name).is_absolute() or '..' in Path(name).parts or sha(profiles / name) != digest:
            raise ValueError('native profile integrity')
    expected = (0x80000000, 0, 0xbf800000, 0x3f800000, 0xbf800000, 0x3f800000, 0, 0)
    inputs = (0x80000000, 0, 0xff800000, 0x7f800000, 0xc0500000, 0x40500000, 0x7fc00000, 0xffc00000)
    controls = []
    for profile in ('legacy-o0', 'legacy-o2', 'safe-o2'):
        ir = (profiles / (profile + '.ll')).read_text()
        if not all(token in ir for token in ('air.sign.f32', 'air.sign.f16', 'air.compile.fast_math_disable')):
            raise ValueError('strict native profile missing')
        for precision in ('float', 'half'):
            name = profile + '-' + precision
            values = struct.unpack('<24I', (profiles / 'outputs' / (name + '.bin')).read_bytes())
            if values[::3] != inputs or values[1::3][:6] != inputs[:6] or values[2::3] != (0,) + expected[1:]:
                raise ValueError('native reference diagnostic changed')
            controls.append(name)
    cases = {c['id']: c for c in json.loads((corpus / 'cases.json').read_text())['cases']}
    files = json.loads((corpus / 'files.json').read_text())
    if sha(corpus / 'cases.json') != files['cases.json']:
        raise ValueError('corpus case manifest integrity')
    reports = {backend: json.loads((root / 'results.json').read_text()) for backend, root in [('cpu', cpu), ('intel', intel)]}
    if any(report['corpus_files_sha256'] != sha(corpus / 'files.json') for report in reports.values()):
        raise ValueError('backend corpus differs')
    findings = []
    for name in ('float-strict-sign', 'half-strict-sign'):
        case = cases[name]
        input_name = next(b['input'] for b in case['buffers'] if b['slot'] == 0)
        if (corpus / input_name).read_bytes() != struct.pack('<8I', *inputs):
            raise ValueError('current corpus sign inputs changed')
        for artifact in (input_name, case['expected'], 'outputs/' + name + '.bin'):
            if sha(corpus / artifact) != files[artifact]:
                raise ValueError('current sign artifact integrity')
        oracle = (corpus / case['expected']).read_bytes()
        native = (corpus / 'outputs' / (name + '.bin')).read_bytes()
        if oracle != struct.pack('<8I', *expected) or native != struct.pack('<8I', *((0,) + expected[1:])):
            raise ValueError('current corpus sign behavior changed')
        for backend, root in [('cpu', cpu), ('intel', intel)]:
            rows = [r for r in reports[backend]['cases'] if r['id'] == name and r.get('route', 'direct-nir') == 'direct-nir']
            if len(rows) != 1:
                raise ValueError('missing/duplicate current backend case')
            row = rows[0]
            path = root / (('direct-nir-' if backend == 'intel' else '') + name + '.bin')
            if path.read_bytes() != oracle or row['actual_sha256'] != sha(path) or row['pass'] or row['matches_native'] or not row['matches_oracle']:
                raise ValueError('current backend sign verdict changed')
            if row['expected_sha256'] != hashlib.sha256(oracle).hexdigest() or row['native_sha256'] != hashlib.sha256(native).hexdigest():
                raise ValueError('current backend reference hashes differ')
        findings.append({'case': name, 'classification': 'native sign intrinsic disagrees with documented signed-zero result',
                         'differing_input_index': 0, 'input_bits': '80000000', 'expected_bits': '80000000',
                         'native_bits': '00000000', 'oracle_sha256': hashlib.sha256(oracle).hexdigest(),
                         'native_sha256': hashlib.sha256(native).hexdigest(), 'failure_waived': False})
    return {'schema': 1, 'scope': 'diagnostic attribution only; original comparison failures remain',
            'corpus_files_sha256': sha(corpus / 'files.json'), 'controls': controls, 'findings': findings,
            'source_reports': {'cpu': sha(cpu / 'results.json'), 'intel': sha(intel / 'results.json')},
            'native_profile_provenance_sha256': sha(profiles / 'provenance.json'), 'generator_sha256': sha(Path(__file__)),
            'specification': {'url': 'https://developer.apple.com/metal/Metal-Shading-Language-Specification.pdf',
                              'edition': '2026-06-04', 'section': 'Common Functions: sign; compiler safe math settings'}}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('corpus', 'profiles', 'cpu', 'intel', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    result = explain(args.corpus, args.profiles, args.cpu, args.intel)
    with args.output.open('x') as stream:
        json.dump(result, stream, indent=2)
