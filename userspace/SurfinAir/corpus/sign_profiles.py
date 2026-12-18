#!/usr/bin/env python3
"""Isolate native sign signed-zero behavior across strict compiler profiles."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess

HERE=Path(__file__).resolve().parent
INPUT=(0x80000000,0,0xff800000,0x7f800000,0xc0500000,0x40500000,0x7fc00000,0xffc00000)
EXPECTED=(0x80000000,0,0xbf800000,0x3f800000,0xbf800000,0x3f800000,0,0)
PROFILES={'legacy-o0':['-O0','-fno-fast-math'],
          'legacy-o2':['-O2','-fno-fast-math'],
          'safe-o2':['-O2','-fmetal-math-mode=safe','-fmetal-math-fp32-functions=precise']}

def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()
def save(path,value):path.write_text(json.dumps(value,indent=2)+'\n')

def build(root,metal,native,llvm_dis):
    root.mkdir(parents=True,exist_ok=False)
    (root/'outputs').mkdir();(root/'logs').mkdir()
    shutil.copyfile(HERE/'sign_profiles.metal',root/'source.metal')
    (root/'input.bin').write_bytes(struct.pack('<8I',*INPUT))
    (root/'initial.bin').write_bytes(bytes([0xa5])*96)
    commands=[]
    def run(argv):
        argv=list(map(str,argv));result=subprocess.run(argv,capture_output=True,timeout=120)
        index=len(commands);(root/'logs'/f'{index}.stdout').write_bytes(result.stdout)
        (root/'logs'/f'{index}.stderr').write_bytes(result.stderr)
        commands.append(dict(argv=argv,exit=result.returncode));save(root/'commands.json',commands)
        result.check_returncode()
    cases=[]
    for profile,flags in PROFILES.items():
        run([metal/'metal','-std=metal3.0','-mmacosx-version-min=14.4',*flags,'-c',root/'source.metal','-o',root/(profile+'.air')])
        run([metal/'metallib',root/(profile+'.air'),'-o',root/(profile+'.metallib')])
        run([llvm_dis,root/(profile+'.air'),'-o',root/(profile+'.ll')])
        for precision in ('float','half'):
            cases.append(dict(id=profile+'-'+precision,kind='compute',entry=precision+'_sign_profile',
                              library=profile+'.metallib',constants={},threads=8,group=8,output_slot=1,
                              buffers=[dict(slot=0,input='input.bin'),dict(slot=1,input='initial.bin')]))
    save(root/'cases.json',dict(cases=cases));run([native,root])
    records=[]
    for case in cases:
        values=struct.unpack('<24I',(root/'outputs'/(case['id']+'.bin')).read_bytes())
        # NaN payload/sign after conversion is diagnostic; finite conversion must be exact.
        controls=tuple(values[::3])==INPUT and tuple(values[1::3][:6])==INPUT[:6]
        result=tuple(values[2::3])
        records.append(dict(id=case['id'],controls_pass=controls,matches_oracle=result==EXPECTED,
                            differing_inputs=[i for i,(a,b) in enumerate(zip(result,EXPECTED)) if a!=b],
                            input_bits=[f'{v:08x}' for v in INPUT],
                            converted_bits=[f'{v:08x}' for v in values[1::3]],
                            sign_bits=[f'{v:08x}' for v in result]))
    save(root/'report.json',dict(schema=1,profiles=PROFILES,expected_sign_bits=[f'{v:08x}' for v in EXPECTED],
                               cases=records,pass_all=all(r['controls_pass'] and r['matches_oracle'] for r in records)))
    save(root/'provenance.json',dict(source_sha256=sha(HERE/'sign_profiles.metal'),
         tools={str(p):sha(p) for p in (metal/'metal',metal/'metallib',native,llvm_dis)},
         files={str(p.relative_to(root)):sha(p) for p in sorted(root.rglob('*')) if p.is_file()}))
    print(json.dumps(records,indent=2))

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ('output','metal-bin','native','llvm-dis'):parser.add_argument('--'+name,type=Path,required=True)
    args=parser.parse_args();build(args.output.resolve(),args.metal_bin.resolve(),args.native.resolve(),args.llvm_dis.resolve())
