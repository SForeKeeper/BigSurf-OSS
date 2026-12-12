#!/usr/bin/env python3
"""Compile and run portable SSAM wire/client tests with ASan and UBSan."""
from pathlib import Path
import subprocess
import tempfile
import os
os.environ["TMPDIR"] = "/tmp"
if not __debug__:
    raise SystemExit('host checks require Python assertions')
os.environ['UBSAN_OPTIONS'] = 'halt_on_error=1'
os.environ['ASAN_OPTIONS'] = 'halt_on_error=1'
ROOT = Path(__file__).resolve().parent.parent
with tempfile.TemporaryDirectory(prefix='bigsurf-sam-tests-') as directory:
    for name in ('PostureTests', 'TelemetryTests', 'PowerTests', 'LowPowerPolicyTests', 'CallbackHandoffTests', 'SMCTests', 'RepublishTests', 'RefreshTests', 'ChargeLimitTests'):
        binary = Path(directory)/name
        subprocess.run(['c++','-std=c++14','-Wall','-Wextra','-Werror',
            '-fsanitize=address,undefined','-fno-omit-frame-pointer',str(ROOT/f'drivers/SAMClients/tests/{name}.cpp'),'-o',str(binary)],check=True)
        subprocess.run([str(binary)],check=True)
        print('PASS:',name,flush=True)

# Static lifecycle regression checks complement the portable executable. These
# verify source ordering only; IOKit scheduling/unload requires a target test.
source = (ROOT/'drivers/SAMClients/SAMTelemetry.cpp').read_text()
callback = source.split('void SAMTelemetry::eventReceived(',1)[1].split('void SAMTelemetry::invalidate(',1)[0]
assert 'signalInvalidation()' in callback
assert 'setTimeout' not in callback and 'runAction' not in callback and 'getResponse' not in callback
cleanup = source.split('void SAMTelemetry::cleanup()',1)[1]
assert cleanup.index('callbacks.close()') < cleanup.index('runAction(shutDown)') < cleanup.index('unregisterEvent') < cleanup.index('callbacks.drained()') < cleanup.index('events->release()') < cleanup.index('timer->release()')
signal = source.split('void SAMTelemetry::signalInvalidation()', 1)[1].split('void SAMTelemetry::publishUnavailable()', 1)[0]
assert signal.index('callbacks.enter()') < signal.index('interruptOccurred') < signal.index('callbacks.leave()')
assert 'runAction' not in signal and 'setTimeout' not in signal
message = source.split('IOReturn SAMTelemetry::message(', 1)[1].split('void SAMTelemetry::signalInvalidation()', 1)[0]
assert 'signalInvalidation()' in message and 'events->' not in message and 'runAction' not in message
assert source.index('powerSource->registerService()') < source.index('gate->runAction(begin)')
begin = source.split('IOReturn SAMTelemetry::begin(', 1)[1].split('IOReturn SAMTelemetry::shutDown(', 1)[0]
assert begin.index('callbacks.open()') < begin.index('setTimeoutMS')
assert 'gate->runAction(begin)' in source
assert 'timer->setTimeoutMS(30000)' in source.split('void SAMTelemetry::refresh(UInt32 reads)',1)[1].split('BigSurfSAM::collect',1)[0]
print('PASS: static callback/gate separation, initial timer serialization, close/drain/unsubscribe/callback-drain/release ordering')

# PSR exposes ONLINE only. Do not turn inactive charging into a fabricated
# adapter-capability false (including the full/firmware-charge-limit fixtures).
power_source = (ROOT/'drivers/SAMClients/SAMPowerSource.cpp').read_text()
assert 'setExternalConnected(p.external)' in power_source
assert 'setExternalChargeCapable(' not in power_source
print('PASS: adapter capability remains unspecified independently of active charging')

# XNU setPSProperty ignores null and updateStatus only copies existing keys.
# Recovery must remove both stores and force notification even if all other
# setter values compare equal. This structural check covers the IOKit boundary.
recovery = power_source.split('if (p.valid) {', 1)[1].split('} else {', 1)[0]
assert 'properties->getObject(errorConditionKey) || getProperty(errorConditionKey)' in recovery
assert recovery.index('properties->removeObject(errorConditionKey)') < recovery.index('removeProperty(errorConditionKey)') < recovery.index('settingsChangedSinceUpdate = true')
assert power_source.index('removeProperty(errorConditionKey)') < power_source.index('updateStatus();')
assert 'setErrorCondition(nullptr)' not in power_source
assert 'setErrorCondition(value)' not in power_source
assert 'setErrorCondition(const_cast<OSSymbol *>(error))' in power_source
print('PASS: valid recovery removes internal and registry error before notifying; invalid data retains nonempty error')

assert 'started != __sync_fetch_and_add(&epoch, 0)' in source
assert source.index('started != __sync_fetch_and_add(&epoch, 0)') < source.index('powerSource->publish(applied.published)')
assert 'submitCommand(' not in source
assert 'FanProfileACKConfirmed' in source and 'FanProfileReadbackAvailable' in source
print('PASS: epoch discard before publication; profile requests use ACK completion')

# The independent resume source must survive unrelated ordinary invalidations,
# but be cancelled for both quiescence and teardown. These are adapter structure
# checks, not proof of kernel timer delivery on a physical resume.
invalidate = source.split('void SAMTelemetry::invalidate(',1)[1].split('void SAMTelemetry::tick(',1)[0]
unavailable = source.split('void SAMTelemetry::publishUnavailable()',1)[1].split('void SAMTelemetry::eventReceived(',1)[0]
shutdown = source.split('IOReturn SAMTelemetry::shutDown(',1)[1].split('void SAMTelemetry::cleanup()',1)[0]
assert 'type == kBigSurfSAMMessageReady)' in message and '&postureRecheck' in message
assert 'setTimeout' not in message
assert 'self->eventTimer->setTimeoutMS(1)' in invalidate
assert 'eventTimer->cancelTimeout()' in unavailable and 'eventTimer->cancelTimeout()' in shutdown
assert cleanup.index('callbacks.drained()') < cleanup.index('eventTimer->release()')
assert '__sync_lock_test_and_set(&self->acRecheck, 0)' in invalidate and 'acRecheckTimer->setTimeoutMS(5000)' in invalidate
assert '__sync_lock_test_and_set(&self->postureRecheck, 0)' in invalidate
assert 'self->postureEnabled' in invalidate and 'postureRecheckTimer->setTimeoutMS(BigSurfSAM::PostureSettleDelayMs)' in invalidate
assert 'postureSettle.cancel()' in unavailable
assert 'acRecheckTimer->cancelTimeout()' in unavailable
assert 'postureRecheckTimer->cancelTimeout()' in unavailable
assert 'acRecheckTimer->cancelTimeout()' in shutdown
assert 'postureRecheckTimer->cancelTimeout()' in shutdown
assert cleanup.index('callbacks.drained()') < cleanup.index('acRecheckTimer->release()')
assert cleanup.index('callbacks.drained()') < cleanup.index('postureRecheckTimer->release()')
print('PASS structure: immediate plus independent 5s AC and 2s ready recheck timers, posture-disable guard, quiesce/stop cancellation and teardown drain')
