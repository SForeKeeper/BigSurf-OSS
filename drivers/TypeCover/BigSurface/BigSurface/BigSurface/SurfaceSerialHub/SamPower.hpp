#ifndef BIGSURF_SAM_POWER_HPP
#define BIGSURF_SAM_POWER_HPP
#include <IOKit/IOMessage.h>
// Callbacks must only mark quiescence or enqueue work. They must not wait for
// SAM traffic or worker completion: the lifecycle worker delivers these.
enum : UInt32 {
    kBigSurfSAMMessageQuiesce = iokit_vendor_specific_msg(0x5340),
    kBigSurfSAMMessageReady = iokit_vendor_specific_msg(0x5341),
    // Wake consumer calls are synchronous GPIO operations only, never SAM IO.
    kBigSurfSAMMessageArmWake = iokit_vendor_specific_msg(0x5342),
    kBigSurfSAMMessageDisarmWake = iokit_vendor_specific_msg(0x5343),
    // A KIP connection event (TC 0x0e, CID 0x2c) reached the hub: the cover is
    // being re-enumerated and posture events can be lost meanwhile.
    kBigSurfSAMMessageCoverConnection = iokit_vendor_specific_msg(0x5344)
};
// Synchronous GPIO-only arm response. Disabled consumers leave this unchanged.
// A failed protocol/BAT prerequisite must not enable the pin. This reports
// preparation truthfully; it does not give an interested driver a suspend veto.
struct BigSurfSAMWakeArmRequest {
    bool allowArm {false};
    bool requested {false};
    IOReturn status {kIOReturnSuccess};
};
#endif
