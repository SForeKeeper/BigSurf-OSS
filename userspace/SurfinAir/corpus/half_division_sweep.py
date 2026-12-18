"""Generate exhaustive positive half significand division cases and native results."""
import argparse,array,json,shutil,subprocess,sys
from pathlib import Path
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--corpus',type=Path,required=True)
parser.add_argument('--output',type=Path,required=True)
args=parser.parse_args();corpus=args.corpus.resolve();out=args.output.resolve()
out.mkdir();(out/'outputs').mkdir();assert sys.byteorder=='little'
shutil.copyfile(corpus/'air/semantics.air',out/'semantics.air');shutil.copyfile(corpus/'libraries/semantics.metallib',out/'semantics.metallib')
cases=[]
def nearest(n,d):
 q,r=divmod(n,d);return q+(2*r>d or (2*r==d and q%2))
for mode in ('normal','normal-subnormal','underflow'):
 inputs=array.array('f');expected=array.array('f')
 for a in range(1024,2048):
  for b in range(1024,2048):
   if mode=='normal':
    scale=1024 if a>=b else 2048;inputs.extend((a/1024,b/1024));expected.append(nearest(scale*a,b)/scale)
   elif mode=='normal-subnormal':inputs.extend((a*2**-24,b/1024));expected.append(nearest(1024*a,b)*2**-24)
   else:inputs.extend((a*2**-24,b));expected.append(nearest(a,b)*2**-24)
 (out/(mode+'-input.bin')).write_bytes(inputs.tobytes());(out/(mode+'-expected.bin')).write_bytes(expected.tobytes());(out/(mode+'-initial.bin')).write_bytes(bytes(len(expected)*4))
 case=dict(id=mode,kind='compute',library='semantics.metallib',entry='half_division_boundary',entry_air='semantics.air',constants={},threads=len(expected),group=64,output_slot=1,expected=mode+'-expected.bin',buffers=[dict(slot=0,input=mode+'-input.bin'),dict(slot=1,input=mode+'-initial.bin')]);cases.append(case);(out/(mode+'.json')).write_text(json.dumps(case,indent=2))
(out/'cases.json').write_text(json.dumps(dict(cases=cases),indent=2));subprocess.run([str(corpus/'native'),str(out)],check=True,capture_output=True)
