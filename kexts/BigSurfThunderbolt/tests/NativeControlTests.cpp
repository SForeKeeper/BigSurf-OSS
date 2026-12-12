// Device side of hop zero. Follow the IOVAs and producer/consumer indices
// programmed by the production transport. The fixed read/reply frames include
// independently computed wire CRCs and a synthetic five-DWORD router header.
#include "NativeDevice.hpp"
#include "../NativeOsc.hpp"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace bstb::native;
namespace {
const uint8_t request[] = {0,0,0,0, 0,0,0,0, 4,0,0xa0,0, 0xd4,0x0a,0x9d,0x55};
const uint8_t reply[] = {
    0x80,0,0,0, 0,0,0,0, 4,0,0xa0,0, 0x12,0x34,0x80,0x86, 0x42,0x02,0xc0,0x11,
    0,0,0,0, 0x80,0,0,0, 0x20,0,0x10,0x07, 0x53,0xc0,0x7a,0xf4
};

std::vector<uint8_t> packet() { return {reply, reply + sizeof(reply)}; }

void rootCompletion() {
    Device d;
    d.readRoot();
    d.irq();
    assert(d.ctl.rxDone == 0 && d.ctl.txDone == 0 && d.ctl.result == Result::Waiting);
    auto tx = d.transmit(1);
    assert(tx.size() == sizeof(request) && memcmp(tx.data(), request, sizeof(request)) == 0);
    d.deliver(packet());
    unsigned reads = d.notifyReads, doors = d.rxDoorbells;
    d.irq();
    assert(d.notifyReads - reads == 4 && d.rxDoorbells == doors + 1);
    assert(d.ctl.result == Result::Complete && d.ctl.txDone == 1 && d.ctl.rxDone == 1);
    assert(d.ctl.root.max_port_number == 11 && d.ctl.root.vendor_id == 0x8086 &&
           d.ctl.root.device_id == 0x1234 && d.ctl.root.revision == 0x42);
    assert(d.ctl.matchedSlot == 0 && d.ctl.matchedFlags == 2 && d.ctl.matchedLength == 36);
}
void crcAndLateReply() {
    Device d;
    d.readRoot(); d.transmit(1);
    auto p = packet(); p.back() ^= 1;
    d.deliver(p); d.irq();
    assert(d.ctl.badCrc == 1 && d.ctl.result == Result::Waiting);
    d.ctl.deadline(d);
    auto retry = d.transmit(1);
    assert(retry[8] == 0x0c);
    d.deliver(packet()); d.irq();
    assert(d.ctl.result == Result::Waiting);
    p = packet(); p[8] |= 8; checksum(p); d.deliver(p); d.irq();
    assert(d.ctl.result == Result::Complete && d.ctl.timeouts == 1);
}
void silentRouter() {
    Device d(true);
    d.readRoot();
    for (unsigned seq = 0; seq < 4; ++seq) {
        auto tx = d.transmit(1);
        assert((tx[8] >> 3) == seq);
        d.irq(1);
        d.ctl.deadline(d);
    }
    assert(d.ctl.result == Result::Timeout && d.ctl.timeouts == 4 && d.ctl.txDone == 4);
    d.deliver(packet()); d.irq(2);
    assert(d.ctl.result == Result::Timeout && d.notifyReads == 4);
}
void eventsAndWrap() {
    Device d;
    d.readRoot(); d.transmit(1); d.irq();
    std::vector<uint8_t> event(16);
    event[0] = 0x80; event[8] = 0x80; event[11] = 3; checksum(event);
    // Nine outstanding plug ACKs fill TX. Deliver more events and then the
    // actual root reply before the NHI reports any of those TX completions.
    for (unsigned i = 0; i < 21; ++i) { d.deliver(event, 5); d.irq(); }
    assert(d.ctl.events == 21 && d.ctl.first);
    d.deliver(packet()); d.irq();
    assert(d.ctl.result == Result::Complete && d.ctl.timeouts == 0);
    for (unsigned i = 0; i < 21; ++i) {
        auto ack = d.transmit(3);
        assert(ack.size() == 16 && ack[8] == 0xc0 && ack[10] == 3 && ack[11] == 7);
        auto expected = ack; checksum(expected); assert(expected == ack);
        d.irq();
    }
    assert(d.ctl.events == 21 && !d.ctl.first && d.ctl.result == Result::Complete);
    assert(d.ctl.changedPorts == 8 && d.ctl.unpluggedPorts == 8);
    d.readRoot(); d.transmit(1); d.irq();
    event[8] = 0; event[11] = 35; checksum(event);
    d.deliver(event, 3); d.irq(); assert(d.transmit(4).size() == 12);
    unsigned doors = d.txDoorbells;
    event[11] = 12; checksum(event); d.deliver(event, 3); d.irq();
    assert(d.txDoorbells == doors && d.ctl.result == Result::Waiting);
    event[11] = 4; event[10] = 7; checksum(event);
    d.deliver(event, 3); d.irq();
    assert(d.ctl.result == Result::RouterError && d.ctl.error == 4 && d.ctl.port == 7);
}
void matchingAndStop() {
    Device d;
    d.readRoot(); d.transmit(1);
    auto p = packet(); p[7] = 1; checksum(p); d.deliver(p); d.irq();
    assert(d.ctl.result == Result::Waiting);
    p = packet(); p[11] = 1; checksum(p); d.deliver(p); d.irq();
    assert(d.ctl.result == Result::BadReply);
    d.readRoot(); d.transmit(1);
    d.ctl.stop(d);
    assert(!d.ctl.running && d.csr[0x19800/4] == 0 && d.csr[0x29800/4] == 0);
    assert(d.csr[0] == 0 && d.csr[0x8000/4] == 0 && d.csr[0x38204/4] == 0);
    unsigned writes = d.txDoorbells;
    d.irq(); d.ctl.deadline(d); assert(d.txDoorbells == writes);
}
// An interrupted power transition can leave BAR reads returning all ones.
void inaccessibleNhi() {
    Device d;
    assert(d.ctl.stop(d));
    d.csr[0x39640/4] = ~0U;
    assert(!d.ctl.start(d) && !d.ctl.running);
}
void quiesce() {
    Device d;
    auto base = d.csr[0x8000/4];
    d.barOffline = true;
    assert(!d.ctl.stop(d) && d.csr[0x8000/4] == base && !d.ctl.running && d.ctl.dmaLive);
    unsigned rxDone = d.ctl.rxDone;
    d.irq(); d.ctl.deadline(d);
    assert(d.ctl.rxDone == rxDone && d.ctl.result == Result::Idle);
    d.barOffline = false;
    assert(d.ctl.stop(d) && d.csr[0x8000/4] == 0);
}
// With outstanding DMA and an unreadable BAR, detach may release the pool
// only after PCI has disabled mastering and drained the last transaction.
void detachWithoutBar() {
    struct Pci {
        bool inactive = false, master = true;
        bool isInactive() const { return inactive; }
        uint16_t configRead16(unsigned reg) const { return reg ? (master ? 4 : 0) : 0xffff; }
        void setBusMasterEnable(bool on) { master = on; }
    } pci;
    Device d;
    d.readRoot();
    bool fenced = false, pending = true;
    d.barOffline = true;
    assert(!d.ctl.stopForRemoval(d, pci, [&] { return pending; }, fenced));
    assert(!d.ctl.running && d.ctl.dmaLive && !pci.master && !fenced);
    pending = false;
    assert(d.ctl.stopForRemoval(d, pci, [&] { return pending; }, fenced));
    assert(fenced && !d.ctl.dmaLive);
    Device gone;
    gone.barOffline = pci.inactive = true;
    assert(gone.ctl.stopForRemoval(gone, pci, [] { assert(false); return true; }, fenced));
}
void resume() {
    Device d;
    d.readRoot(); d.transmit(1); d.deliver(packet()); d.irq();
    assert(d.ctl.stop(d) && d.ctl.start(d));
    d.readRoot(); d.irq();
    assert(d.ctl.generation == 2 && d.ctl.result == Result::Waiting && !d.ctl.requestTxDone);
    d.deliver(packet()); d.irq();
    assert(!d.ctl.rootReady());
    d.transmit(1); d.irq();
    assert(d.ctl.rootReady() && d.ctl.txDone == 2 && d.ctl.rxDone == 2);
}
void protectedPorts() {
    assert(idlePort(0) && idlePort(0x800000c0) && idlePort(0x80000300));
    assert(!idlePort(~0U) && !idlePort(0x800001c0) && !idlePort(0x80000140));
    assert(!idlePort(0x80000340) && !idlePort(0x800040c0) && !idlePort(0x800010c0));
}
void rootWrite() {
    Device d;
    uint32_t data[] = {0x12345678};
    assert(d.ctl.begin(d, TB_CFG_SWITCH, 0, 12, 1, data));
    auto out = d.transmit(2);
    assert(out.size() == 20 && out[11] == 12 && out[12] == 0x12 && out[15] == 0x78);
    out.resize(16); out[0] = 0x80; checksum(out);
    d.deliver(out, 2); d.irq(); assert(d.ctl.result == Result::Complete);
}

// TX0 can be full of ACKs while a router write is queued. Reusing its
// route after a falling edge must never post or retransmit the old write.
void unplugWithQueuedWrite() {
    Device d;
    std::vector<uint8_t> edge(16);
    put(edge.data(), 0x80000000);
    put(edge.data()+8, 3);
    checksum(edge);
    for (unsigned i = 0; i < 9; ++i) { d.deliver(edge, 5); d.irq(); }
    uint32_t config = 0x80000000;
    assert(d.ctl.begin(d, TB_CFG_SWITCH, 0, 5, 1, &config, 3) && d.ctl.first);
    put(edge.data()+8, 0x80000003);
    checksum(edge);
    d.transmit(3);
    d.deliver(edge, 5);
    d.irq();
    d.ctl.deadline(d);
    assert(d.ctl.result == Result::Timeout && !d.ctl.writes);
    for (unsigned i = 0; i < 9; ++i) d.transmit(3);
    d.irq();
    assert(d.ctl.txIdle() && d.ctl.plugs.completions == 10);
}

// On split MSI-X the RX side can outrun TX while the kernel is out of
// frame storage. The next TX completions must send the parked ACK once
// and resume the completed RX descriptors without a second RX interrupt.
void ackDuringFrameAllocationFailure() {
    Device d(true);
    auto edge = [&](unsigned port) {
        std::vector<uint8_t> frame(16);
        put(frame.data(), 0x80000000);
        put(frame.data()+8, 0x80000000 | port);
        checksum(frame);
        d.deliver(frame, 5);
        d.irq(2);
    };
    for (unsigned p = 1; p < Slots; ++p) edge(p);
    d.frameAllocationFails = true;
    edge(Slots);
    edge(Slots + 1);
    assert(d.ctl.plugs.count == Slots && !d.ctl.plugs.at(Slots).queued &&
           d.ctl.attachmentChanges == Slots);
    assert(!d.ctl.begin(d, TB_CFG_SWITCH, 0, 0, 5));
    for (unsigned p = 1; p <= Slots + 1; ++p) {
        auto ack = d.transmit(3);
        assert(word(ack.data()+8) == (3U << 30 | p << 8 | TB_CFG_ERROR_ACK_PLUG_EVENT));
        d.irq(1);
        assert(d.ctl.plugs.at(p).queued && d.ctl.plugs.at(p).completed);
    }
    assert(d.ctl.txIdle() && d.ctl.plugs.count == Slots + 1 && d.ctl.plugs.completions == Slots + 1);
}

// The platform AML can mask native USB4 even on query, or mask PCIe for
// EPTU=0. Exercise the same intersection and partial-handover code as IOKit.
struct Firmware {
    uint32_t previous = 0x104, platform = ~0U, protocols = 2, calls = 0;
    unsigned expectedQuery = 6;
    uint32_t lostCommit = 0;
    bool malformed = false;
    bool support(uint32_t &v) { v = previous; return true; }
    OscReply call(bool usb, bool query, uint32_t v) {
        ++calls;
        assert(calls == (usb ? 3U : 1U) + unsigned(!query));
        assert(v == (usb ? (query ? expectedQuery : (protocols & expectedQuery)) : (previous | NativeUsb4)));
        OscReply r {};
        uint32_t accepted = v & (usb ? protocols : platform);
        r.valid = !(malformed && usb);
        r.data[0] = (usb || accepted != v ? 16 : 0) | unsigned(query);
        r.data[usb ? 2 : 1] = usb && !query ? accepted & ~lostCommit : accepted;
        return r;
    }
};
void oscGrant() {
    Firmware acpi; Osc osc;
    assert(osc.negotiate(acpi, [] { return true; }) && acpi.calls == 4 && osc.platform == 0x40104 && osc.protocols == 2);
}
// The opt-in adds USB3 to the query. Firmware can mask just that bit and
// leave the existing DP and PCIe commit usable.
void oscUsb3(unsigned offered, unsigned lostCommit = 0) {
    Firmware acpi; Osc osc;
    acpi.expectedQuery = 7;
    acpi.protocols = offered;
    acpi.lostCommit = lostCommit;
    assert(osc.negotiate(acpi, [] { return true; }, true));
    assert(osc.protocols == (offered & ~lostCommit));
}
void oscCommitGuard() {
    Firmware acpi; Osc osc;
    assert(!osc.negotiate(acpi, [&] { return acpi.calls == 0; }));
    assert(acpi.calls == 1 && !osc.platformCommit.valid);
    acpi.calls = 0;
    acpi.protocols = 6;
    acpi.lostCommit = Pcie;
    assert(!osc.negotiate(acpi, [] { return true; }) && acpi.calls == 4);
}
void inheritedRings() {
    Device d(true);
    assert(d.ctl.stop(d) && !d.csr[0x38c50/4]);
    d.csr[(0x29800 + 32 * 32)/4] = 0x80000000;
    assert(!d.ctl.canIsolate(d, false) && !d.ctl.canIsolate(d, true));
    d.csr[(0x29800 + 32 * 32)/4] = 0;
    d.csr[0x19800/4] = 0x80000000;
    assert(!d.ctl.canIsolate(d, false) && d.ctl.canIsolate(d, true));
    d.csr[0x38208/4] = 3;
    d.csr[0x3780c/4] = 2;
    uint32_t masks[3];
    d.ctl.isolate(d, masks);
    assert(masks[2] == 3 && !d.csr[0x38208/4] && !d.csr[0x3780c/4]);
}
void oscRefused() {
    Firmware acpi; Osc osc;
    acpi.platform &= ~NativeUsb4;
    assert(!osc.negotiate(acpi, [] { return true; }) && acpi.calls == 1);
}
void oscPartial() {
    Firmware acpi; Osc osc;
    acpi.malformed = true;
    assert(!osc.negotiate(acpi, [] { return true; }) && acpi.calls == 3 && osc.platform == 0x40104 && !osc.protocols);
}
}
int main() {
    rootCompletion(); crcAndLateReply(); silentRouter(); eventsAndWrap(); matchingAndStop(); rootWrite();
    oscGrant(); oscRefused(); oscPartial(); inaccessibleNhi(); quiesce(); protectedPorts(); resume();
    oscUsb3(7); oscUsb3(6); oscUsb3(7, Usb3);
    oscCommitGuard(); inheritedRings(); detachWithoutBar();
    unplugWithQueuedWrite();
    ackDuringFrameAllocationFailure();
    std::puts("21 production native-channel cases passed");
}
