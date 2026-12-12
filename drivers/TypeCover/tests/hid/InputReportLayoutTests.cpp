#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/InputReportLayout.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
using TypeCover::InputReportLayout;

int main() {
    InputReportLayout layout;
    // Numbered report 3: sixty-four eight-bit fields => 65 transport bytes.
    const uint8_t descriptor[] = {0x85,3,0x75,8,0x95,64,0x81,2};
    assert(layout.parse(descriptor, sizeof(descriptor)));
    assert(layout.capacity() == 65);
    uint8_t packet[65] {};
    packet[0] = 3;
    assert(layout.accepts(packet, sizeof(packet)));
    assert(!layout.accepts(packet, 32));
    assert(!layout.accepts(packet, 64));
    packet[0] = 2;
    assert(!layout.accepts(packet, sizeof(packet)));
    assert(!layout.accepts(nullptr, 65));
    const uint8_t unnumbered[] = {0x75,1,0x95,9,0x81,2};
    assert(layout.parse(unnumbered, sizeof(unnumbered)));
    assert(layout.capacity() == 2);
    const uint8_t pushed[] = {0x75,8,0x95,8,0x85,1,0xa4,0x85,2,0x95,64,0x81,2,0xb4,0x81,2};
    assert(layout.parse(pushed, sizeof(pushed)));
    assert(layout.reportBytes(1) == 9 && layout.reportBytes(2) == 65);
    // Constant padding contributes; feature/output fields do not.
    const uint8_t padded[] = {0x75,1,0x95,1,0x81,2,0x95,7,0x81,3,0x95,32,0xb1,2};
    assert(layout.parse(padded, sizeof(padded)) && layout.capacity() == 1);
    const uint8_t maxSize[] = {0x75,8,0x96,0,16,0x81,2};
    assert(layout.parse(maxSize, sizeof(maxSize)) && layout.capacity() == 4096);
    const uint8_t tooLargeNumbered[] = {0x85,1,0x75,8,0x96,0,16,0x81,2};
    assert(!layout.parse(tooLargeNumbered, sizeof(tooLargeNumbered)));
    const uint8_t overflow[] = {0x77,0xff,0xff,0xff,0xff,0x97,0xff,0xff,0xff,0xff,0x81,2};
    assert(!layout.parse(overflow, sizeof(overflow)));
    const uint8_t truncated[] = {0x77,1};
    assert(!layout.parse(truncated, sizeof(truncated)));
    const uint8_t pop[] = {0xb4};
    assert(!layout.parse(pop, sizeof(pop)));
    const uint8_t invalidID[] = {0x85,0,0x75,8,0x95,1,0x81,2};
    assert(!layout.parse(invalidID, sizeof(invalidID)));
    const uint8_t mixed[] = {0x75,8,0x95,1,0x81,2,0x85,1,0x81,2};
    assert(!layout.parse(mixed, sizeof(mixed)));
    const uint8_t longTruncated[] = {0xfe,8,0,0};
    assert(!layout.parse(longTruncated, sizeof(longTruncated)));
    for (size_t size = 0; size < sizeof(descriptor); ++size)
        assert(!layout.parse(descriptor, size));
    // Descriptor-only control HID is optional; never fabricate an input layout.
    const uint8_t control[] = {0x85,2,0x75,8,0x95,16,0xb1,2};
    assert(!layout.parse(control, sizeof(control)));
    assert(layout.parse(control, sizeof(control), false) && layout.capacity() == 0);
    assert(!layout.accepts(packet, 1));
    assert(!layout.parse(nullptr, 0, false));
    assert(!layout.parse(overflow, sizeof(overflow), false));

    // Contact Count Maximum fallback when feature GET fails or returns zero.
    assert(TypeCover::resolveContactCountMaximum(5, 5) == 5);
    assert(TypeCover::resolveContactCountMaximum(10, 15) == 10);
    assert(TypeCover::resolveContactCountMaximum(0, 15) == 15);   // Flex 0x55 field
    assert(TypeCover::resolveContactCountMaximum(0, 0) == 10);
    assert(TypeCover::resolveContactCountMaximum(0, 251) == 10);
    assert(TypeCover::resolveContactCountMaximum(0, 250) == 250);
    assert(TypeCover::wrapperCount(15, 2) == 8);
    assert(TypeCover::wrapperCount(10, 5) == 2);
    assert(TypeCover::wrapperCount(5, 0) == 0);
    {   // Hybrid: 2 finger collections, 3 contacts -> 2 packets, frame completes after packet 2.
        uint8_t contacts = 0, reports = 1, current = 1;
        TypeCover::updateMultitouchPacketCounter(3, 2, TypeCover::wrapperCount(15, 2), contacts, reports, current);
        assert(contacts == 3 && reports == 2 && current == 1);
        ++current; // packet 2 carries contact_count 0: continuation, not a new frame
        TypeCover::updateMultitouchPacketCounter(0, 2, 8, contacts, reports, current);
        assert(contacts == 3 && reports == 2 && current == 2);
    }

    // Multitouch packet counter state machine (hid-multitouch.c:mt_touch_report):
    // 1. Single-packet touch (contact_count=1) followed by lift (contact_count=0)
    //    must reset currentContactCount to 0 on lift.
    uint8_t curContacts = 1, repCount = 1, curRep = 1;
    TypeCover::updateMultitouchPacketCounter(1, 5, 1, curContacts, repCount, curRep);
    assert(curContacts == 1 && repCount == 1 && curRep == 1);
    TypeCover::updateMultitouchPacketCounter(0, 5, 1, curContacts, repCount, curRep);
    assert(curContacts == 0 && repCount == 1 && curRep == 1);

    // 2. Two-packet hybrid frame (contact_count=6 on packet 1, contact_count=0 on
    //    continuation packet 2), followed by a 0-contact lift frame.
    TypeCover::updateMultitouchPacketCounter(6, 5, 2, curContacts, repCount, curRep);
    assert(curContacts == 6 && repCount == 2 && curRep == 1);
    ++curRep; // Simulate advancing to continuation packet 2.
    TypeCover::updateMultitouchPacketCounter(0, 5, 2, curContacts, repCount, curRep);
    assert(curContacts == 6 && repCount == 2 && curRep == 2);
    // After forwarding the completed 2-packet frame, driver resets repCount=1, curRep=1.
    repCount = 1; curRep = 1;
    TypeCover::updateMultitouchPacketCounter(0, 5, 2, curContacts, repCount, curRep);
    assert(curContacts == 0 && repCount == 1 && curRep == 1);

    // 3. Clamp excessive contact_count to allocated wrapperCount.
    TypeCover::updateMultitouchPacketCounter(15, 5, 1, curContacts, repCount, curRep);
    assert(curContacts == 15 && repCount == 1 && curRep == 1);

    // 4. Same-scan 0-contact orphan continuation guard (Linux hid-multitouch.c:1343-1356):
    //    - Same scan at start of a new frame (currentReport == 1) is dropped as orphan.
    //    - Different scan at currentReport == 1 is allowed as a 0-contact lift frame.
    //    - Continuation packet at currentReport == 2 is never treated as orphan.
    assert(TypeCover::isSameScanZeroContactContinuation(0, 1, true, 12345, true, 12345));
    assert(!TypeCover::isSameScanZeroContactContinuation(0, 1, true, 12425, true, 12345));
    assert(!TypeCover::isSameScanZeroContactContinuation(0, 2, true, 12345, true, 12345));
    assert(!TypeCover::isSameScanZeroContactContinuation(2, 1, true, 12345, true, 12345));
    assert(!TypeCover::isSameScanZeroContactContinuation(0, 1, false, 0, true, 12345));
    assert(!TypeCover::isSameScanZeroContactContinuation(0, 1, true, 12345, false, 0));

    // Hybrid sequence: 3 contacts -> 2 packets (scan=12345), then orphan 0-contact
    // packet (scan=12345) is dropped, then next scan lift (scan=12425) clears contacts.
    curContacts = 0; repCount = 1; curRep = 1;
    assert(!TypeCover::isSameScanZeroContactContinuation(3, curRep, true, 12345, false, 0));
    TypeCover::updateMultitouchPacketCounter(3, 2, 8, curContacts, repCount, curRep);
    assert(curContacts == 3 && repCount == 2 && curRep == 1);
    ++curRep;
    assert(!TypeCover::isSameScanZeroContactContinuation(0, curRep, true, 12345, false, 0));
    TypeCover::updateMultitouchPacketCounter(0, 2, 8, curContacts, repCount, curRep);
    assert(curContacts == 3 && repCount == 2 && curRep == 2);
    repCount = 1; curRep = 1;
    assert(TypeCover::isSameScanZeroContactContinuation(0, curRep, true, 12345, true, 12345));
    assert(curContacts == 3);
    assert(!TypeCover::isSameScanZeroContactContinuation(0, curRep, true, 12425, true, 12345));
    TypeCover::updateMultitouchPacketCounter(0, 2, 8, curContacts, repCount, curRep);
    assert(curContacts == 0 && repCount == 1 && curRep == 1);

    std::puts("InputReportLayout: descriptor sizing, >32-byte inputs and malformed bounds passed");
}
