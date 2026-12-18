// SPDX-License-Identifier: MIT
// Host tests for UnboundD3.hpp: the PCI PM capability list walk (findPmcsrOffset / readConfigPmcsr) across arbitrary
// capability offsets, absent capability lists, master-abort all-ones reads, out-of-header pointers and corrupt
// capability cycles, plus the UnboundD3 runtime D3hot transition and rollback policy.
#include "../UnboundD3.hpp"
#include <cassert>
#include <cstring>
#include <initializer_list>

struct ConfigSpace {
    uint8_t bytes[256] {};
    unsigned reads8 {}, reads16 {};

    void put8(uint8_t off, uint8_t v) { bytes[off] = v; }
    void put16(uint8_t off, uint16_t v) {
        assert(unsigned(off) + 1U < sizeof(bytes));
        bytes[off] = uint8_t(v);
        bytes[off + 1] = uint8_t(v >> 8);
    }
    uint8_t configRead8(uint8_t off) {
        ++reads8;
        return bytes[off];
    }
    uint16_t configRead16(uint8_t off) {
        assert(unsigned(off) + 1U < sizeof(bytes));
        ++reads16;
        return uint16_t(bytes[off]) | uint16_t(uint16_t(bytes[off + 1]) << 8);
    }
};

struct ConfigPci {
    ConfigSpace cfg {};
    uint8_t pmcsrOff {};
    bool enabled {};
    int saves {}, restores {};

    uint16_t read() { return bsp::s0ix::readConfigPmcsr(cfg); }
    int enable(unsigned state) {
        assert(state == 3 || state == 0);
        enabled = state != 0;
        return 0;
    }
    int save() {
        assert(enabled && pmcsrOff != 0);
        ++saves;
        cfg.put16(pmcsrOff, uint16_t(cfg.configRead16(pmcsrOff) | 3U));
        return 0;
    }
    int restore() {
        assert(enabled && pmcsrOff != 0);
        ++restores;
        cfg.put16(pmcsrOff, uint16_t(cfg.configRead16(pmcsrOff) & ~3U));
        return 0;
    }
    int ioError() const { return -1; }
};

