#!/usr/bin/env python3
"""Assemble the D3.7 headless probe and no-exception signed app variants."""
import argparse, hashlib, json, os, plistlib, shutil, subprocess
from pathlib import Path
HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[2]
ORACLE=ROOT/'userspace/BigSurfXe/vk'

def sha(p): return hashlib.sha256(Path(p).read_bytes()).hexdigest()
def main():
 p=argparse.ArgumentParser(description=__doc__); p.add_argument('--kit',type=Path,required=True); p.add_argument('--metal-bin',type=Path,required=True); p.add_argument('--output',type=Path,required=True); a=p.parse_args()
 kit=a.kit.resolve(); out=a.output.resolve(); metal=a.metal_bin.resolve()
 if out.exists() or out.is_relative_to(kit) or out.is_relative_to(HERE): raise SystemExit('output must be new and outside inputs')
 manifest=json.loads((kit/'build.json').read_text());
 if manifest.get('pass') is not True: raise SystemExit('D3.6 build did not pass')
 for name,h in manifest['files'].items():
  if sha(kit/name)!=h: raise SystemExit('D3.6 artifact changed: '+name)
 out.mkdir(parents=True); isolated=out/'home'; isolated.mkdir(); env=dict(os.environ,HOME=str(isolated),TMPDIR='/private/tmp',DEVELOPER_DIR='/Applications/Xcode.app/Contents/Developer'); commands=[]
 def run(args):
  args=[str(x) for x in args]; commands.append({'argv':args}); r=subprocess.run(args,env=env,capture_output=True,text=True)
  if Path(args[0]).name=='translate': commands[-1]['stderr']=r.stderr
  if r.returncode: raise RuntimeError(f'{args[0]} exit {r.returncode}: {r.stderr[-4000:]}')
  return r.stdout
 air=out/'probe.air'; metallib=out/'probe.metallib'
 run([metal/'metal','-mmacosx-version-min=14.4','-c',HERE/'probe.metal','-o',air]); run([metal/'metallib',air,'-o',metallib])
 exe=out/'bsmtl-probe'; trans=out/'translate'
 run(['xcrun','clang','-target','x86_64-apple-macos14.4','-fobjc-arc','-O2',HERE/'probe.m',ORACLE/'bsxe_vk_oracle.c',ORACLE/'bsxe_sha256.c','-framework','Foundation','-framework','Metal','-framework','IOKit','-o',exe])
 run(['xcrun','clang','-target','x86_64-apple-macos14.4','-fobjc-arc','-O2',HERE/'translate.m','-framework','Foundation','-o',trans])
 records={}
 for name,sandbox,normal in [('BigSurfMetalProbe.app',False,False),('BigSurfMetalProbeSandbox.app',True,False),('BigSurfMetalDiscovery.app',False,True),('BigSurfMetalDiscoverySandbox.app',True,True)]:
  app=out/name; contents=app/'Contents'; mac=contents/'MacOS'; resources=contents/'Resources'; fw=contents/'Frameworks'; mac.mkdir(parents=True); resources.mkdir(); fw.mkdir()
  ident='org.bigsurf.Metal'+('Discovery' if normal else 'Probe')+('Sandbox' if sandbox else '')
  (contents/'Info.plist').write_bytes(plistlib.dumps({'CFBundleIdentifier':ident,'CFBundleExecutable':'bsmtl-probe','CFBundleName':'BigSurfMetalProbe','CFBundlePackageType':'APPL','CFBundleVersion':'1','LSMinimumSystemVersion':'14.4'}))
  shutil.copy2(exe,mac/'bsmtl-probe'); shutil.copyfile(metallib,resources/'probe.metallib'); shutil.copytree(kit/'BigSurfMTLDriver.bundle',fw/'BigSurfMTLDriver.bundle')
  pm=fw/'BigSurfMTLDriver.bundle/Contents/MacOS'
  for f in (pm/'libdrm.2.dylib',pm/'libvulkan_intel.dylib',pm/'libnvmtl_translate.dylib',*[pm/'bigsurf-shaderfill']*(pm/'bigsurf-shaderfill').exists(),pm/'BigSurfMTLDriver'):
   run(['codesign','--force','--sign','-',f])
  run(['codesign','--force','--sign','-',fw/'BigSurfMTLDriver.bundle'])
  ent={} if normal else {'com.apple.security.cs.disable-library-validation':True}
  if sandbox: ent['com.apple.security.app-sandbox']=True
  entfile=out/(name+'.entitlements.plist'); entfile.write_bytes(plistlib.dumps(ent))
  run(['codesign','--force','--sign','-','--options','runtime','--entitlements',entfile,app]); run(['codesign','--verify','--strict','--deep',app])
  observed=plistlib.loads(run(['codesign','-d','--entitlements','-','--xml',app]).encode());
  if observed!=ent: raise RuntimeError('entitlements differ for '+name)
  records[name]={'bundle_id':ident,'entitlements':observed}
 spv=out/'spirv';spv.mkdir(); pm=out/'BigSurfMetalProbe.app/Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS'
 translation=run([trans,pm/'BigSurfMTLDriver',pm/'libnvmtl_translate.dylib',metallib,spv]);
 cache_lines=[json.loads(line.removeprefix('bsmtl-cache: ')) for line in commands[-1]['stderr'].splitlines() if line.startswith('bsmtl-cache: ')]
 if len(cache_lines)!=2 or cache_lines[0]['stage']!='initial' or cache_lines[0]['entries']!=0 or cache_lines[0]['spv_entries']!=0 or cache_lines[1]['stage']!='translated' or cache_lines[1]['air_text_files']<1 or cache_lines[0]['air_cache']!=cache_lines[1]['air_cache']:
  raise RuntimeError('fresh AIR cache / reader-use evidence missing')
 rows=[json.loads(line) for line in translation.splitlines()]
 if len(rows)!=4 or rows[0].get('reader')!='/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib' or len(rows[0].get('uuid',''))!=32 or rows[0].get('symbols')!=10:
  raise RuntimeError('system AIR reader identity is incomplete')
 if {(r.get('function'),r.get('stage')) for r in rows[1:]}!={('bs_fill','kernel'),('bs_vertex','vertex'),('bs_fragment','fragment')}:
  raise RuntimeError('AIR translation function/stage set differs')
 for n in ('bs_fill','bs_vertex','bs_fragment'): run(['/opt/homebrew/opt/spirv-tools/bin/spirv-val','--target-env','vulkan1.2',spv/(n+'.spv')])
 shutil.rmtree(isolated)
 record={'pass':True,'kit_sha256':sha(kit/'build.json'),'metal_version':run([metal/'metal','--version']),'metal_sha256':sha(metal/'metal'), 'metal_frontend_sha256':sha(metal.parent/'metal/32023/bin/metal'), 'metallib_tool_sha256':sha(metal/'metallib'),'translation':rows,'cache_evidence':cache_lines,'spirv_val_version':run(['/opt/homebrew/opt/spirv-tools/bin/spirv-val','--version']),'spirv_val_sha256':sha('/opt/homebrew/opt/spirv-tools/bin/spirv-val'),'source_hashes':{str(x.relative_to(ROOT)):sha(x) for x in (HERE/'probe.m',HERE/'probe.metal',HERE/'translate.m',HERE/'cache_env.h',HERE/'build.py',ORACLE/'bsxe_vk_oracle.c',ORACLE/'bsxe_vk_oracle.h',ORACLE/'bsxe_sha256.c',ORACLE/'bsxe_sha256.h')},'commands':commands,'apps':records,'files':{str(x.relative_to(out)):sha(x) for x in sorted(out.rglob('*')) if x.is_file()}}
 (out/'build.json').write_text(json.dumps(record,indent=2)+'\n')
if __name__=='__main__': main()
