#!/usr/bin/env python3
"""Compare native scene prefixes with recorded portable draws; diagnostic only."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

HERE=Path(__file__).resolve().parent
replay=runpy.run_path(str(HERE/'replay_ca.py'))
metrics=runpy.run_path(str(HERE/'portable_ca.py'))['pixel_error_metrics']

def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()

def diagnose(capture,corpus,bundle,runs,output,native_build=None):
    manifest=json.loads((bundle/'manifest.json').read_text());scene=manifest['scene']
    if manifest.get('scope')!='captured encoder graph':raise ValueError('prefix diagnostics require full scene graph')
    library=replay['inputs'](capture,corpus,scene)
    for name,digest in json.loads((bundle/'files.json').read_text()).items():
        if Path(name).is_absolute() or '..' in Path(name).parts or sha(bundle/name)!=digest:raise ValueError('bundle integrity')
    recorded={}
    for backend,root in runs.items():
        report=json.loads((root/'results.json').read_text())
        if report['bundle_sha256']!=sha(bundle/'files.json') or report['draw_ids']!=manifest['draw_ids']:raise ValueError('portable graph provenance')
        recorded[backend]={r['id']:r for p in report['passes'] for r in p['report']['runs']}
    cases=[]
    for name in manifest['passes']:
        part=json.loads((bundle/name/'manifest.json').read_text())
        if part['capture_report_sha256']!=sha(capture/'report.json'):raise ValueError('capture/bundle mismatch')
        for case in part['cases']:
            for backend,root in runs.items():
                record=recorded[backend].get(case['id']);path=root/name/(case['id']+'.bgra')
                if not record or record['exit']!=0 or sha(path)!=record['output_sha256']:raise ValueError('portable draw provenance')
            cases.append((name,part,case))
    state=json.loads((capture/'capture/capture.json').read_text())
    if manifest['draw_ids']!=[d['id'] for d in state['draws'] if d['scene']==scene] or len(cases)!=len(manifest['draw_ids']):raise ValueError('prefix draw coverage')
    output.mkdir(parents=True,exist_ok=False);executable=output/'replay-ca'
    source=HERE/'replay_ca.m';argv=['/usr/bin/clang','-fno-objc-arc','-framework','Foundation','-framework','Metal',str(source),'-o',str(executable)]
    if native_build:
        previous=json.loads((native_build/'results.json').read_text());existing=native_build/'replay-ca'
        if sha(existing)!=previous['executable_sha256'] or any(previous['sources'][p.name]!=sha(p) for p in (source,HERE/'replay_passes.h')):raise ValueError('native build provenance')
        executable.write_bytes(existing.read_bytes());executable.chmod(0o755);argv=previous['build_argv']
    else:
        with (output/'build.log').open('wb') as log:subprocess.run(argv,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=120)
    results=[]
    for draw_id,(name,part,case) in zip(manifest['draw_ids'],cases):
        targets=[];commands=[]
        for pattern in (0,1):
            target=output/(case['id']+f'-native-{pattern}.bgra')
            command=[str(executable),str(capture/'capture'),str(library),str(target),str(pattern),scene,str(draw_id)]
            with target.with_suffix('.log').open('wb') as log:subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=120)
            targets.append(target);commands.append(command)
        expected=targets[0].read_bytes();pattern_errors=metrics(targets[1].read_bytes(),expected,part['allocation'],part['render_area'])
        if not pattern_errors['extent_match'] or any(c['different_bytes'] for c in pattern_errors['channels'].values()):raise ValueError('prefix depends on initial attachment pattern')
        errors={backend:metrics((root/name/(case['id']+'.bgra')).read_bytes(),expected,part['allocation'],part['render_area']) for backend,root in runs.items()}
        results.append(dict(draw=draw_id,case=case['id'],encoder=part['encoder'],commands=commands,native_files=[p.name for p in targets],native_sha256=[sha(p) for p in targets],errors=errors))
    expected=(capture/'capture'/(scene+'.bgra')).read_bytes()
    if targets[0].read_bytes()!=expected:raise ValueError('last prefix differs from native captured final')
    report=dict(schema=1,scope='native draw-prefix diagnosis; full scene acceptance unchanged',execution_complete=True,n3_acceptance='incomplete',scene=scene,
                capture_report_sha256=sha(capture/'report.json'),bundle_sha256=sha(bundle/'files.json'),library_sha256=sha(library),executable_sha256=sha(executable),build_argv=argv,
                sources={p.name:sha(p) for p in (Path(__file__),source,HERE/'replay_passes.h',HERE/'replay_ca.py',HERE/'portable_ca.py')},portable_reports={b:sha(p/'results.json') for b,p in runs.items()},draws=results)
    (output/'results.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps({'draws':len(results),'execution_complete':True}));return report

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for key in ('capture','corpus','bundle','cpu-run','intel-run','output'):parser.add_argument('--'+key,type=Path,required=True)
    parser.add_argument('--native-build',type=Path,help='reuse a prefix diagnostic runner after verifying its source and executable hashes')
    args=parser.parse_args()
    diagnose(args.capture.resolve(),args.corpus.resolve(),args.bundle.resolve(),{'cpu':args.cpu_run.resolve(),'intel':args.intel_run.resolve()},args.output.resolve(),args.native_build.resolve() if args.native_build else None)

if __name__=='__main__':main()