static void testCapabilityWalk() {
    using namespace bsp::s0ix;

    // Capability list bit (PCI_STATUS_CAP_LIST 0x0010) clear: stops after reading PCI_STATUS once.
    {
        ConfigSpace cfg;
        cfg.put16(0x06, 0x0000);
        cfg.put8(0x34, 0x80);
        cfg.put8(0x80, 0x01);
        assert(findPmcsrOffset(cfg) == 0 && readConfigPmcsr(cfg) == 0xffffU);
        assert(cfg.reads16 == 2 && cfg.reads8 == 0);
    }
    // Powered-off / non-existent function returning all-ones at PCI_STATUS: stops immediately in 1 read.
    {
        ConfigSpace cfg;
        std::memset(cfg.bytes, 0xff, sizeof(cfg.bytes));
        assert(findPmcsrOffset(cfg) == 0);
        assert(cfg.reads16 == 1 && cfg.reads8 == 0);
    }
    // PM capability at 0x80 (IPU / NPU layout) and at non-0x80 offsets (0x40, 0x50 -> 0x70 -> 0xd0, and 0xf8 max)
    // with reserved low-2-bit noise on capability pointers masked by & 0xfc.
    {
        ConfigSpace cfg;
        cfg.put16(0x06, PciStatusCapList);
        cfg.put8(0x34, 0x80);
        cfg.put8(0x80, 0x01);
        cfg.put16(0x84, 0x0008);
        assert(findPmcsrOffset(cfg) == 0x84 && readConfigPmcsr(cfg) == 0x0008);
    }
    {
        ConfigSpace cfg;
        cfg.put16(0x06, PciStatusCapList);
        cfg.put8(0x34, 0x53);   // low bits 0b11 -> 0x50 (MSI 0x05)
        cfg.put8(0x50, 0x05);
        cfg.put8(0x51, 0x72);   // low bits 0b10 -> 0x70 (Vendor 0x09)
        cfg.put8(0x70, 0x09);
        cfg.put8(0x71, 0xd1);   // low bits 0b01 -> 0xd0 (PM 0x01)
        cfg.put8(0xd0, 0x01);
        cfg.put16(0xd4, 0x0008);
        assert(findPmcsrOffset(cfg) == 0xd4 && readConfigPmcsr(cfg) == 0x0008);
    }
    {
        ConfigSpace cfg;
        cfg.put16(0x06, PciStatusCapList);
        cfg.put8(0x34, 0x40);
        cfg.put8(0x40, 0x10);   // PCIe
        cfg.put8(0x41, 0xf8);   // highest valid 8-byte PM capability header (PMCSR at 0xfc..0xfd)
        cfg.put8(0xf8, 0x01);
        cfg.put16(0xfc, 0x000b);
        assert(findPmcsrOffset(cfg) == 0xfc && readConfigPmcsr(cfg) == 0x000b);
    }
    // Out-of-range pointers (< 0x40 inside standard header, or 0xfc truncated header whose +4 would wrap) and
    // chains without PCI_CAP_ID_PM return 0 -> unavailable.
    for (uint8_t badPtr : {uint8_t(0x00), uint8_t(0x3c), uint8_t(0xfc)}) {
        ConfigSpace cfg;
        cfg.put16(0x06, PciStatusCapList);
        cfg.put8(0x34, badPtr);
        cfg.put8(badPtr, 0x01);
        assert(findPmcsrOffset(cfg) == 0 && readConfigPmcsr(cfg) == 0xffffU);
    }
    {
        ConfigSpace cfg;
        cfg.put16(0x06, PciStatusCapList);
        cfg.put8(0x34, 0x60);
        cfg.put8(0x60, 0x05);
        cfg.put8(0x61, 0x90);
        cfg.put8(0x90, 0x10);
        cfg.put8(0x91, 0x00);
        assert(findPmcsrOffset(cfg) == 0 && readConfigPmcsr(cfg) == 0xffffU);
    }
    // Corrupt capability cycles (self-loop and 3-node cycle): bounded to PciCapWalkLimit (48) hops.
    {
        ConfigSpace selfLoop;
        selfLoop.put16(0x06, PciStatusCapList);
        selfLoop.put8(0x34, 0x60);
        selfLoop.put8(0x60, 0x05);
        selfLoop.put8(0x61, 0x60);
        assert(findPmcsrOffset(selfLoop) == 0);
        assert(selfLoop.reads8 == 1 + 2 * PciCapWalkLimit);

        ConfigSpace ringLoop;
        ringLoop.put16(0x06, PciStatusCapList);
        ringLoop.put8(0x34, 0x50);
        ringLoop.put8(0x50, 0x05); ringLoop.put8(0x51, 0x70);
        ringLoop.put8(0x70, 0x09); ringLoop.put8(0x71, 0x90);
        ringLoop.put8(0x90, 0x10); ringLoop.put8(0x91, 0x50);
        assert(findPmcsrOffset(ringLoop) == 0);
        assert(ringLoop.reads8 == 1 + 2 * PciCapWalkLimit);
    }
    // End-to-end UnboundD3::apply / restore on an endpoint whose PM capability sits at 0x50 (PMCSR 0x54 != 0x84).
    {
        ConfigPci endpoint;
        endpoint.pmcsrOff = 0x54;
        endpoint.cfg.put16(0x06, PciStatusCapList);
        endpoint.cfg.put8(0x34, 0x40);
        endpoint.cfg.put8(0x40, 0x05);
        endpoint.cfg.put8(0x41, 0x50);
        endpoint.cfg.put8(0x50, 0x01);
        endpoint.cfg.put16(0x54, 0x0008);
        UnboundD3 policy;
        policy.apply(endpoint);
        assert(policy.managed && !policy.failed && policy.pmcsr == 0x000b && endpoint.saves == 1);
        policy.restore(endpoint);
        assert(!policy.managed && !policy.failed && !endpoint.enabled && policy.pmcsr == 0x0008 && endpoint.restores == 1);
    }
}

