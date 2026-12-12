// NHI half of the host fixture. The device follows production DMA addresses
// and doorbells; individual tests provide the config-space contents.
#pragma once
#include "../NativeControl.hpp"
#include <array>
#include <cassert>
#include <cstring>
#include <vector>

namespace {
using namespace bstb::native;
// Castagnoli lookup-table oracle for frames varied by the simulated router.
void checksum(std::vector<uint8_t> &p) {
    uint32_t table[256];
    for (unsigned i = 0; i < 256; ++i) {
        uint32_t v = i;
        for (unsigned b = 0; b < 8; ++b) v = v & 1 ? 0x82f63b78 ^ (v >> 1) : v >> 1;
        table[i] = v;
    }
    uint32_t sum = ~0U;
    for (size_t i = 0; i < p.size() - 4; ++i) sum = table[(p[i] ^ sum) & 255] ^ (sum >> 8);
    for (unsigned i = 0; i < 4; ++i) p[p.size() - 4 + i] = uint8_t(~sum >> (24 - 8*i));
}
struct Device {
    static constexpr uint64_t Address = 0x120000000ULL;
    Pool dma {};
    Control ctl {};
    std::array<uint32_t, 0x40000 / 4> csr {};
    bool frameAllocationFails = false;
    Control::Pending *allocateFrame() { return frameAllocationFails ? nullptr : new Control::Pending; }
    void freeFrame(Control::Pending *item) { delete item; }
    bool barOffline = false, inheritedRxBusy = false;
    unsigned tx = 0, rx = 0, notifyReads = 0, txDoorbells = 0, rxDoorbells = 0;
    Device(bool msix = false, bool start = true) {
        csr[0x39640 / 4] = 33; // RX0 notify is bit 1 of the second DWORD
        ctl.msix = msix;
        ctl.pool = &dma;
        ctl.deviceBase = Address;
        if (!start) return;
        assert(ctl.start(*this));
        assert(csr[3] == 10 && csr[(0x8000+12)/4] == 0x0100000a);
        assert(csr[0x19800/4] == 0xc0000000 && csr[0x29800/4] == 0xc0000000);
        assert(csr[0x29804/4] == ~0U && rxDoorbells == 10 && csr[0x8008/4] == 9);
        assert(csr[0x38200/4] == 1 && csr[0x38204/4] == 2);
        if (msix) assert(csr[0x38c50/4] == 0x10 && (csr[0x39864/4] & 4));
    }
    uint32_t read(unsigned reg) {
        if (barOffline) return ~0U;
        uint32_t v = csr.at(reg/4);
        if (reg >= 0x37800 && reg < 0x37810) { ++notifyReads; csr[reg/4] = 0; }
        return v;
    }
    void write(unsigned reg, uint32_t v) {
        if (barOffline) return;
        assert(reg != 0x39898 || !(v & 1)); // NHI host reset would tear down the boot fabric.
        if (reg == 0x19800 && !v) tx = 0;
        if (reg == 0x29800 && !v && inheritedRxBusy) return;
        if (reg == 0x29800 && !v) rx = 0;
        if (reg == 8) { assert(!(v & 0xffff)); ++txDoorbells; }
        if (reg == 0x8008) { assert(!(v >> 16)); ++rxDoorbells; }
        csr.at(reg/4) = v;
    }
    uint8_t *resolve(uint64_t addr, unsigned size) {
        assert(addr >= Address && addr - Address <= sizeof(dma) - size);
        return reinterpret_cast<uint8_t *>(&dma) + (addr - Address);
    }
    ring_desc &desc(unsigned base, unsigned index) {
        uint64_t addr = csr[base / 4] | uint64_t(csr[base / 4 + 1]) << 32;
        return *reinterpret_cast<ring_desc *>(resolve(addr + index * 16, 16));
    }
    std::vector<uint8_t> transmit(unsigned type) {
        assert(csr[0x19800/4] & 0x80000000U);
        assert(tx != csr[2] >> 16);
        auto &d = desc(0, tx);
        assert(d.flags == 12 && d.sof == type && d.eof == type && d.time == 0);
        auto *p = resolve(d.phys, d.length);
        std::vector<uint8_t> frame(p, p + d.length);
        d.flags = static_cast<ring_desc_flags>(2);
        tx = (tx + 1) % 10;
        csr[0x37800/4] |= 1;
        return frame;
    }
    void deliver(const std::vector<uint8_t> &frame, unsigned type = 1, unsigned sof = 0) {
        assert(csr[0x29800/4] & 0x80000000U);
        assert(rx != (csr[0x8008/4] & 0xffff));
        auto &d = desc(0x8000, rx);
        assert(d.flags == 12 && frame.size() <= 256);
        memcpy(resolve(d.phys, unsigned(frame.size())), frame.data(), frame.size());
        d.length = unsigned(frame.size()); d.sof = sof; d.eof = type;
        d.flags = static_cast<ring_desc_flags>(2);
        rx = (rx + 1) % 10;
        csr[0x37804/4] |= 2;
    }
    void readRoot() { assert(ctl.begin(*this, TB_CFG_SWITCH, 0, 0, 5)); }
    void irq(unsigned bits = 3) { ctl.interrupt(*this, bits); }
};
} // namespace
