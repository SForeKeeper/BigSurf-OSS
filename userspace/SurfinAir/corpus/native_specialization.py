#!/usr/bin/env python3
"""Check native function admission without inferring runtime variant legality."""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import subprocess


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def prepare(corpus, manifest, base_only=False):
    file_manifest=json.loads((corpus/'files.json').read_text())
    if sha(corpus/'inventory.json')!=file_manifest.get('inventory.json'):
        raise ValueError('corpus inventory integrity')
    inventory=json.loads((corpus/'inventory.json').read_text())
    known={}
    for library in inventory:
        for sliced in library['slices']:
            path=corpus/sliced['file']
            for function in sliced['functions']:
                key=(library['name'],function['sha256'],function['name'],function['file'])
                value=(path,sliced['sha256'])
                if key in known and known[key]!=value:
                    raise ValueError('ambiguous native library for AIR identity')
                known[key]=value
    targets=[];seen=set();verified=set();libraries={}
    for target in manifest['targets']:
        if base_only and 'base' not in target['groups']:continue
        identity_data={name:target[name] for name in ['file','air_sha256','entry','constants']}
        if 'resource_profile' in target:identity_data['resource_profile']=target['resource_profile']
        key=hashlib.sha256(json.dumps(identity_data,sort_keys=True,separators=(',', ':')).encode()).hexdigest()
        if key!=target['key']:raise ValueError('target key differs from AIR/constants/profile')
        if target['key'] in seen:raise ValueError('duplicate target key')
        seen.add(target['key'])
        identity=(target['library'],target['air_sha256'],target['entry'],target['file'])
        if identity not in known:raise ValueError('target AIR identity absent from corpus inventory')
        path,digest=known[identity]
        for file,expected in [(path,digest),(corpus/target['file'],target['air_sha256'])]:
            if (file,expected) not in verified:
                if sha(file)!=expected:raise ValueError('native admission input integrity: '+str(file))
                verified.add((file,expected))
        libraries[str(path.resolve())]=digest
        targets.append({'key':target['key'],'library_path':str(path.resolve()),'entry':target['entry'],
                        'constants':target['constants']})
    if not targets:raise ValueError('empty native admission selection')
    return {'schema':1,'scope':'native function admission only; no pipeline creation or GPU execution',
            'selection':'base' if base_only else 'all-generated-targets','libraries':libraries,'targets':targets}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ['corpus','targets','executable','output']:parser.add_argument('--'+name,type=Path,required=True)
    parser.add_argument('--base-only',action='store_true')
    pipeline_mode=parser.add_mutually_exclusive_group()
    pipeline_mode.add_argument('--compute-pipelines',action='store_true',help='also create compute pipelines for kernel-only targets; no GPU execution')
    pipeline_mode.add_argument('--tile-rgba16float',action='store_true',help='probe kernel tile pipelines with one RGBA16Float attachment and one sample; no GPU execution')
    args=parser.parse_args()
    manifest=json.loads(args.targets.read_text())
    request=prepare(args.corpus,manifest,args.base_only)
    if args.compute_pipelines:
        request['scope']='native function and compute pipeline admission; no GPU execution'
    if args.tile_rgba16float:
        request['scope']='native tile pipeline probe with RGBA16Float attachment0/sample1; no dispatch geometry or runtime-selection claim'
    request.update(generator_sha256=sha(Path(__file__)),targets_sha256=sha(args.targets),corpus_files_sha256=sha(args.corpus/'files.json'),
                   executable_sha256=sha(args.executable))
    args.output.mkdir(parents=True,exist_ok=False)
    request_path=args.output/'request.json';request_path.write_text(json.dumps(request,indent=2)+'\n')
    result_path=args.output/'results.jsonl'
    with (args.output/'native.log').open('w') as log:
        command=[str(args.executable.resolve()),str(request_path.resolve()),str(result_path.resolve())]
        if args.compute_pipelines:command.append('--compute-pipelines')
        if args.tile_rgba16float:command.append('--tile-rgba16float')
        result=subprocess.run(command,stdout=log,stderr=subprocess.STDOUT)
    rows=[json.loads(line) for line in result_path.read_text().splitlines()] if result_path.exists() else []
    expected=[r['key'] for r in request['targets']];actual=[r['key'] for r in rows]
    complete=result.returncode==0 and actual==expected
    summary={'schema':1,'scope':request['scope'],'n3_acceptance':'incomplete',
             'runtime_selectability_established':False,'evaluation_complete':complete,'exit':result.returncode,
             'requested':len(expected),'completed':len(rows),'counts':dict(Counter(r['classification'] for r in rows)),
             'generator_sha256':request['generator_sha256'],'request_sha256':sha(request_path),'results_sha256':sha(result_path) if result_path.exists() else None,
             'executable_sha256':request['executable_sha256'],'targets_sha256':request['targets_sha256']}
    (args.output/'summary.json').write_text(json.dumps(summary,indent=2)+'\n');print(json.dumps(summary))
    return 0 if complete else 1


if __name__=='__main__':raise SystemExit(main())
