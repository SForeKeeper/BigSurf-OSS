#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Focused regression for the GPIO library's exported ABI metadata."""
import plistlib,runpy
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
metadata=runpy.run_path(str(ROOT/'drivers/LPSS/build/metadata.py'))
validate=metadata['validate_info']
# Literal older-provider fixture verifies the unchanged backward-compatible floor.
valid={'CFBundlePackageType':'KEXT','CFBundleInfoDictionaryVersion':'6.0',
       'CFBundleIdentifier':'org.bigsurf.LunarGPIO','CFBundleExecutable':'LunarGPIO',
       'CFBundleVersion':'0.2.0','OSBundleCompatibleVersion':'0.2.0'}
validate(valid)
for value in [None,'','0.1.0','$(MODULE_VERSION)',0.1]:
 case=valid.copy()
 if value is None:case.pop('OSBundleCompatibleVersion')
 else:case['OSBundleCompatibleVersion']=value
 try:validate(case)
 except ValueError as error:
  assert 'OSBundleCompatibleVersion' in str(error)
 else:raise AssertionError('accepted incompatible or absent ABI floor: '+repr(value))
source=plistlib.loads((ROOT/'drivers/LPSS/GPIO/Info.plist').read_bytes())
validate(source)
consumer=plistlib.loads((ROOT/'drivers/LPSS/I2C/VoodooI2C/Info.plist').read_bytes())
assert consumer['OSBundleLibraries']['org.bigsurf.LunarGPIO']=='0.4.0'
generated=metadata['i2c_info']((ROOT/'drivers/LPSS/I2C/VoodooI2C/Info.plist').read_bytes())
libraries=plistlib.loads(generated)['OSBundleLibraries']
assert libraries['org.bigsurf.LunarGPIO']=='0.4.0'
assert 'org.coolstar.VoodooGPIO' not in libraries
# Existing virtual slots did not move, so older consumers keep their actual minima.
for path,minimum in [('drivers/LPSS/Buttons/Info.plist','0.3.0'),('drivers/SAMWake/Info.plist','0.2.0')]:
 assert plistlib.loads((ROOT/path).read_bytes())['OSBundleLibraries']['org.bigsurf.LunarGPIO']==minimum
assert source['OSBundleCompatibleVersion']=='0.2.0'
assert source['CFBundleVersion']==source['CFBundleShortVersionString']=='0.4.0'
assert '"0.4.0"' in (ROOT/'drivers/LPSS/GPIO/Module.cpp').read_text()
header=(ROOT/'drivers/LPSS/GPIO/VoodooGPIO.hpp').read_text()
assert header.index('setInterruptTypeForPin')<header.index('setWakeEnabledForPin')<header.index('readInputForPin')<header.index('registerSurfaceTouchInterrupt')
for copy in (ROOT/'drivers').rglob('VoodooGPIO.hpp'):
 assert copy.read_text().replace('__attribute__((visibility("default"))) ','')==header.replace('__attribute__((visibility("default"))) ','')
print('PASS GPIO ABI metadata: appended 0.4.0 direct-IRQ API, identical header copies, I2C minimum/build metadata, preserved Buttons/SAMWake minima and 0.2.0 compatible floor')
