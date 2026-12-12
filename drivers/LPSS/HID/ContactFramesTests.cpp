// SPDX-License-Identifier: BSD-3-Clause
#include "ContactFrames.hpp"
#include "ContactOwnership.hpp"
#include "SyntheticDigitizer.hpp"
#include <assert.h>
#include <stdio.h>
using namespace BigSurfContact;

template<size_t N> static void bits(uint8_t (&bytes)[N], unsigned bit, unsigned size, uint32_t value) {
    assert(bit + size <= N * 8 && size <= 32);
    for (unsigned i = 0; i < size; ++i) {
        uint8_t mask = uint8_t(1u << ((bit + i) % 8));
        bytes[(bit + i) / 8] = uint8_t((bytes[(bit + i) / 8] & ~mask) | (((value >> i) & 1) ? mask : 0));
    }
}
static void report(uint8_t (&bytes)[61], unsigned firstID, unsigned total, unsigned scan, bool confident = true) {
    for (auto &b : bytes) b = 0;
    bytes[0] = 1;
    for (unsigned i = 0; i < 5; ++i) {
        unsigned base = 8 + i * 88;
        bits(bytes, base, 1, 1); bits(bytes, base + 2, 5, firstID + i);
        bits(bytes, base + 7, 1, confident);
        bits(bytes, base + 24, 16, 402 * i); bits(bytes, base + 56, 16, 270 * i);
    }
    bits(bytes, 448, 32, scan); bits(bytes, 480, 8, total);
}
int main() {
    BigSurfTouch::Descriptor descriptor;
    assert(descriptor.parse(syntheticDigitizer, sizeof(syntheticDigitizer)));
    Header stamp; stamp.capabilities = parserCapabilities(descriptor);
    assert(stamp.capabilities == (CompleteFrames | ContactSuppression | Confidence));
    Capabilities capabilities; capabilities.header = stamp;
    assert(valid(capabilities) && !capabilities.hardwareMaximum); // no hardware-maximum claim from five slots
    uint8_t bytes[61];
    for (unsigned total = 1; total <= 10; ++total) {
        BigSurfTouch::Frames assembly;
        BigSurfTouch::Packet packet;
        BigSurfTouch::Frame filtered;
        BigSurfTouch::RawFrame raw; raw.count = 3; raw.contacts[0].id = 12345;
        report(bytes, 1, total, 100);
        assert(descriptor.decode(bytes, sizeof(bytes), packet));
        auto result = assembly.accept(packet, filtered, &raw);
        if (total > 5) {
            assert(result == BigSurfTouch::Result::Pending);
            assert(raw.count == 3 && raw.contacts[0].id == 12345); // never publish a hybrid prefix
            report(bytes, 6, 0, 101);
            assert(descriptor.decode(bytes, sizeof(bytes), packet));
            result = assembly.accept(packet, filtered, &raw);
        }
        assert(result == BigSurfTouch::Result::Ready && raw.count == total && filtered.count == total);
        Frame wire;
        assert(fromRawFrame(raw, stamp, wire) && wire.count == total && !genuineAllUp(wire));
        for (unsigned i = 0; i < total; ++i) {
            assert(wire.contacts[i].id == i + 1);
            assert(wire.contacts[i].flags == (Tip | Confident | ConfidenceValid | SuppressionValid));
            assert(!wire.contacts[i].pressure && !wire.contacts[i].width && !wire.contacts[i].height && !wire.contacts[i].orientation);
        }
    }
    BigSurfTouch::Frames assembly;
    BigSurfTouch::Packet packet;
    BigSurfTouch::Frame filtered;
    BigSurfTouch::RawFrame raw;
    report(bytes, 1, 1, 200, false);
    assert(descriptor.decode(bytes, sizeof(bytes), packet));
    assert(assembly.accept(packet, filtered, &raw) == BigSurfTouch::Result::Ready);
    assert(!filtered.count && filtered.hasSuppressedContact && raw.count == 1 && raw.contacts[0].hasConfidence);
    Frame wire;
    assert(fromRawFrame(raw, stamp, wire));
    assert(wire.count == 1 && wire.flags == SuppressedPresent);
    assert((wire.contacts[0].flags & (Tip | Suppressed | ConfidenceValid | SuppressionValid)) ==
           (Tip | Suppressed | ConfidenceValid | SuppressionValid));
    assert(!(wire.contacts[0].flags & Confident));
    Ownership owner;
    auto action = owner.setTransport(1, true);
    assert(owner.acknowledgeNeutral(action.outputGeneration));
    action = owner.observe(wire);
    assert(action.reason == Reason::Suppression && !owner.hardwareNeutral() && !owner.fallbackAllowed());
    report(bytes, 1, 0, 201); // count zero, no pending hybrid, slots still touching: a cut frame's tail
    assert(descriptor.decode(bytes, sizeof(bytes), packet));
    assert(assembly.accept(packet, filtered, &raw) == BigSurfTouch::Result::Invalid && raw.count == 1);
    for (unsigned i = 0; i < 5; ++i) bits(bytes, 8 + i * 88, 1, 0); // no tip: the release-all sentinel
    assert(descriptor.decode(bytes, sizeof(bytes), packet));
    assert(assembly.accept(packet, filtered, &raw) == BigSurfTouch::Result::Ready && raw.count == 0);
    stamp.sequence++;
    assert(fromRawFrame(raw, stamp, wire) && genuineAllUp(wire));
    assert(owner.observe(wire).decision == Decision::Accepted);
    assert(owner.acknowledgeNeutral(owner.outputGeneration()) && owner.fallbackAllowed());
    raw.count = 1; raw.contacts[0].id = 555;
    assert(assembly.pen(true));
    assert(assembly.accept(packet, filtered, &raw) == BigSurfTouch::Result::Ignored);
    assert(raw.count == 1 && raw.contacts[0].id == 555); // ignored is never a synthesized all-up

    // Unknown optional metadata stays unknown. Compatibility confidence=true is
    // not a measured value and must not acquire ConfidenceValid on the wire.
    raw = {}; raw.count = 1; raw.contacts[0].tip = true;
    Header unknown; unknown.capabilities = CompleteFrames | ContactSuppression;
    assert(fromRawFrame(raw, unknown, wire) && wire.contacts[0].flags == Tip);
    raw.contacts[0].confidence = false;
    assert(!fromRawFrame(raw, unknown, wire));
    raw.contacts[0].confidence = true; raw.contacts[0].hasConfidence = true;
    assert(!fromRawFrame(raw, unknown, wire)); // declared capabilities must match measurements
    unknown.capabilities |= Confidence;
    assert(fromRawFrame(raw, unknown, wire));
    unknown.capabilities |= Pressure;
    assert(!fromRawFrame(raw, unknown, wire)); // parser does not extract finger pressure
    puts("PASS synthetic Elan-layout -> complete raw frames -> wire: 1..10 synthetic contacts, hybrid atomicity, truthful confidence/suppression, no invented hardware maximum");
}
