#!/usr/bin/env python3
"""Replay captured solid-scene Metal draws and compare two initial attachment patterns."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import runpy


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def inputs(capture, corpus, scene='solid'):
    report = json.loads((capture/'report.json').read_text())
    if not report['capture_pass']:
        raise ValueError('capture did not pass')
    for name, digest in report['artifacts'].items():
        if Path(name).name != name or sha(capture/'capture'/name) != digest:
            raise ValueError(f'capture integrity: {name}')
    state = json.loads((capture/'capture/capture.json').read_text())
    draws = [d for d in state['draws'] if d['scene'] == scene]
    if (len(draws) != 2 if scene=='solid' else not draws) or any(d['pipeline_id'] is None for d in draws):
        raise ValueError('scene draw inputs missing')
    entries = {state['pipelines'][d['pipeline_id']][stage]['source_name'] for d in draws for stage in ('vertex', 'fragment')}
    candidates = []
    for library in json.loads((corpus/'inventory.json').read_text()):
        for section in library['slices']:
            if entries <= {f['name'] for f in section['functions']}:
                candidates.append(section['file'])
    if len(candidates) != 1:
        raise ValueError('captured source function library missing or ambiguous')
    name = candidates[0]
    if sha(corpus/name) != json.loads((corpus/'files.json').read_text())[name]:
        raise ValueError('replay library integrity')
    return corpus/name


def compare_passes(capture, state, draws, target):
    results=[];seen=set()
    for draw in draws:
        encoder=draw['encoder_id']
        if encoder in seen:continue
        seen.add(encoder)
        attachment=next(a for a in draw['attachments'] if a['index']==0)
        identity=attachment['texture']['resource_id']
        snapshot=next(r for r in state['texture_snapshots'] if r['encoder']==encoder and r['resource_id']==identity)
        part=next(p for p in snapshot['levels'] if p['slice']==attachment['slice'] and p['level']==attachment['level'])
        expected=(capture/'capture'/part['file']).read_bytes();path=Path(str(target)+f'.encoder-{encoder}.bgra')
        actual=path.read_bytes() if path.exists() else b''
        width,height=draw['render_target_size'];width=width or part['width'];height=height or part['height']
        if not (0<width<=part['width'] and 0<height<=part['height']):raise ValueError('render pass extent')
        mismatches=None;outside=None
        if len(actual)==len(expected):
            mismatches=0;outside=0
            for i,(a,b) in enumerate(zip(actual,expected)):
                if a!=b:
                    if i//part['row_bytes']<height and i%part['row_bytes']<width*4:mismatches+=1
                    else:outside+=1
        results.append({'encoder':encoder,'resource':identity,'render_area':[width,height],
                        'allocation':[part['width'],part['height']], 'expected_sha256':sha(capture/'capture'/part['file']),
                        'actual_sha256':sha(path) if path.exists() else None,
                        'different_defined_bytes':mismatches,'different_outside_render_area':outside,
                        'pass':mismatches==0})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--scene', default='solid')
    parser.add_argument('--capture', type=Path, required=True)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--reuse-build', type=Path, help='prior replay directory with matching source and executable hashes')
    args = parser.parse_args()
    capture, corpus, out = args.capture.resolve(), args.corpus.resolve(), args.output.resolve()
    library = inputs(capture, corpus, args.scene)
    state=json.loads((capture/'capture/capture.json').read_text())
    draws=[d for d in state['draws'] if d['scene']==args.scene]
    if args.scene!='solid':
        validator=runpy.run_path(str(Path(__file__).with_name('capture_ca.py')))
        validator['validate_resources'](state)
        validator['validate_snapshots'](state,capture/'capture')
        if any('render_target_size' not in d for d in draws):raise ValueError('render pass dimensions missing')
    out.mkdir(parents=True, exist_ok=False)
    source = Path(__file__).with_suffix('.m').resolve()
    executable = out/'replay-ca'
    build = ['/usr/bin/clang', '-fno-objc-arc', '-framework', 'Foundation', '-framework', 'Metal', str(source), '-o', str(executable)]
    reused_build_report = None
    if args.reuse_build:
        previous = args.reuse_build.resolve()
        prior = json.loads((previous/'results.json').read_text())
        executable = previous/'replay-ca'
        if (prior['source_sha256'] != sha(source) or
            prior['passes_source_sha256'] != sha(source.with_name('replay_passes.h')) or
            prior['executable_sha256'] != sha(executable)):
            raise ValueError('replay build source or executable integrity mismatch')
        reused_build_report = sha(previous/'results.json')
        build = prior['build_argv']
    else:
        with (out/'build.log').open('wb') as log:
            subprocess.run(build, stdout=log, stderr=subprocess.STDOUT, timeout=120, check=True)
    expected = (capture/'capture'/(args.scene+'.bgra')).read_bytes()
    results = []
    for initial in (0, 1):
        target = out/f'initial-{initial}.bgra'
        argv = [str(executable), str(capture/'capture'), str(library), str(target), str(initial)]
        if args.scene!='solid': argv.append(args.scene)
        with (out/f'initial-{initial}.log').open('wb') as log:
            run = subprocess.run(argv, stdout=log, stderr=subprocess.STDOUT, timeout=120)
        actual = target.read_bytes() if target.exists() else None
        passes=compare_passes(capture,state,draws,target) if args.scene!='solid' and run.returncode==0 else []
        results.append({'initial': initial, 'argv': argv, 'exit': run.returncode,
                        'pass': run.returncode == 0 and actual == expected and all(p['pass'] for p in passes), 'passes':passes,
                        'actual_sha256': sha(target) if target.exists() else None,
                        'different_bytes': sum(a != b for a, b in zip(actual, expected)) if actual is not None and len(actual) == len(expected) else None})
        if run.returncode:
            break
    report = {'schema': 1, 'scope': 'native Metal replay of captured scene draws',
              'pass': len(results) == 2 and all(r['pass'] for r in results),
              'n3_acceptance': 'incomplete', 'scene': args.scene, 'draws': len(draws),
              'runner_sha256': sha(Path(__file__)), 'reused_build_report_sha256': reused_build_report, 'build_argv': build, 'source_sha256': sha(source), 'passes_source_sha256': sha(source.with_name('replay_passes.h')), 'executable_sha256': sha(executable),
              'capture_report_sha256': sha(capture/'report.json'), 'library_sha256': sha(library),
              'expected_sha256': hashlib.sha256(expected).hexdigest(), 'bytes': len(expected), 'runs': results,
              'initial_patterns_bgra': [[0,255,0,0],[255,0,255,255]],
              'limitations': ['Only requested scene replayed', 'Native Apple profile', 'Two-pattern check bounds the initial-attachment experiment',
                              'Depth and indirect/tile/compute work remain outside this replay', 'CPU/Intel rounded-shadow replay pending',
                              'Intermediate allocation bytes outside captured render area are diagnostic only']}
    (out/'results.json').write_text(json.dumps(report, indent=2)+'\n')
    print(json.dumps({'pass': report['pass'], 'draws': len(draws), 'initial_patterns': len(results), 'bytes': len(expected)}))
    raise SystemExit(0 if report['pass'] else 1)


if __name__ == '__main__':
    main()
