#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and execute the exact kernel register logic against a W1C mock."""
import argparse,hashlib,json,subprocess
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser();p.add_argument('--output',type=Path,required=True);a=p.parse_args()
if a.output.exists():p.error('output must not exist')
a.output.mkdir(parents=True)
source=ROOT/'drivers/LPSS/GPIO';binary=a.output/'register-tests'
command=['xcrun','clang++','-std=c++14','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',str(source/'RegisterTests.cpp'),'-o',str(binary)]
subprocess.run(command,check=True);result=subprocess.run([str(binary)],check=True,text=True,capture_output=True)
print(result.stdout,end='')
lifecycle=a.output/'lifecycle-tests'
lifecycle_command=['xcrun','clang++','-std=c++14','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',str(source/'LifecycleTests.cpp'),'-o',str(lifecycle)]
subprocess.run(lifecycle_command,check=True)
lifecycle_result=subprocess.run([str(lifecycle)],check=True,text=True,capture_output=True)
print(lifecycle_result.stdout,end='')
power=a.output/'power-tests'
power_command=['xcrun','clang++','-std=c++14','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g',str(source/'PowerTests.cpp'),'-o',str(power)]
subprocess.run(power_command,check=True)
power_result=subprocess.run([str(power)],check=True,text=True,capture_output=True)
print(power_result.stdout,end='')
# Structural guards verify placement in kernel source; they are NOT runtime tests.
kernel=(source/'BigSurfGPIO.cpp').read_text()
stop=kernel.split('void BigSurfGPIO::stop(',1)[1].split('IOReturn BigSurfGPIO::registerInterrupt',1)[0]
assert 'IORecursiveLockFree' not in stop and 'workLoop->release' not in stop
for name in ['registerInterrupt','setInterruptTypeForPin','getInterruptType','enableInterrupt','disableInterrupt']:
 body=kernel.split('IOReturn BigSurfGPIO::'+name+'(',1)[1].split('\n}',1)[0]
 assert body.index('IORecursiveLockLock(lock)')<body.index('if(!controllerIsAwake)')
 assert 'kIOReturnNotReady' in body
unregister=kernel.split('IOReturn BigSurfGPIO::unregisterInterrupt(',1)[1].split('\n}',1)[0]
assert 'clients[pin]={}' in unregister and 'if(!controllerIsAwake)' not in unregister
assert 'if(!c.enabled) c.target=nullptr;' in kernel
assert 'direct.pending)&&regs.configure' in kernel
assert 'registerSurfaceTouchInterrupt' in kernel and 'direct.pending&&direct.released' in kernel
assert 'restoreSurfaceTouch()' in stop and 'BigSurfGPIOOriginalRestoreUnresolved' in stop
assert 'direct.pending' in unregister and 'restoreSurfaceTouch()' in unregister
assert 'if(!regs.restore(int(p),c.saved))' in kernel
assert 'if(!regs.accessible())' in kernel and 'if(!access.accessible())' in kernel
resume=kernel.split('} else if(state&&!controllerIsAwake)',1)[1].split('IOReturn BigSurfGPIO::restoreSurfaceTouch',1)[0]
assert resume.index('if(!regs.accessible())')<resume.index('regs.quiesce(g)')<resume.index('direct.pending&&direct.released')<resume.index('regs.resumeDirect(')<resume.index('if(!regs.restore(int(p),c.saved))')
header=(source/'VoodooGPIO.hpp').read_text()
copy=(ROOT/'drivers/LPSS/I2C/Dependencies/VoodooGPIO/VoodooGPIO/VoodooGPIO.hpp').read_text()
assert header.replace('__attribute__((visibility("default"))) ','')==copy and header.index('setInterruptTypeForPin')<header.index('setWakeEnabledForPin')
print('PASS source STRUCTURE: lifetime-stable lock, under-lock awake checks, dispatch enabled recheck')
(a.output/'tests.json').write_text(json.dumps({'command':command,'stdout':result.stdout,'verdict':'PASS','lifecycle_model_command':lifecycle_command,'lifecycle_model_stdout':lifecycle_result.stdout,'power_model_command':power_command,'power_model_stdout':power_result.stdout,'structural_checks':'PASS (not runtime)' ,'sources':{f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [source/'LunarRegisters.hpp',source/'SurfaceTouchRoute.hpp',source/'RegisterTests.cpp',source/'LifecycleTests.cpp',source/'PowerTests.cpp',source/'BigSurfGPIO.cpp']}},indent=2)+'\n')
