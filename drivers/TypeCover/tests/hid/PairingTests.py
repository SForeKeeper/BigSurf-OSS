"""Exercise the production pairing identity helper and guard optional wiring.

The helper is extracted unchanged to compile without IOKit; this does not test
IOKit publication or claim wireless/pairing behavior on a Surface.
"""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
hid = root / 'BigSurfaceHIDDriver/BigSurfaceHIDDriver'
source = (hid / 'SurfaceHIDDevice.cpp').read_text()
helper = source.split('static bool pairingDescriptorIdentity', 1)[1].split('bool SurfaceHIDDevice::attach', 1)[0]
helper = 'static bool pairingDescriptorIdentity' + helper
fixture = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include "InputReportLayout.hpp"
using UInt8 = uint8_t;
using UInt32 = uint32_t;
HELPER
int main() {
    // Vendor control-only endpoint: publication must not require input reports.
    const UInt8 feature[] = {0x06,0xf4,0xff,0x09,1,0xa1,1,0x85,6,
                             0x75,8,0x95,16,0xb1,2,0xc0};
    TypeCover::InputReportLayout layout;
    assert(pairingDescriptorIdentity(feature, sizeof(feature)));
    assert(layout.parse(feature, sizeof(feature), false));
    assert(!layout.capacity());
    assert(!layout.parse(feature, sizeof(feature)));
    UInt8 input[sizeof(feature)];
    for (size_t i=0; i<sizeof(feature); ++i) input[i]=feature[i];
    input[13]=0x81;
    assert(pairingDescriptorIdentity(input, sizeof(input)));
    assert(layout.parse(input, sizeof(input), false));
    UInt8 packet[17] = {6};
    assert(layout.accepts(packet, sizeof(packet)));
    packet[0]=7;
    assert(!layout.accepts(packet, sizeof(packet)));
    packet[0]=6;
    assert(!layout.accepts(packet, sizeof(packet)-1));
    input[1]=0;
    assert(!pairingDescriptorIdentity(input, sizeof(input))); // wrong page
    assert(!pairingDescriptorIdentity(feature, sizeof(feature)-1)); // unclosed
    assert(!pairingDescriptorIdentity(feature, 2)); // truncated item
    assert(!pairingDescriptorIdentity(nullptr, sizeof(feature)));
    const UInt8 underflow[] = {0xc0};
    assert(!pairingDescriptorIdentity(underflow, sizeof(underflow)));
    const UInt8 restored[] = {0x06,0xf4,0xff,0xa4,0x05,1,0xb4,0xa1,1,0xc0};
    assert(pairingDescriptorIdentity(restored, sizeof(restored))); // global Push/Pop
    const UInt8 mixed[] = {0x06,0xf4,0xff,0xa1,1,0xc0,0x05,1,0xa1,1,0xc0};
    assert(!pairingDescriptorIdentity(mixed, sizeof(mixed)));
}
'''.replace('HELPER', helper)
with tempfile.TemporaryDirectory(prefix='typecover-pairing-') as temporary:
    cpp = Path(temporary) / 'pairing.cpp'
    binary = Path(temporary) / 'pairing'
    cpp.write_text(fixture)
    subprocess.run(['clang++', '-std=c++14', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-I', str(hid), str(cpp),
                    '-o', str(binary)], check=True, env=dict(os.environ, TMPDIR=temporary))
    subprocess.run([str(binary)], check=True)

assert 'attributes.vendor != 0x045e || attributes.product != 0x0c8f' in source
assert 'device != SurfacePenstashDevice && device != SurfacePairingDevice' in source
assert 'device == SurfacePairingDevice || device == SurfacePenstashDevice' in source
assert 'submitCommandAndWaitACK' not in source  # shared nub owns transport
source = (hid / 'SurfaceHIDDriver.cpp').read_text()
optional = source.split('pairing = OSTypeAlloc', 1)[1].split('input_session.open()', 1)[0]
assert 'goto exit' not in optional
assert 'cleanupPairing()' in optional
assert 'inputCapacity() && !pairing_report' in optional
close = source.split('IOReturn SurfaceHIDDriver::closeInput()', 1)[1].split('IOReturn SurfaceHIDDriver::openInput()', 1)[0]
assert 'pairing->releaseInput' not in close
assert 'penstash->releaseInput' not in close
assert '*device == SurfacePairingDevice' in source
assert 'child->noteInputReceived(buffer, *length)' in source and 'child->noteInputAccepted()' in source
nub = (root / 'BigSurface/BigSurface/BigSurface/SurfaceSerialHubDevices/SurfaceHIDNub.cpp').read_text()
assert 'case SurfacePairingDevice:' in nub and 'if (!pairing_registered) goto error;' in nub
assert 'tc != SSH_TC_HID' in nub and 'tid != SSH_TID_SECONDARY' in nub
assert 'TypeCoverPairingPresent' in nub
assert 'unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfacePairingDevice)' in nub
assert 'submitCommandAndWaitACK(SSH_TC_HID' in nub
print('PASS: pairing production descriptor identity, control/input layouts, optional wiring and teardown')