struct Pci {
    uint16_t pmcsr {8};
    bool enabled {}, refuseD3 {}, refuseD0 {};
    int saves {}, restores {}, saveError {};
    uint16_t read() const { return pmcsr; }
    int enable(unsigned state) {
        assert(state == 3 || state == 0);
        enabled = state != 0;
        return 0;
    }
    int save() {
        assert(enabled && (pmcsr & 3) == 0);
        ++saves;
        if (!refuseD3) pmcsr |= 3;
        return saveError;
    }
    int restore() {
        assert(enabled);
        ++restores;
        if (!refuseD0) pmcsr &= ~3U;
        return 0;
    }
    int ioError() const { return -1; }
};

int main() {
    testCapabilityWalk();
    using bsp::s0ix::UnboundD3;
    Pci pci;
    UnboundD3 policy;
    policy.apply(pci);
    policy.apply(pci);
    assert(policy.managed && policy.pmcsr == 11 && pci.saves == 1);
    pci.pmcsr = 8; // Native PCI restored D0 during a system wake.
    policy.apply(pci);
    assert(pci.saves == 2 && policy.pmcsr == 11);
    policy.restore(pci);
    assert(!policy.managed && !pci.enabled && policy.pmcsr == 8);

    for (uint16_t state : {uint16_t(11), uint16_t(9), uint16_t(0xffff)}) {
        Pci untouched;
        untouched.pmcsr = state;
        UnboundD3 other;
        other.apply(untouched);
        assert(!other.failed && !other.managed);
        assert(!std::strcmp(other.status, state == 0xffff ? "unavailable" : state == 11 ? "already-d3hot" : "other-state"));
        other.restore(untouched);
        assert(!other.managed && !untouched.saves && !untouched.restores);
    }

    // Slot-table guard: accepts the 9 Surface Bus-0 leaves and rejects BIOS SPI (0xa8238086), SOCM SSRAM (0xa87f8086),
    // VoodooI2C's active touchscreen bus (0xa8508086), duplicate entries, and malformed match strings.
    assert(bsp::s0ix::UnboundPciSlotCount == 9 && bsp::s0ix::validUnboundPciTable(bsp::s0ix::UnboundPciPrimaryIds));
    for (const char *excluded : {"0xa8238086", "0xa87f8086", "0xa8508086", "0x645D8086", "645d8086", ""}) {
        const char *const bad[2] = {"0x645d8086", excluded};
        assert(!bsp::s0ix::validUnboundPciTable(bad));
    }
    const char *const dup[2] = {"0xa8788086", "0xa8788086"};
    assert(!bsp::s0ix::validUnboundPciTable(dup));

    for (bool refuse : {false, true}) {
        Pci broken;
        broken.refuseD3 = refuse;
        broken.saveError = refuse ? 0 : -2; // The bridge can enter Doze despite a save error.
        UnboundD3 failure;
        failure.apply(broken);
        failure.apply(broken);
        assert(failure.failed && !failure.managed && !broken.enabled);
        assert(broken.saves == 1 && broken.restores == 1 && broken.pmcsr == 8);
        assert(failure.result == (refuse ? -1 : -2));
    }
    Pci stuck;
    UnboundD3 owner;
    owner.apply(stuck);
    stuck.refuseD0 = true;
    owner.restore(stuck);
    assert(owner.managed && owner.failed && stuck.enabled && owner.result == -1);
    stuck.refuseD0 = false;
    owner.restore(stuck);
    assert(!owner.managed && !stuck.enabled && stuck.restores == 2);
}
