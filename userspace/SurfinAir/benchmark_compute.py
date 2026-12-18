#!/usr/bin/env python3
"""Measure a matched fill workload with correctness and cache-feedback evidence."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('corpus', 'build', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--samples', type=int, default=5)
    args = parser.parse_args()
    if args.samples < 2:
        parser.error('at least two samples required')
    runner = Path(__file__).with_name('run_intel.py').resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    rows = []
    environment = dict(os.environ, BIGSURF_COMPUTE_TIMING='1', MESA_SHADER_CACHE_DISABLE='true')
    metrics = ('frontend_prepare_ns', 'first_pipeline_ns', 'repeat_pipeline_ns', 'gpu_interval_ns')
    for sample in range(args.samples):
        destination = out / f'sample-{sample}'
        argv = [sys.executable, '-I', str(runner), '--corpus', str(args.corpus.resolve()),
                '--build', str(args.build.resolve()), '--output', str(destination), '--case', 'bigsurf-fill']
        with (out / f'sample-{sample}.log').open('w') as log:
            result = subprocess.run(argv, env=environment, stdout=log, stderr=subprocess.STDOUT)
        if result.returncode:
            raise RuntimeError(f'sample {sample} failed correctness/execution; stopping further submissions')
        report = json.loads((destination / 'results.json').read_text())
        if not report['pass'] or len(report['cases']) != 3:
            raise ValueError('matched three-route correctness report required')
        for case in report['cases']:
            path = destination / (case['route'] + '-bigsurf-fill.stdout')
            timings = [json.loads(line.removeprefix('timing=')) for line in path.read_text().splitlines()
                       if line.startswith('timing=')]
            if len(timings) != 1 or any(timings[0][name] <= 0 for name in metrics):
                raise ValueError('exactly one positive timing record required')
            rows.append({'sample': sample, 'route': case['route'], 'timing': timings[0],
                         'correctness_report_sha256': sha(destination / 'results.json'),
                         'stdout_sha256': sha(path), 'actual_sha256': case['actual_sha256']})
    summary = {}
    for route in ('system-spirv', 'local-spirv', 'direct-nir'):
        selected = [row['timing'] for row in rows if row['route'] == route]
        if len(selected) != args.samples:
            raise ValueError('route denominator mismatch')
        summary[route] = {name: statistics.median(row[name] for row in selected) for name in metrics}
        summary[route]['repeat_application_cache_hits'] = sum(bool(row['repeat_feedback_flags'] & 2) for row in selected)
    report = {'schema': 1, 'scope': 'matched fill compute; no desktop performance acceptance',
              'samples_per_route': args.samples, 'environment': {'BIGSURF_COMPUTE_TIMING': '1', 'MESA_SHADER_CACHE_DISABLE': 'true'},
              'first_pipeline': 'new process and empty application cache; Mesa disk shader cache disabled',
              'repeat_pipeline': 'same process and application cache; cache hit determined by feedback flags',
              'gpu_interval': 'top/bottom timestamps around dispatches; no upload/readback; includes scheduling overhead',
              'frontend_prepare': 'AIR read/translation/ABI preparation or SPIR-V read/module creation',
              'runner_sha256': sha(Path(__file__)), 'execution_runner_sha256': sha(runner),
              'build_sha256': sha(args.build / 'build.json'), 'rows': rows, 'median_ns': summary}
    (out / 'results.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
