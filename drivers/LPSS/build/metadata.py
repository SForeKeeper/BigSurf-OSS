# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate the GPIO bundle and generate the I2C consumer's Info.plist."""
import plistlib


def validate_info(info):
 for key,expected in [('CFBundlePackageType','KEXT'),('CFBundleInfoDictionaryVersion','6.0'),('OSBundleCompatibleVersion','0.2.0')]:
  if info.get(key)!=expected: raise ValueError(key+' must be '+expected)
 for key in ['CFBundleIdentifier','CFBundleExecutable','CFBundleVersion']:
  value=info.get(key)
  if not isinstance(value,str) or not value or '$(' in value or '${' in value:
   raise ValueError(key+' must be a concrete nonempty string')


def i2c_info(template):
    info = plistlib.loads(template)
    info['OSBundleLibraries'].pop('org.coolstar.VoodooGPIO', None)
    info['OSBundleLibraries']['org.bigsurf.LunarGPIO'] = '0.4.0'
    return plistlib.dumps(info)
