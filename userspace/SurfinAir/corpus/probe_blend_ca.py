#!/usr/bin/env python3
"""Disable captured primary blending to isolate source-output numerical differences.

The modified capture is diagnostic; it never earns scene acceptance credit.
"""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import shutil
import subprocess

HERE=Path(__file__).resolve().parent

def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()
def save(path,value):path.write_text(json.dumps(value,indent=2)+'\n')

def analyze(output):
    portable=runpy.run_path(str(HERE/'portable_ca.py'))
    provenance=json.loads((output/'provenance.json').read_text())
    bundle=output/'bundle'
    if sha(bundle/'files.json')!=provenance['bundle_sha256']:raise ValueError('diagnostic bundle changed')
    runs=json.loads((output/'native-runs.json').read_text())
    if len(runs)!=2 or any(r['exit']!=0 for r in runs):raise ValueError('native diagnostic incomplete')
    for index,run in enumerate(runs):
        if sha(output/f'native-{index}.bgra')!=run['output_sha256']:raise ValueError('native output changed')
    expected=(output/'native-0.bgra').read_bytes()
    if expected!=(output/'native-1.bgra').read_bytes():raise ValueError('native initial-pattern disagreement')
    manifest=json.loads((bundle/'manifest.json').read_text());last=manifest['passes'][-1]
    case=json.loads((bundle/last/'manifest.json').read_text())['cases'][-1]
    results={}
    for backend in ('cpu','intel'):
        directory=output/backend
        if not directory.exists():continue
        report=json.loads((directory/'results.json').read_text())
        if report['bundle_sha256']!=provenance['bundle_sha256']:raise ValueError('backend bundle mismatch')
        if len(report['passes'])!=len(manifest['passes']) or any(r['exit'] for p in report['passes'] for r in p['report']['runs']):
            raise ValueError('backend execution incomplete')
        path=directory/last/(case['id']+'.bgra')
        if sha(path)!=report['passes'][-1]['report']['runs'][-1]['output_sha256']:raise ValueError('backend output changed')
        results[backend]=dict(output_sha256=sha(path),errors=portable['pixel_error_metrics'](path.read_bytes(),expected))
    save(output/'comparison.json',dict(diagnostic_only=True,native_sha256=runs[0]['output_sha256'],backends=results))


def build(capture,corpus,matrix,scene,native,cpu,output):
    portable=runpy.run_path(str(HERE/'portable_ca.py'))
    library=portable['native']['inputs'](capture,corpus,scene)
    output.mkdir(parents=True,exist_ok=False);derived=output/'derived';derived.mkdir()
    shutil.copytree(capture/'capture',derived/'capture')
    state=json.loads((derived/'capture/capture.json').read_text())
    draws=[d for d in state['draws'] if d['scene']==scene]
    pipeline_ids={d['pipeline_id'] for d in draws}
    changes=[]
    for identity in sorted(pipeline_ids):
        pipeline=state['pipelines'][identity]
        for attachment in pipeline['attachments']:
            if attachment['index']==0 and attachment['blend']:
                changes.append(dict(pipeline=identity,before=dict(attachment)))
                attachment['blend']=False
    if not changes:raise ValueError('scene has no primary blending to isolate')
    save(derived/'capture/capture.json',state)
    report=json.loads((capture/'report.json').read_text())
    report['diagnostic_only']=True;report['descriptor_changes']=changes
    report['artifacts']['capture.json']=sha(derived/'capture/capture.json')
    save(derived/'report.json',report)
    runs=[]
    for initial in (0,1):
        target=output/f'native-{initial}.bgra'
        argv=[str(native),str(derived/'capture'),str(library),str(target),str(initial),scene]
        result=subprocess.run(argv,capture_output=True,timeout=120)
        (output/f'native-{initial}.log').write_bytes(result.stdout+result.stderr)
        runs.append(dict(argv=argv,exit=result.returncode,output_sha256=sha(target) if target.exists() else None))
        save(output/'native-runs.json',runs);result.check_returncode()
    if (output/'native-0.bgra').read_bytes()!=(output/'native-1.bgra').read_bytes():
        raise ValueError('diagnostic native output depends on initial attachment')
    portable['export_graph'](derived,corpus,matrix,output/'bundle',scene)
    # Existing expected images remain the original capture. Its verdict must not
    # be interpreted as acceptance of the modified diagnostic descriptor.
    portable['execute'](output/'bundle',cpu,output/'cpu')
    save(output/'provenance.json',dict(diagnostic_only=True,scene=scene,changes=changes,
        original_capture_report_sha256=sha(capture/'report.json'),
        derived_capture_report_sha256=sha(derived/'report.json'),
        native_executable_sha256=sha(native),cpu_executable_sha256=sha(cpu),
        native_source_reference=str(library),library_sha256=sha(library),
        source_sha256=sha(Path(__file__)),bundle_sha256=sha(output/'bundle/files.json')))
    analyze(output)

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ('capture','corpus','matrix','native','cpu','output'):parser.add_argument('--'+name,type=Path,required=True)
    parser.add_argument('--scene',required=True);args=parser.parse_args()
    build(args.capture.resolve(),args.corpus.resolve(),args.matrix.resolve(),args.scene,args.native.resolve(),args.cpu.resolve(),args.output.resolve())
