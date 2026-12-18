import argparse,hashlib,json,math,struct
from pathlib import Path
parser=argparse.ArgumentParser(description='Reconstruct captured shadow sampling and opacity without changing acceptance.')
parser.add_argument('--evaluation',type=Path,required=True)
args=parser.parse_args();r=args.evaluation.resolve();p=r/'shadow-coordinate-probe-per'
manifest=json.loads((p/'evidence.json').read_text())
for name,digest in manifest['artifacts'].items():
 if hashlib.sha256((r/name).read_bytes()).hexdigest()!=digest:raise ValueError('artifact mismatch: '+name)
if any(c['exit'] for c in json.loads((p/'commands.json').read_text())):raise ValueError('native probe execution')
tex=(r/'shadow-half-source/assets/encoder-0004-texture-7-s0-l0.bin').read_bytes()
half=lambda x:struct.unpack('<e',struct.pack('<e',x))[0]
f32=lambda x:struct.unpack('<f',struct.pack('<f',x))[0]
def decode(b,i):return struct.unpack('<f',bytes(map(int,struct.unpack_from('<4e',b,i*8))))[0]
report={}
for backend,file in [('native','native-0.rgba16'),('cpu','cpu/ca-rounded-shadow-4.rgba16'),('intel','intel/ca-rounded-shadow-4.rgba16')]:
 data={m:(p/m/file).read_bytes() for m in ['u_bits','v_bits','sample']};original=(r/'shadow-half-source'/file.replace('intel/','intel-half-fetch/')).read_bytes()
 if backend=='native':
  for mode,raw in data.items():
   alternate=(p/mode/'native-1.rgba16').read_bytes()
   if any(raw[(y*256+x)*8:(y*256+x+1)*8]!=alternate[(y*256+x)*8:(y*256+x+1)*8] for y in range(126) for x in range(206)):raise ValueError('native initial pattern')
 else:
  for mode in data:
   run=json.loads((p/mode/backend/'runs.json').read_text())['runs'][0]
   if run['exit'] or hashlib.sha256(data[mode]).hexdigest()!=run['output_sha256']:raise ValueError('portable probe execution/hash')
 errors={k:0 for k in ['continuous','quantized256','fixed4','sample_times_alpha']};maxerr={k:0 for k in errors}
 for y in range(126):
  for x in range(206):
   i=y*256+x;u=decode(data['u_bits'],i);v=decode(data['v_bits'],i);obs=struct.unpack_from('<4e',data['sample'],i*8)[3]
   px=f32(f32(u*64)-.5);py=f32(f32(v*64)-.5);ix=math.floor(px);iy=math.floor(py);wx=px-ix;wy=py-iy
   def bilinear(wx,wy):return sum(tex[(max(0,min(63,iy+dy))*64+max(0,min(63,ix+dx)))*4+3]*(wx if dx else 1-wx)*(wy if dy else 1-wy) for dy in range(2) for dx in range(2))
   continuous=bilinear(wx,wy);quantized=bilinear(math.floor(wx*256+.5)/256,math.floor(wy*256+.5)/256)
   models=dict(continuous=half(continuous/255),quantized256=half(quantized/255),fixed4=half(math.floor(quantized*16+.5)/(16*255)))
   for k,val in models.items():errors[k]+=val!=obs;maxerr[k]=max(maxerr[k],abs(val-obs))
   expected=struct.unpack_from('<4e',original,i*8)[3];predicted=half(obs*half(.8));errors['sample_times_alpha']+=expected!=predicted;maxerr['sample_times_alpha']=max(maxerr['sample_times_alpha'],abs(expected-predicted))
 report[backend]=dict(pixels=206*126,model_errors=errors,max_error=maxerr)
(p/'filter-analysis.json').write_text(json.dumps(report,indent=2)+'\n')
