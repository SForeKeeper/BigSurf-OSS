import argparse,hashlib,json,struct
from pathlib import Path
parser=argparse.ArgumentParser(description='Evaluate measured native half source-over blending without changing acceptance.')
parser.add_argument('--evaluation',type=Path,required=True)
parser.add_argument('--fast-math',action='store_true')
args=parser.parse_args();root=args.evaluation.resolve()
manifest=json.loads((root/('blend-fast-precision-evidence.json' if args.fast_math else 'blend-precision-evidence.json')).read_text())
for name,digest in manifest['artifacts'].items():
 if hashlib.sha256((root/name).read_bytes()).hexdigest()!=digest:raise ValueError('blend evidence hash: '+name)
r=root/('blend-fast-alpha-sweep' if args.fast_math else 'blend-alpha-sweep');h=lambda v:struct.unpack('<e',struct.pack('<e',v))[0]
height=0x3c01;half_dest=[h(x/255) for x in range(256)];clamp=lambda x:max(0,min(255,round(x*255)))
for backend,name in [('native','outputs/')]:
 source=(r/(name+'source.bin')).read_bytes();expected=b''.join(struct.pack('<4H',s,s,s,s) for s in range(height));assert source==expected
 raw=(r/(name+'blend.bin')).read_bytes();assert len(raw)==height*256*4;assert raw[::4]==raw[1::4]==raw[2::4]==raw[3::4]
 names=['float','half-separated','half-fused','half-sum','half-destination-sum','byte-products'];errors={k:0 for k in names};examples={k:[] for k in names}
 for bits in range(height):
  s=struct.unpack('<e',struct.pack('<H',bits))[0];factor=h(1-s)
  for d in range(256):
   actual=raw[(bits*256+d)*4]
   models={'float':clamp(s+d/255*(1-s)), 'half-separated':clamp(h(s+h(half_dest[d]*factor))), 'half-fused':clamp(h(s+half_dest[d]*factor)), 'half-sum':clamp(h(s+d/255*(1-s))), 'half-destination-sum':clamp(h(s+half_dest[d]*(1-s))), 'byte-products':min(255,round(s*255)+round(d*(1-s)))}
   for k,value in models.items():
    if actual!=value:
     errors[k]+=1
     if len(examples[k])<4:examples[k].append([bits,d,actual,value])
 report=dict(backend=backend,source_half_encodings=height,destination_bytes=256,pixels=height*256,model_errors=errors,examples=examples)
 (r/(backend+'-analysis.json')).write_text(json.dumps(report,indent=2)+'\n');print(backend,errors,flush=True)

for backend in (() if args.fast_math else ('cpu','intel')):
 source=(r/(backend+'-source.bin')).read_bytes()
 if source!=expected:raise ValueError('portable source control')
 native=(r/'outputs/blend.bin').read_bytes();actual=(r/(backend+'-blend.bin')).read_bytes()
 if len(actual)!=len(native):raise ValueError('portable blend extent')
 (r/(backend+'-comparison.json')).write_text(json.dumps(dict(pixels=height*256,channel_differences=[sum(a!=b for a,b in zip(actual[c::4],native[c::4])) for c in range(4)]),indent=2)+'\n')

r=root/('blend-fast-color-sweep' if args.fast_math else 'blend-color-sweep');h=lambda v:struct.unpack('<e',struct.pack('<e',v))[0];clamp=lambda v:max(0,min(255,round(v*255)));height=0x3c01;dest=[h(x/255) for x in range(256)];report={}
for name,alpha in [('low',.1),('mid',.5),('high',.8)]:
 a=h(alpha);factor=h(1-a);raw=(r/'outputs'/('color-'+name+'.bin')).read_bytes();assert len(raw)==height*256*4;assert raw[::4]==raw[1::4]==raw[2::4]
 products=[h(d*factor) for d in dest];errors={k:0 for k in ['half-separated','half-fused','float']};alpha_errors=0
 for bits in range(height):
  s=struct.unpack('<e',struct.pack('<H',bits))[0]
  for d in range(256):
   index=(bits*256+d)*4;actual=raw[index];models={'half-separated':clamp(h(s+products[d])),'half-fused':clamp(h(s+dest[d]*factor)),'float':clamp(s+d/255*(1-a))}
   alpha_errors+=raw[index+3]!=clamp(h(a+(dest[d]*factor if args.fast_math else products[d])))
   for k,v in models.items():errors[k]+=v!=actual
 report[name]=dict(alpha=a,pixels=height*256,model_errors=errors,alpha_errors=alpha_errors);(r/'analysis.json').write_text(json.dumps(report,indent=2)+'\n');print(name,report[name],flush=True)

source=(root/'shadow-draw5-half-replayed-input/native-0.rgba16').read_bytes()
prior=(root/'shadow-prefix-isolation/prefix-4-initial-0.bgra').read_bytes()
expected=(root/'shadow-prefix-isolation/prefix-5-initial-0.bgra').read_bytes()
errors=[]
for y in range(128):
 for x in range(218):
  i=y*256+x;alpha=struct.unpack_from('<4e',source,i*8)[3]
  product=h(prior[i*4+3]/255)*h(1-alpha)
  predicted=clamp(h(alpha+(product if args.fast_math else h(product))))
  if predicted!=expected[i*4+3]:errors.append(dict(x=x,y=y,predicted=predicted,native=expected[i*4+3]))
(root/('blend-fast-shadow-reconstruction.json' if args.fast_math else 'blend-shadow-reconstruction.json')).write_text(json.dumps(dict(compared_pixels=218*128,model_errors=errors),indent=2)+'\n')

if args.fast_math:
 curve=root/'shadow-alpha-curve';record=json.loads((curve/'runs.json').read_text());models=[]
 for index,(x,y) in enumerate(record['points']):
  alpha=struct.unpack_from('<4e',source,(y*256+x)*8)[3];factor=h(1-alpha);counts={'separate':0,'fused':0}
  for row in record['runs']:
   raw=(curve/f"dest-{row['destination']:03}.bgra").read_bytes()
   if row['exit'] or hashlib.sha256(raw).hexdigest()!=row['output_sha256']:raise ValueError('alpha curve output provenance')
   actual=raw[(y*256+x)*4+3]
   if actual!=row['alpha'][index]:raise ValueError('alpha curve sample')
   product=h(row['destination']/255)*factor
   counts['separate']+=clamp(h(alpha+h(product)))!=actual
   counts['fused']+=clamp(h(alpha+product))!=actual
  models.append(dict(x=x,y=y,samples=len(record['runs']),model_errors=counts))
 (curve/'model-analysis.json').write_text(json.dumps(models,indent=2)+'\n')
