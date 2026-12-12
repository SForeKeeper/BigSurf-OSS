// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "ContactWire.hpp"
#include "TouchFrames.hpp"

namespace BigSurfContact {
// This adapter has no finger pressure/area/orientation extraction. Confidence is
// per-contact-valid, not fabricated from the decoder's compatibility default.
inline uint32_t parserCapabilities(const BigSurfTouch::Descriptor &descriptor) {
    return CompleteFrames | ContactSuppression | (descriptor.confidence ? uint32_t(Confidence) : 0u);
}
// Consume only RawFrame emitted with Frames::accept == Ready. A Packet, filtered
// Frame, assembly timeout or pen-suppressed report is NOT a complete raw snapshot.
// Header sequence/generation/time come from the trusted monotonic producer, not
// HID Scan Time. Unknown Contact Count Maximum remains zero in Capabilities.
inline bool fromRawFrame(const BigSurfTouch::RawFrame &raw, const Header &stamp, Frame &out) {
    if (raw.count > maxContacts || !valid(stamp) ||
        (stamp.capabilities & ~(CompleteFrames | Confidence | ContactSuppression))) return false;
    Frame f;
    f.header = stamp; f.count = raw.count;
    bool anyTip = false;
    for (unsigned i = 0; i < raw.count; ++i) {
        const BigSurfTouch::Contact &source = raw.contacts[i];
        Contact &c = f.contacts[i];
        c.id = source.id; c.x = source.x; c.y = source.y;
        if (source.tip) { c.flags |= Tip; anyTip = true; }
        if (source.hasConfidence) {
            c.flags |= ConfidenceValid | SuppressionValid;
            if (source.confidence) c.flags |= Confident;
            if (source.tip && !source.confidence) {
                c.flags |= Suppressed;
                f.flags |= SuppressedPresent;
            }
        } else if (!source.confidence) return false; // inconsistent decoder metadata
    }
    if (!anyTip) f.flags |= TrueAllUp;
    if (!valid(f)) return false;
    out = f;
    return true;
}
} // namespace BigSurfContact
