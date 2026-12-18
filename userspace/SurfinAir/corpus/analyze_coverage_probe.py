#!/usr/bin/env python3
"""Compare captured-geometry probes and reconstruct their half coverage formula.

These diagnostics do not establish scene acceptance or primitive-aware derivative
correctness. Input and fwidth values are observed in separate shader variants.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct


def sha(data):return hashlib.sha256(data).hexdigest()
def half(value):return struct.unpack('<e',struct.pack('<e',value))[0]

def analyze(root,baseline):
    hashes={};samples={}
    for mode in ('uv','uv_width','coverage'):
        samples[mode]={}
        first=(root/mode/'native-0.rgba16').read_bytes()
        if first!=(root/mode/'native-1.rgba16').read_bytes():raise ValueError('native initial-pattern disagreement')
        runs=json.loads((root/mode/'native-runs.json').read_text())
        if len(runs)!=2 or any(r['exit'] for r in runs):raise ValueError('native execution incomplete')
        for backend in ('native','cpu','intel'):
            path=root/mode/('native-0.rgba16' if backend=='native' else backend+'/ca-transformed-17.rgba16')
            data=path.read_bytes()
            if len(data)!=256*128*8:raise ValueError('probe output extent')
            if backend!='native':
                runs=json.loads((root/mode/backend/'runs.json').read_text())['runs']
                if len(runs)!=2 or any(r['exit'] for r in runs) or runs[-1]['output_sha256']!=sha(data):raise ValueError('portable output integrity')
            hashes[str(path)]=sha(data);samples[mode][backend]=struct.unpack('<131072e',data)
    results={}
    for backend in ('native','cpu','intel'):
        uv=samples['uv'][backend];uvw=samples['uv_width'][backend];actual=samples['coverage'][backend]
        stats={}
        for mode in samples:
            values=samples[mode][backend];native=samples[mode]['native']
            stats[mode]=[dict(different=sum(a!=b for a,b in zip(values[c::4],native[c::4])),
                             maximum_error=max(abs(a-b) for a,b in zip(values[c::4],native[c::4]))) for c in range(4)]
        count=different=0;maximum=0
        for i in range(0,len(uv),4):
            # Background sentinel is (B,A)=(0,1); layer color has equal positive R/A.
            if uv[i+2]<=0 or uv[i+2]!=uv[i+3]:continue
            terms=[half(min(1,max(0,half(half(half(1-abs(uvw[i+c]))/max(uvw[i+2+c],half(.0001)))+.5)))) for c in (0,1)]
            expected=half(half(terms[0]*terms[1])*uv[i+2]);count+=1;different+=expected!=actual[i];maximum=max(maximum,abs(expected-actual[i]))
        if count==0:raise ValueError('empty coverage formula comparison')
        path=baseline/('native-0.rgba16' if backend=='native' else backend+'/ca-transformed-17.rgba16')
        original=path.read_bytes();hashes[str(path)]=sha(original)
        raw=(root/'coverage'/('native-0.rgba16' if backend=='native' else backend+'/ca-transformed-17.rgba16')).read_bytes()
        results[backend]=dict(channels=stats,covered_pixels=count,formula_different=different,formula_maximum_error=maximum,
                              reproduced_captured_shader=raw==original)
    report=dict(diagnostic_only=True,output_hashes=hashes,backends=results)
    (root/'analysis.json').write_text(json.dumps(report,indent=2)+'\n');return report

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--probe',type=Path,required=True);parser.add_argument('--baseline',type=Path,required=True)
    args=parser.parse_args();print(json.dumps(analyze(args.probe.resolve(),args.baseline.resolve())['backends'],indent=2))
