"""Diagnose captured text coordinates without changing scene acceptance."""
import argparse,hashlib,json,math,struct
from pathlib import Path
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--probe',type=Path,required=True)
parser.add_argument('--parent',type=Path,required=True)
args=parser.parse_args();root=args.probe.resolve();parent=args.parent.resolve()
texture=(parent/'assets/encoder-0016-texture-14-s0-l0.bin').read_bytes()
if len(texture)!=360*80*4:raise ValueError('text texture extent mismatch')
if any(len(set(texture[i:i+4]))!=1 for i in range(0,len(texture),4)):raise ValueError('probe requires grayscale premultiplied glyph texels')
def f32(x):return struct.unpack('<f',struct.pack('<f',x))[0]
def half(x):return struct.unpack('<e',struct.pack('<e',x))[0]
def decode(data,offset):
 values=struct.unpack_from('<4e',data,offset)
 if any(not math.isfinite(v) or v!=int(v) or not 0<=v<=255 for v in values):raise ValueError('coordinate byte encoding')
 value=struct.unpack('<f',bytes(map(int,values)))[0]
 if not math.isfinite(value):raise ValueError('nonfinite coordinate')
 return value
report={};coords={}
for backend in ['native','cpu','intel']:
 def data(mode):
  path=root/mode/('native-0.rgba16' if backend=='native' else backend+'/ca-text-scale-2x-36.rgba16')
  value=path.read_bytes()
  if len(value)!=256*128*8:raise ValueError('probe output extent')
  if backend=='native':
   if value!=(root/mode/'native-1.rgba16').read_bytes():raise ValueError('native initial patterns differ')
  else:
   runs=json.loads((root/mode/backend/'runs.json').read_text())['runs']
   if len(runs)!=2 or any(r['exit'] for r in runs):raise ValueError('incomplete probe execution')
   if hashlib.sha256(value).hexdigest()!=runs[-1]['output_sha256']:raise ValueError('probe hash mismatch')
  return value
 ub,vb,samples=data('u_bits'),data('v_bits'),data('sample');original=(parent/('native-0.rgba16' if backend=='native' else ('cpu-final' if backend=='cpu' else 'intel')+'/ca-text-scale-2x-36.rgba16')).read_bytes();pairs=[];errors={k:0 for k in ['exact_coords','float_coords','quantized_256','ideal']};source_errors=0;maxres=[0,0]
 for y in range(43,83):
  for x in range(40,220):
   off=(y*256+x)*8;source_errors+=samples[off:off+8]!=original[off:off+8];u=decode(ub,off);v=decode(vb,off);pairs.append([u,v]);observed_channels=struct.unpack_from('<4e',samples,off)
   if len(set(observed_channels))!=1:raise ValueError('sample channels differ')
   observed=observed_channels[0]
   maxres[0]=max(maxres[0],abs(u*360-(2*(x-40)+1)));maxres[1]=max(maxres[1],abs(v*80-(2*(y-43)+1)))
   for mode in errors:
    px=u*360-.5;py=v*80-.5
    if mode=='float_coords':px=f32(f32(u*360)-.5);py=f32(f32(v*80)-.5)
    if mode=='quantized_256':px=round(px*256)/256;py=round(py*256)/256
    if mode=='ideal':px=2*(x-40)+.5;py=2*(y-43)+.5
    ix=math.floor(px);iy=math.floor(py);wx=px-ix;wy=py-iy
    if not 0<=ix<359 or not 0<=iy<79:raise ValueError('sample neighborhood outside interior')
    val=sum(texture[((iy+dy)*360+ix+dx)*4]/255*(wx if dx else 1-wx)*(wy if dy else 1-wy) for dy in range(2) for dx in range(2))
    errors[mode]+=half(val)!=observed
 report[backend]=dict(reproduced_captured_sample=source_errors==0,compared_pixels=7200,model_pixel_differences=errors,max_texel_coordinate_residual=maxres);coords[backend]=pairs
for b in ['cpu','intel']:
 report[b]['coordinate_differences_from_native']=[sum(a[c]!=n[c] for a,n in zip(coords[b],coords['native'])) for c in (0,1)]
 report[b]['max_coordinate_difference_from_native']=[max(abs(a[c]-n[c]) for a,n in zip(coords[b],coords['native'])) for c in (0,1)]
report=dict(diagnostic_only=True,backends=report)
(root/'analysis.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report))
