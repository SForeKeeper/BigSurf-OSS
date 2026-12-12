#!/usr/bin/env python3
"""Structural contract checks; no system-wake or GPIO hardware claims."""
from pathlib import Path
import plistlib
import subprocess
import tempfile
import os
if not __debug__:
    raise SystemExit('host checks require Python assertions')
os.environ['UBSAN_OPTIONS'] = 'halt_on_error=1'
os.environ['ASAN_OPTIONS'] = 'halt_on_error=1'
root = Path(__file__).resolve().parents[1]
info = plistlib.loads((root/'drivers/SAMWake/Info.plist').read_bytes())
policy = info['IOKitPersonalities']['Optional SAM wake diagnostic']
assert policy['BigSurfSAMWakeEnabled'] is False
assert policy['IOProviderClass'] == 'SurfaceSerialHubDriver'
assert info['OSBundleLibraries']['org.bigsurf.LunarGPIO'] == '0.2.0'
assert info['OSBundleLibraries']['org.bigsurf.TypeCoverSAM'] == '0.2.0'
assert info['OSBundleLibraries']['com.apple.kpi.private'] == '16.7'
source = (root/'drivers/SAMWake/SAMWake.cpp').read_text()
assert 'source->isEqualTo("\\\\_SB.GPI5")' in source
assert 'setInterruptTypeForPin(40, IRQ_TYPE_EDGE_RISING)' in source
assert 'gIOMatchedNotification' in source and 'gIOTerminatedNotification' in source
assert 'getMatchingServices' not in source
assert 'thread_call_enter_delayed(self->binding_call' in source
assert 'binding_epoch.accepts(token)' in source
stop = source.split('void stop(IOService *provider)',1)[1].split('void free()',1)[0]
assert stop.index('match_notifier->remove()') < stop.index('thread_call_cancel_wait(binding_call)')
assert 'binding_epoch.stop()' in stop
assert 'SAMWakePlatformWakeQualified", false' in source
assert 'next->registerInterestedDriver(self)' in source
binding = source.split('static void bindingCall(',1)[1].split('static void powerCall(',1)[0]
registration = binding.index('next->registerInterestedDriver(self)')
assert binding.index('self->recovery.beginBinding()') < registration
assert registration < binding.index('self->recovery.finishBinding(recoveryBinding)')
assert binding.index('self->recovery.finishBinding(recoveryBinding)') < binding.index('if (self->recovery.admitted())')
assert 'recovery.request()' not in binding[registration:]
assert 'hub->prepareForGPIOPowerOff()' in source
assert 'recovery.request()' in source
assert 'bool on = self->recovery.admitted()' in source
assert 'self->recovery.admitted() && self->gpio' in source
assert 'recovery.unbind()' in source
assert 'self->recovery.complete(token)' in source
assert 'bool handled = on && self->hub->recoverFromGPIOPowerOn()' in source
assert 'if (previousAck)' in source
assert 'ack->acknowledgePowerChange(self)' in source
assert 'rootDomain' not in source and 'waitForService' not in source
assert 'SAMWakePreparationCanVetoSuspend", false' in source
assert 'SAMWakePreparationSucceeded", status == kIOReturnSuccess' in source
assert 'BigSurfSAM::armWake<IOReturn>' in source and 'request->allowArm' in source
hub = (root/'drivers/TypeCover/BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SurfaceSerialHubDriver.cpp').read_text()
resume = hub.split('bool SurfaceSerialHubDriver::restoreLink()',1)[1].split('bool SurfaceSerialHubDriver::publishNubs()',1)[0]
assert resume.index('requestConnect') < resume.index('kBigSurfSAMMessageDisarmWake') < resume.index('SSH_CID_SAM_D0_ENTRY') < resume.index('SSH_CID_SAM_DISPLAY_ON')
print('PASS: optional SAMWake policy, exact source/pin, rising trigger, PM ordering (structural only)')

with tempfile.TemporaryDirectory(prefix='sam-wake-', dir='/tmp') as temporary:
    tests = {name: root/('drivers/SAMWake/tests/'+name+'_test.cpp')
             for name in ('resource', 'binding', 'power_reconciliation')}
    tests['sam_power_policy'] = root/'drivers/TypeCover/tests/sam/power_policy_test.cpp'
    for name, test in tests.items():
        binary = str(Path(temporary)/(name+'-test'))
        subprocess.run(['c++','-std=c++14','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(test),'-o',binary],check=True)
        subprocess.run([binary],check=True)
        print('PASS:',test.relative_to(root),flush=True)
