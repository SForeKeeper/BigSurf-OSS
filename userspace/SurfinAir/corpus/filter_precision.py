#!/usr/bin/env python3
"""Measure filter-weight precision with an analytic 0-to-1 ramp and packed half readback."""
import argparse
import hashlib
import itertools
import json
import math
import os
from pathlib import Path
import struct
import subprocess

HERE=Path(__file__).resolve().parent

def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()

def build(root,metal,native,cpu):
    root.mkdir(parents=True,exist_ok=False);(root/'outputs').mkdir()
    source=HERE/'filter_precision.metal'
    commands=[[str(metal/'metal'),'-std=metal3.0','-mmacosx-version-min=14.4','-c',str(source),'-o',str(root/'probe.air')],
              [str(metal/'metallib'),str(root/'probe.air'),'-o',str(root/'probe.metallib')]]
    for argv in commands:subprocess.run(argv,check=True,capture_output=True,timeout=120)
    cases=[]
    for fmt in ('bgra8unorm','rgba16float'):
        path=fmt+'.bin';(root/path).write_bytes(bytes([0,0,0,0,255,255,255,255]) if fmt=='bgra8unorm' else struct.pack('<8e',0,0,0,0,1,1,1,1))
        case=dict(id=fmt,kind='render',library='probe.metallib',vertex='fullscreen',fragment='probe',vertex_air='probe.air',fragment_air='probe.air',width=1024,height=1,format='rgba8unorm',samples=1,blend=False,cull='none',topology='triangle',vertex_count=3,buffers=[],textures=[dict(slot=3,input=path,width=2,height=1,format=fmt)],samplers=[dict(slot=0,filter='linear',address='clamp-to-edge',normalized_coordinates=True)],auxiliary_target=dict(index=1,format='rgba16float'))
        cases.append(case);(root/(fmt+'.json')).write_text(json.dumps(case,indent=2)+'\n')
    (root/'cases.json').write_text(json.dumps(dict(cases=cases),indent=2)+'\n')
    subprocess.run([str(native),str(root)],check=True,capture_output=True,timeout=120)
    for case in cases:subprocess.run([str(cpu),str(root),str(root/(case['id']+'.json')),str(root/('cpu-'+case['id']+'.bin'))],check=True,capture_output=True,timeout=120)
    (root/'provenance.json').write_text(json.dumps(dict(source_sha256=sha(source),build_argv=commands,native_sha256=sha(native),cpu_sha256=sha(cpu),inputs={p.name:sha(p) for p in root.iterdir() if p.is_file()}),indent=2)+'\n')


def run_intel(root,build):
    config=json.loads((build/'build.json').read_text());executable=Path(config['executable']);icd=Path(config['icd']);runs=[]
    for fmt in ('bgra8unorm','rgba16float'):
        target=root/('intel-'+fmt+'.bin');spec=root/(fmt+'.json');argv=[str(executable),str(root),str(spec),str(target)]
        run=subprocess.run(argv,capture_output=True,timeout=120,env=dict(os.environ,VK_DRIVER_FILES=str(icd)))
        (root/('intel-'+fmt+'.log')).write_bytes(run.stdout+run.stderr);run.check_returncode()
        runs.append(dict(argv=argv,spec_sha256=sha(spec),output=target.name,output_sha256=sha(target)))
    (root/'intel-run.json').write_text(json.dumps(dict(executable_sha256=sha(executable),icd_sha256=sha(icd),air_sha256=sha(root/'probe.air'),runs=runs),indent=2)+'\n')


def analyze(root):
    provenance=json.loads((root/'provenance.json').read_text())
    if provenance['source_sha256']!=sha(HERE/'filter_precision.metal'):raise ValueError('filter probe source changed')
    for name,digest in provenance['inputs'].items():
        if Path(name).name!=name or sha(root/name)!=digest:raise ValueError('filter probe integrity')
    intel=json.loads((root/'intel-run.json').read_text())
    if intel['air_sha256']!=sha(root/'probe.air'):raise ValueError('Intel filter AIR mismatch')
    for run in intel['runs']:
        name=run['output']
        if name not in ('intel-bgra8unorm.bin','intel-rgba16float.bin'):raise ValueError('Intel filter output identity')
        if sha(root/name)!=run['output_sha256']:raise ValueError('Intel filter output integrity')
        if sha(root/(name.removeprefix('intel-').removesuffix('.bin')+'.json'))!=run['spec_sha256']:raise ValueError('Intel filter spec integrity')
    if {r['output'] for r in intel['runs']}!={'intel-bgra8unorm.bin','intel-rgba16float.bin'}:raise ValueError('missing Intel filter run')
    records=[];pairs=[];files={};passed=True
    for fmt in ('bgra8unorm','rgba16float'):
        pixels={}
        for backend,path in [('native',root/'outputs'/(fmt+'.bin')),('cpu',root/('cpu-'+fmt+'.bin')),('intel',root/('intel-'+fmt+'.bin'))]:
            data=path.read_bytes();files[str(path.relative_to(root))]=sha(path)
            if len(data)!=1024*12:raise ValueError('filter probe output extent')
            values=struct.unpack('<4096e',data[4096:]);error=max(abs(v-(i//4)/1024) if math.isfinite(v) else math.inf for i,v in enumerate(values))
            primary_error=max(abs(v-round((i//4)*255/1024)) for i,v in enumerate(data[:4096]))
            # One 8-bit weight quantum, plus UNORM filtering and half conversion.
            bound=1/256+1/4096+(1/255 if fmt=='bgra8unorm' else 0)
            valid=error<=bound and primary_error<=2;passed &= valid;pixels[backend]=data[:4096]
            records.append(dict(format=fmt,backend=backend,maximum_half_error=error,half_error_bound=bound,maximum_unorm_error=primary_error,pass_=valid))
        for a,b in itertools.combinations(pixels,2):pairs.append(dict(format=fmt,backends=[a,b],maximum_unorm_difference=max(abs(x-y) for x,y in zip(pixels[a],pixels[b]))))
    report=dict(schema=1,scope='two-texel linear-filter weight ramp, 1024 coordinates, not a general texture oracle',source_sha256=provenance['source_sha256'],provenance_sha256=sha(root/'provenance.json'),intel_provenance_sha256=sha(root/'intel-run.json'),records=records,pairs=pairs,artifacts=files)
    report['pass']=bool(passed);report['one_unorm_step_across_tested_backends']=passed and all(p['maximum_unorm_difference']<=1 for p in pairs)
    (root/'report.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2));return report


def main():
    parser=argparse.ArgumentParser(description=__doc__);sub=parser.add_subparsers(dest='command',required=True)
    make=sub.add_parser('build')
    for key in ('output','metal-bin','native','cpu'):make.add_argument('--'+key,type=Path,required=True)
    run=sub.add_parser('run-intel');run.add_argument('--input',type=Path,required=True);run.add_argument('--build',type=Path,required=True)
    check=sub.add_parser('analyze');check.add_argument('--input',type=Path,required=True)
    args=parser.parse_args()
    if args.command=='build':build(args.output.resolve(),args.metal_bin.resolve(),args.native.resolve(),args.cpu.resolve())
    elif args.command=='run-intel':run_intel(args.input.resolve(),args.build.resolve())
    else:raise SystemExit(0 if analyze(args.input.resolve())['pass'] else 1)

if __name__=='__main__':main()
