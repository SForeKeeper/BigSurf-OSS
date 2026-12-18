#!/usr/bin/env python3
"""Build optional SAM wake consumer using pinned MacKernelSDK, never refs scripts.

The developer directory (Xcode or the Command Line Tools) must meet config/toolchain.json (tools/toolchain.py);
its facts go to toolchain.json beside the build."""
import argparse,hashlib,json,os,plistlib,subprocess
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
def load_toolchain():
 """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; config/toolchain.json)."""
 import importlib.util
 spec=importlib.util.spec_from_file_location('bigsurf_toolchain',ROOT/'tools/toolchain.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
 return module
def validate_info(info):
 for key,expected in [('CFBundlePackageType','KEXT'),('CFBundleInfoDictionaryVersion','6.0'),('OSBundleCompatibleVersion','0.1.0')]:
  if info.get(key)!=expected: raise ValueError(key+' must be '+expected)
 for key in ['CFBundleIdentifier','CFBundleExecutable','CFBundleVersion']:
  value=info.get(key)
  if not isinstance(value,str) or not value or '$(' in value or '${' in value:
   raise ValueError(key+' must be a concrete nonempty string')
def main():
 p=argparse.ArgumentParser();p.add_argument('--deps',type=Path,default=ROOT/'build/typecover-deps');p.add_argument('--gpio-source',type=Path,default=ROOT/'drivers/LPSS/GPIO');p.add_argument('--enable-wake',action='store_true',help='Explicitly opt in to experimental GPIO wake arming in the built bundle');p.add_argument('--output',type=Path,required=True);p.add_argument('--developer-dir',help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json');a=p.parse_args()
 if a.output.exists():p.error('output must not exist')
 # Reuse the repository-owned dependency verifier; it checks every extracted file.
 import runpy
 verify=runpy.run_path(str(ROOT/'drivers/TypeCover/build/validation.py'))['verify_tree']
 lock=json.loads((ROOT/'drivers/TypeCover/dependencies.json').read_text())
 dep=next(d for d in lock if d['name']=='MacKernelSDK');archive=a.deps/'MacKernelSDK.tar.gz'
 if hashlib.sha256(archive.read_bytes()).hexdigest()!=dep['sha256']:p.error('SDK archive hash mismatch')
 verify(archive,a.deps/'MacKernelSDK')
 toolchain_module=load_toolchain();env,sdk,toolchain=toolchain_module.require(p,a.developer_dir)
 source=ROOT/'drivers/SAMWake'
 info=plistlib.loads((source/'Info.plist').read_bytes());validate_info(info)
 info['IOKitPersonalities']['Optional SAM wake diagnostic']['BigSurfSAMWakeEnabled']=a.enable_wake
 subprocess.run(['/usr/bin/plutil','-lint',str(source/'Info.plist')],check=True)
 a.output.mkdir(parents=True)
 common=['xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,'-std=gnu++14','-fno-rtti','-mkernel','-fapple-kext','-mno-red-zone','-mcmodel=kernel','-mno-sse','-mno-sse2','-mno-mmx','-msoft-float','-fno-vectorize','-fno-slp-vectorize','-O2','-fvisibility=hidden','-fno-common','-fno-exceptions','-fno-builtin','-fno-asynchronous-unwind-tables','-fno-stack-protector','-nostdlib','-nostdinc','-Wno-deprecated-declarations','-Wno-deprecated-register','-Wno-stdlibcxx-not-found','-DKERNEL','-D_KERNEL','-DBIGSURF_TYPECOVER_CANDIDATE=1','-I',str(a.gpio_source),'-I',str(a.deps/'MacKernelSDK/Headers')]
 objects=[];commands=[]
 for file in [source/'SAMWake.cpp',source/'Module.cpp']:
  obj=a.output/(file.stem+'.o');cmd=common+['-c',str(file),'-o',str(obj)];commands.append(cmd);subprocess.run(cmd,check=True,env=env);objects.append(str(obj))
 contents=a.output/'SAMWake.kext/Contents';(contents/'MacOS').mkdir(parents=True)
 cmd=['xcrun','clang++','-target','x86_64-apple-macos11.0','-nostdlib','-Wl,-kext','-Wl,-static','-Wl,-undefined,dynamic_lookup',*objects,str(a.deps/'MacKernelSDK/Library/x86_64/libkmod.a'),'-o',str(contents/'MacOS/SAMWake')];commands.append(cmd);subprocess.run(cmd,check=True,env=env)
 (contents/'Info.plist').write_bytes(plistlib.dumps(info))
 validation_commands=[['/usr/bin/plutil','-lint',str(contents/'Info.plist')],['xcrun','lipo',str(contents/'MacOS/SAMWake'),'-verify_arch','x86_64']]
 for check in validation_commands: subprocess.run(check,check=True,env=env)
 commands.extend(validation_commands)
 digest=lambda f:hashlib.sha256(f.read_bytes()).hexdigest()
 evidence={'api_headers':{str(f.resolve()):digest(f) for f in [a.gpio_source/'VoodooGPIO.hpp',a.gpio_source/'linuxirq.h',ROOT/'drivers/TypeCover/BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamPower.hpp']},'sdk':dep,'commands':commands,'sources':{str(f.relative_to(ROOT)):digest(f) for f in sorted(source.rglob('*')) if f.is_file()},'binary_sha256':digest(contents/'MacOS/SAMWake'),'candidate_only':True,'wake_opt_in':a.enable_wake}
 (a.output/'build.json').write_text(json.dumps(evidence,indent=2)+'\n')
 toolchain_module.record(a.output,toolchain)
 print(contents.parent)
if __name__=='__main__':main()
