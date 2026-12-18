#!/usr/bin/env python3
"""Build the owned offline I2C candidate; no reference code or upstream scripts run.

The developer directory (Xcode or the Command Line Tools) must meet config/toolchain.json (tools/toolchain.py);
its facts go to toolchain.json beside the build."""
import argparse,hashlib,json,os,plistlib,subprocess,runpy
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
def load_toolchain():
 """tools/toolchain.py, the shared kext toolchain profile (Repo R2, #828; config/toolchain.json)."""
 import importlib.util
 spec=importlib.util.spec_from_file_location('bigsurf_toolchain',ROOT/'tools/toolchain.py');module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
 return module
def main():
 p=argparse.ArgumentParser();p.add_argument('--deps',type=Path,required=True);p.add_argument('--output',type=Path,required=True);p.add_argument('--developer-dir',help='developer directory, full Xcode or the Command Line Tools (default: xcode-select -p); it must meet config/toolchain.json');a=p.parse_args()
 source=ROOT/'drivers/LPSS/I2C';out=a.output.resolve()
 if out.exists():p.error('output must not exist')
 deps=a.deps.resolve()
 validation_path=ROOT/'drivers/TypeCover/build/validation.py'
 lock_path=ROOT/'drivers/TypeCover/dependencies.json'
 validation=runpy.run_path(str(validation_path))
 dependency=next(item for item in json.loads(lock_path.read_text()) if item['name']=='MacKernelSDK')
 archive=deps/'MacKernelSDK.tar.gz'
 def digest(path):return hashlib.sha256(path.read_bytes()).hexdigest()
 if not archive.is_file() or digest(archive)!=dependency['sha256']:p.error('MacKernelSDK pinned archive mismatch')
 validation['verify_tree'](archive,deps/'MacKernelSDK')
 def snapshot():
  result={}
  for base,label in ((source,'source'),(deps/'MacKernelSDK','MacKernelSDK')):
   for f in sorted(base.rglob('*')):
    if f.is_file():result[label+'/'+str(f.relative_to(base))]=digest(f)
  for f in (Path(__file__).resolve(),ROOT/'tools/test-lpss-i2c.py',ROOT/'tools/test-lpss-hid-probe.py',ROOT/'drivers/LPSS/GPIO/SurfaceTouchRoute.hpp',validation_path,lock_path):result[str(f.relative_to(ROOT))]=digest(f)
  result['MacKernelSDK.tar.gz']=digest(archive)
  return result
 inputs=snapshot()
 toolchain_module=load_toolchain();env,sdk,toolchain=toolchain_module.require(p,a.developer_dir)
 out.mkdir(parents=True)
 flags=['xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,'-std=gnu++14','-fno-rtti','-mkernel','-fapple-kext','-mno-red-zone','-mcmodel=kernel','-mno-sse','-mno-sse2','-mno-mmx','-msoft-float','-O2','-fvisibility=hidden','-fno-common','-fno-exceptions','-fno-builtin','-fno-asynchronous-unwind-tables','-fno-stack-protector','-nostdlib','-nostdinc','-Wno-deprecated-declarations','-Wno-deprecated-register','-Wno-stdlibcxx-not-found','-DKERNEL','-D_KERNEL','-I',str(a.deps/'MacKernelSDK/Headers')]
 objects=[]
 for n,f in enumerate(sorted(source.rglob('*.cpp'))):
  obj=out/(str(n)+'.o');subprocess.run(flags+['-c',str(f),'-o',str(obj)],env=env,check=True);objects.append(str(obj))
 contents=out/'VoodooI2C.kext/Contents';(contents/'MacOS').mkdir(parents=True,exist_ok=True)
 subprocess.run(['xcrun','clang++','-target','x86_64-apple-macos11.0','-isysroot',sdk,'-nostdlib','-Wl,-kext','-Wl,-static','-Wl,-undefined,dynamic_lookup',*objects,str(a.deps/'MacKernelSDK/Library/x86_64/libkmod.a'),'-o',str(contents/'MacOS/VoodooI2C')],env=env,check=True)
 info=plistlib.loads((source/'VoodooI2C/Info.plist').read_bytes());info['OSBundleLibraries'].pop('org.coolstar.VoodooGPIO',None);info['OSBundleLibraries']['org.bigsurf.LunarGPIO']='0.4.0';(contents/'Info.plist').write_bytes(plistlib.dumps(info))
 binary=contents/'MacOS/VoodooI2C'
 subprocess.run(['/usr/bin/lipo',str(binary),'-verify_arch','x86_64'],check=True,env=env)
 subprocess.run(['/usr/bin/plutil','-lint',str(contents/'Info.plist')],check=True,env=env)
 if info['CFBundlePackageType']!='KEXT' or info['CFBundleInfoDictionaryVersion']!='6.0':raise SystemExit('invalid CF bundle metadata')
 if any('$(' in str(value) for value in info.values()):raise SystemExit('unexpanded bundle metadata')
 strings=subprocess.check_output(['/usr/bin/strings',str(binary)],text=True,env=env)
 if info['CFBundleIdentifier'] not in strings.splitlines():raise SystemExit('kmod identity mismatch')
 imports=subprocess.check_output(['/usr/bin/nm','-u',str(binary)],text=True,env=env)
 (out/'imports.txt').write_text(imports)
 compiler=subprocess.check_output(['xcrun','clang++','--version'],text=True,env=env)
 if snapshot()!=inputs:raise SystemExit('build inputs changed during build; discard output')
 validation['verify_tree'](archive,deps/'MacKernelSDK')
 (out/'build-evidence.json').write_text(json.dumps({'inputs':inputs,'dependency':dependency,'archive_sha256':digest(archive),'sdk':sdk,'compiler':compiler,'kernel_sdk':str(deps/'MacKernelSDK'),'plist_sha256':digest(contents/'Info.plist'),'objects':objects,'binary_sha256':hashlib.sha256((contents/'MacOS/VoodooI2C').read_bytes()).hexdigest()},indent=2)+'\n')
 toolchain_module.record(out,toolchain)
 print('PASS: compiled and linked',len(objects),'owned translation units')
if __name__=='__main__':main()
