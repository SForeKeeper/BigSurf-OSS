#!/usr/bin/env python3
"""Prepare a byte-verified D3.7 Metal probe kit for the guarded D2 transport."""
import argparse, hashlib, json, os, plistlib, re, shutil, subprocess
from pathlib import Path

TOOL='userspace/BigSurfMetal/probe/prepare-kit.py'
APPS={'BigSurfMetalProbe.app':'org.bigsurf.MetalProbe', 'BigSurfMetalProbeSandbox.app':'org.bigsurf.MetalProbeSandbox', 'BigSurfMetalDiscovery.app':'org.bigsurf.MetalDiscovery', 'BigSurfMetalDiscoverySandbox.app':'org.bigsurf.MetalDiscoverySandbox'}

def sha(p): return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def tree(root):
 out={}
 for p in sorted(root.rglob('*')):
  if p.is_symlink(): raise ValueError(f'symlink in kit: {p}')
  if p.is_file(): out[p.relative_to(root).as_posix()]=sha(p)
 return out

def prepare(build,output):
 build,output=Path(build).resolve(),Path(output).resolve()
 if output.exists() or output==build or output.is_relative_to(build) or build.is_relative_to(output): raise ValueError('output must be new and separate from build')
 if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}',output.name): raise ValueError('invalid kit id')
 record_path=build/'build.json'; record=json.loads(record_path.read_text())
 if record.get('pass') is not True or not record.get('kit_sha256') or not isinstance(record.get('files'),dict): raise ValueError('D3.7 build must have passed')
 current=tree(build)
 current.pop('build.json',None)
 if current!=record['files']: raise ValueError('D3.7 build artifacts differ from build record')
 for app,ident in APPS.items():
  path=build/app; info=plistlib.loads((path/'Contents/Info.plist').read_bytes())
  if info.get('CFBundleIdentifier')!=ident or info.get('CFBundleExecutable')!='bsmtl-probe': raise ValueError(f'{app}: unexpected identity')
  verify=subprocess.run(['codesign','--verify','--strict','--deep',str(path)],capture_output=True,text=True)
  if verify.returncode: raise ValueError(f'{app}: invalid signature: {verify.stderr}')
  out=subprocess.run(['codesign','-d','--entitlements','-','--xml',str(path)],capture_output=True,check=True)
  ent=plistlib.loads(out.stdout); expected={} if 'Discovery' in app else {'com.apple.security.cs.disable-library-validation':True}
  if app.endswith('Sandbox.app'): expected['com.apple.security.app-sandbox']=True
  if ent!=expected or any(type(v) is not bool for v in ent.values()): raise ValueError(f'{app}: unexpected entitlements')
 output.mkdir(parents=True)
 for app in APPS: shutil.copytree(build/app,output/app)
 files=tree(output)
 for app in APPS:
  expected={k:v for k,v in record['files'].items() if k.startswith(app+'/')}
  if {k:v for k,v in files.items() if k.startswith(app+'/')}!=expected: raise ValueError(f'{app}: copy changed')
 meta={'schema':1,'tool':TOOL,'kind':'bigsurf-metal-probe','id':output.name,'files':files,
       'source_build_sha256':sha(record_path),'d36_build_sha256':record['kit_sha256'],'apps':APPS}
 (output/'kit.json').write_text(json.dumps(meta,indent=2)+'\n')
 return meta

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--build',type=Path,required=True);p.add_argument('--output',type=Path,required=True);a=p.parse_args()
 try: result=prepare(a.build,a.output)
 except (OSError,ValueError,subprocess.CalledProcessError) as e: raise SystemExit(str(e))
 print(json.dumps({'kit':str(a.output),'id':result['id'],'files':len(result['files'])}))
if __name__=='__main__': main()
