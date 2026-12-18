"""Measure controlled filter profiles; these diagnostics do not waive scene failures."""
import argparse,hashlib,json,math,struct
from pathlib import Path

def f32(v):return struct.unpack('<f',struct.pack('<f',v))[0]
def read(root,backend,name):
 path=root/('outputs' if backend=='native' else backend)/(name+'.bin')
 data=path.read_bytes()
 if len(data)!=33024*8:raise ValueError('filter probe extent')
 if backend!='native':
  runs=json.loads((root/backend/'runs.json').read_text())['runs'];run=next(r for r in runs if r['id']==name)
  if run['exit'] or hashlib.sha256(data).hexdigest()!=run['output_sha256']:raise ValueError('filter probe execution/hash')
 values=[]
 for row in struct.iter_unpack('<4e',data):
  if any(not math.isfinite(v) or v!=int(v) or not 0<=v<=255 for v in row):raise ValueError('float byte encoding')
  value=struct.unpack('<f',bytes(map(int,row)))[0]
  if not math.isfinite(value):raise ValueError('nonfinite filter result')
  values.append(value)
 return values

def analyze(sweep,validation):
 report=dict(diagnostic_only=True,sweep={},validation={})
 for backend in ['native','cpu','intel']:
  rows={}
  for case in json.loads((sweep/'cases.json').read_text())['cases']:
   name=case['id'];values=read(sweep,backend,name);model=[]
   for i in range(33024):
    w=min(i,32768)/32768
    if backend=='cpu':expected=w
    else:
     q=(min(i,32768)+64)//128
     expected=f32(((q*255+8)//16)/(16*255)) if backend=='native' and 'rgba8' in name else q/256
    model.append(expected)
   rows[name]=dict(samples=len(values),unique_values=len(set(values)),model_differences=sum(a!=b for a,b in zip(values,model)),
                   maximum_ideal_error=max(abs(v-min(i,32768)/32768) for i,v in enumerate(values)))
  report['sweep'][backend]=rows
 weights=json.loads((validation/'weights.json').read_text());corners=[(0,255,255,0),(13,71,149,239),(255,0,1,254),(19,19,19,19)]
 if len(weights)!=33024:raise ValueError('validation coordinate count')
 for backend in ['native','cpu','intel']:
  rows={}
  for case in json.loads((validation/'cases.json').read_text())['cases']:
   name=case['id'];c=corners[int(name.split('-')[0])];unorm='rgba8' in name;values=read(validation,backend,name)
   errors=dict(quantized_exact=0,quantized_fixed4=0,quantized_half_rne=0);maxerrors={k:0 for k in errors};maximum_ideal_error=0
   for (x,y),value in zip(weights,values):
    a=(x+64)//128;b=(y+64)//128
    n=c[0]*(256-a)*(256-b)+c[1]*a*(256-b)+c[2]*(256-a)*b+c[3]*a*b
    ideal=(c[0]*(32768-x)*(32768-y)+c[1]*x*(32768-y)+c[2]*(32768-x)*y+c[3]*x*y)/(32768**2*(255 if unorm else 256))
    exact=n/(65536*(255 if unorm else 256))
    models=dict(quantized_exact=f32(exact),quantized_fixed4=f32(((n+2048)//4096)/(16*255)),quantized_half_rne=struct.unpack('<e',struct.pack('<e',exact))[0])
    maximum_ideal_error=max(maximum_ideal_error,abs(value-ideal))
    for k,expected in models.items():errors[k]+=value!=expected;maxerrors[k]=max(maxerrors[k],abs(value-expected))
   rows[name]=dict(samples=len(values),model_differences=errors,maximum_model_errors=maxerrors,maximum_ideal_error=maximum_ideal_error)
  report['validation'][backend]=rows
 return report

if __name__=='__main__':
 parser=argparse.ArgumentParser(description=__doc__)
 parser.add_argument('--sweep',type=Path,required=True);parser.add_argument('--validation',type=Path,required=True);parser.add_argument('--output',type=Path,required=True)
 args=parser.parse_args();result=analyze(args.sweep,args.validation);args.output.write_text(json.dumps(result,indent=2)+'\n')
