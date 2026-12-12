// SPDX-License-Identifier: BSD-3-Clause
#include "ContactWire.hpp"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>
using namespace BigSurfContact;

static Frame sample(unsigned count = maxContacts) {
    Frame f;
    f.header.capabilities = knownCapabilities;
    f.header.sequence = 0x1122334455667788ULL;
    f.header.timestampNs = 0x8877665544332211ULL;
    f.header.transportGeneration = 0x1020304050607080ULL;
    f.count = count;
    for (unsigned i = 0; i < count; ++i) {
        Contact &c = f.contacts[i];
        c.id = 900 + i; c.x = int32_t(i * 3000); c.y = coordinateMax - c.x;
        c.flags = Tip | Confident | ConfidenceValid | SuppressionValid | PressureValid | AreaValid | OrientationValid;
        c.pressure = uint16_t(65535 - i); c.width = uint16_t(i); c.height = uint16_t(i + 1);
        c.orientation = -180 * 65536 + int32_t(i * 360 * 65536 / maxContacts);
    }
    return f;
}
static void roundTripsAndAtomicFailure() {
    uint8_t bytes[maxFrameBytes + 1], again[maxFrameBytes + 1];
    for (unsigned count = 0; count <= maxContacts; ++count) {
        Frame f = sample(count), out = sample(1);
        if (!count) f.flags = TrueAllUp;
        memset(bytes, 0xa5, sizeof(bytes));
        const size_t n = encodeFrame(bytes, maxFrameBytes, f);
        assert(n == frameBaseBytes + contactBytes * count && bytes[n] == 0xa5);
        assert(bytes[0] == 'B' && bytes[1] == 'S' && bytes[2] == 'T' && bytes[3] == 'C');
        assert(bytes[16] == 0x88 && bytes[23] == 0x11); // LE independent of host ABI
        assert(decodeFrame(bytes, n, out));
        assert(encodeFrame(again, sizeof(again), out) == n && !memcmp(bytes, again, n));
        for (size_t truncated = 0; truncated < n; ++truncated) {
            Frame unchanged = sample(2);
            assert(!decodeFrame(bytes, truncated, unchanged));
            assert(unchanged.count == 2 && unchanged.contacts[1].id == 901);
            memset(again, 0xa5, sizeof(again));
            assert(!encodeFrame(again, truncated, f));
            for (uint8_t value : again) assert(value == 0xa5);
        }
        assert(!decodeFrame(bytes, n + 1, out));
    }
    Frame out = sample(1);
    assert(!decodeFrame(nullptr, maxFrameBytes, out));
    assert(!encodeFrame(nullptr, maxFrameBytes, out));
    Frame f = sample(1);
    const size_t n = encodeFrame(bytes, sizeof(bytes), f);
    const unsigned reserved[] = {46, 47, frameBaseBytes + 22, frameBaseBytes + 23};
    for (unsigned offset : reserved) {
        bytes[offset] = 1;
        assert(!decodeFrame(bytes, n, out));
        bytes[offset] = 0;
    }
    for (unsigned offset : {0u, 4u, 6u, 8u}) {
        bytes[offset] ^= 0x80;
        assert(!decodeFrame(bytes, n, out));
        bytes[offset] ^= 0x80;
    }
    put16(bytes + 40, maxContacts + 1); assert(!decodeFrame(bytes, n, out));
}
static void validation() {
    Frame f = sample();
    assert(valid(f));
    f.contacts[1].id = f.contacts[0].id; assert(!valid(f));
    f = sample(); f.count = maxContacts + 1; assert(!valid(f));
    f = sample(); f.contacts[0].x = -1; assert(!valid(f));
    f.contacts[0].x = coordinateMax + 1; assert(!valid(f));
    f = sample(); f.contacts[0].y = coordinateMax + 1; assert(!valid(f));
    f = sample(); f.contacts[0].flags |= 0x8000; assert(!valid(f));
    f = sample(); f.header.capabilities |= 0x80000000; assert(!valid(f));
    f = sample(); f.header.sequence = 0; assert(!valid(f));
    f = sample(); f.header.transportGeneration = 0; assert(!valid(f));
    f = sample(); f.header.capabilities &= ~CompleteFrames; assert(!valid(f));
    for (uint32_t capability : {uint32_t(Confidence), uint32_t(ContactSuppression), uint32_t(Pressure), uint32_t(Area), uint32_t(Orientation)}) {
        f = sample(); f.header.capabilities &= ~capability; assert(!valid(f));
    }
    f = sample(); f.contacts[0].flags &= ~PressureValid; assert(!valid(f));
    f = sample(); f.contacts[0].flags &= ~AreaValid; assert(!valid(f));
    f = sample(); f.contacts[0].flags &= ~OrientationValid; assert(!valid(f));
    f = sample(); f.contacts[0].orientation = 180 * 65536 + 1; assert(!valid(f));
    f = sample(); f.contacts[0].width = coordinateMax + 1; assert(!valid(f));
    f = sample(); f.contacts[0].reason = Reason::Suppression; assert(!valid(f));
    f.contacts[0].flags |= ContactCancelled; assert(valid(f));
    f.contacts[0].reason = Reason(65535); assert(!valid(f));
    f = sample(); f.flags = FrameCancelled; assert(!valid(f));
    f.reason = Reason::TransportChange; assert(valid(f));
    f = sample(); f.contacts[0].flags &= ~Confident; assert(!valid(f));
    f.flags = SuppressedPresent; assert(valid(f));
    f.flags |= TrueAllUp; assert(!valid(f));
    f = sample(); f.flags = TrueAllUp; assert(!valid(f));
    f = {}; assert(valid(f) && !genuineAllUp(f)); // empty is NOT automatically all-up
    f.flags = SuppressedPresent; assert(!valid(f));
    f.header.capabilities |= ContactSuppression; assert(valid(f) && !genuineAllUp(f));
    f.flags = TrueAllUp; assert(genuineAllUp(f));
    f.flags |= FrameCancelled; f.reason = Reason::PenTakeover; assert(!valid(f));
    f = sample(); f.contacts[0].flags |= Suppressed; f.flags = SuppressedPresent;
    assert(valid(f)); f.contacts[0].flags &= ~SuppressionValid; assert(!valid(f));
}
static void capabilitiesAndCommands() {
    uint8_t bytes[commandBytes + 1], copy[commandBytes + 1];
    Capabilities caps, decoded;
    assert(valid(caps) && caps.hardwareMaximum == 0);
    assert(encodeCapabilities(bytes, sizeof(bytes), caps) == capabilitiesBytes);
    assert(decodeCapabilities(bytes, capabilitiesBytes, decoded));
    caps.hardwareMaximum = 10; assert(!valid(caps));
    caps.header.capabilities |= VerifiedHardwareMaximum; assert(valid(caps));
    assert(encodeCapabilities(bytes, sizeof(bytes), caps) == capabilitiesBytes);
    assert(decodeCapabilities(bytes, capabilitiesBytes, decoded) && decoded.hardwareMaximum == 10);
    for (unsigned i = 50; i < capabilitiesBytes; ++i) {
        bytes[i] = 1; assert(!decodeCapabilities(bytes, capabilitiesBytes, decoded)); bytes[i] = 0;
    }
    for (size_t n = 0; n < capabilitiesBytes; ++n) assert(!decodeCapabilities(bytes, n, decoded));
    Command c, out;
    assert(!valid(c));
    c.token = {0x1234, 0x5678}; c.outputGeneration = 8; c.observedFrameSequence = 19;
    assert(valid(c));
    for (Operation op : {Operation::Claim, Operation::Release, Operation::ValidateOutput}) {
        c.operation = op;
        memset(bytes, 0xa5, sizeof(bytes));
        assert(encodeCommand(bytes, sizeof(bytes), c) == commandBytes && bytes[commandBytes] == 0xa5);
        assert(decodeCommand(bytes, commandBytes, out));
        assert(out.token == c.token && out.outputGeneration == 8 && out.observedFrameSequence == 19 && out.operation == op);
        assert(encodeCommand(copy, sizeof(copy), out) == commandBytes && !memcmp(bytes, copy, commandBytes));
        for (size_t n = 0; n < commandBytes; ++n) {
            out.outputGeneration = 99;
            assert(!decodeCommand(bytes, n, out) && out.outputGeneration == 99);
            memset(copy, 0xa5, sizeof(copy));
            assert(!encodeCommand(copy, n, c));
            for (uint8_t value : copy) assert(value == 0xa5);
        }
        for (unsigned i = 41; i < 48; ++i) {
            bytes[i] = 1; assert(!decodeCommand(bytes, commandBytes, out)); bytes[i] = 0;
        }
    }
    c.observedFrameSequence = 0; assert(!valid(c));
    c.observedFrameSequence = 1; c.operation = Operation(0); assert(!valid(c));
    c.operation = Operation(4); assert(!valid(c));
}
static void history() {
    FrameHistory h;
    Frame f;
    f.flags = TrueAllUp;
    assert(h.accept(f) == HistoryResult::First);
    for (unsigned i = 2; i <= 20; ++i) {
        f.header.sequence = i; f.header.timestampNs = i;
        assert(h.accept(f) == HistoryResult::Next);
    }
    assert(h.size() == historyDepth && h.oldest(0)->header.sequence == 13);
    assert(h.oldest(7)->header.sequence == 20 && !h.oldest(8));
    assert(h.accept(f) == HistoryResult::StaleSequence);
    f.header.sequence = 22; assert(h.accept(f) == HistoryResult::Gap && h.size() == 1);
    f.header.sequence = 23; f.header.timestampNs = 19;
    assert(h.accept(f) == HistoryResult::Invalid && h.size() == 1);
    f.header.transportGeneration = 2; f.header.sequence = 1;
    assert(h.accept(f) == HistoryResult::Invalid); // host time cannot reset with hardware
    f.header.timestampNs = 20;
    assert(h.accept(f) == HistoryResult::NewTransport && h.size() == 1);
    f.header.transportGeneration = 1; assert(h.accept(f) == HistoryResult::StaleTransport);
    f.header.transportGeneration = 2;
    h.clear(); assert(!h.size() && !h.oldest(0));
    assert(h.accept(f) == HistoryResult::StaleSequence); // clearing samples cannot enable replay
    f.header.sequence = UINT64_MAX; assert(h.accept(f) == HistoryResult::Gap);
    f.header.sequence = 0; assert(h.accept(f) == HistoryResult::Invalid);
    f.header.sequence = 1; assert(h.accept(f) == HistoryResult::StaleSequence);
    f.header.transportGeneration = 3; assert(h.accept(f) == HistoryResult::NewTransport);
}
int main() {
    roundTripsAndAtomicFailure(); validation(); capabilitiesAndCommands(); history();
    puts("PASS contact wire: LE roundtrips, 0..10 contacts, strict lengths/metadata, atomic failure, bounded history and replay cursors");
}
