// SPDX-License-Identifier: BSD-3-Clause
// Register double for the Lunar Lake HDA controller as Audio A2 sees it: GCTL with
// a CRST that follows writes after a configurable number of reads, a capability
// chain, the Multi-Link block with five links (HDA, SSP, DMIC, SoundWire, UAOL)
// and the PCI CGCTL register. Counts every access.
#pragma once
#include "../HdaController.hpp"
#include <map>
#include <vector>

namespace HdaModel {
using namespace BigSurfAudio;

struct Access { char kind; uint32_t offset; uint32_t value; unsigned width; };

struct Controller : Mmio, PciConfig, Delay {
    std::map<uint32_t, uint32_t> regs;
    std::vector<Access> trace;
    unsigned operations = 0, pciOperations = 0, sleeps = 0;
    uint64_t clock = 0;
    // CRST: reads until a written value shows; -1 = never follows (stuck).
    int crstLatency = 2, crstEnterLatency = -2;   // -2: same as crstLatency
    int pending = 0;
    uint32_t crstTarget = 1, crst = 1;   // firmware leaves the controller out of reset
    uint32_t cgctl = 0x0000004c;
    std::vector<uint32_t> cgctlWrites;

    static constexpr uint32_t ML = 0x0c00;
    uint32_t mlLink(unsigned i) const { return ML + Hda::ML_BASE + Hda::ML_INTERVAL * i; }

    Controller() {
        regs[Hda::GCAP] = 0x00019701;   // OSS 9, ISS 7, 64OK, VMIN 1, VMAJ 0
        regs[Hda::LLCH] = 0x0800;
        // PP at 0x800 -> SPIB 0x700 -> DRSM 0x500 -> ML 0xc00 -> GTS 0x400 -> end
        regs[0x0800] = (Hda::CAP_PP << 16) | 0x0700;
        regs[0x0700] = (Hda::CAP_SPIB << 16) | 0x0500;
        regs[0x0500] = (Hda::CAP_DRSM << 16) | 0x0c00;
        regs[0x0c00] = (Hda::CAP_ML << 16) | 0x0400;
        regs[0x0400] = (Hda::CAP_GTS << 16) | 0x0000;
        regs[ML + Hda::ML_MLCD] = 4;
        link(0, 0x00000001, 0, 0x0001);                                  // HDA link, LSDIID 1
        link(1, Hda::ML_LCAP_ALT | (2u << 20), 0xc0000000u | 0x28000);   // SSP, 3 sublinks
        link(2, Hda::ML_LCAP_ALT, 0xc1000000u | 0x10000);                // DMIC
        link(3, Hda::ML_LCAP_ALT | (3u << 20), 0x00000000u | 0x30000);   // SoundWire, 4 sublinks
        link(4, Hda::ML_LCAP_ALT, 0xc2000000u | 0x2c000);                // UAOL
    }
    void link(unsigned i, uint32_t lcap, uint32_t leptr, uint16_t lsdiid = 0) {
        regs[mlLink(i) + Hda::ML_LCAP] = lcap;
        regs[mlLink(i) + Hda::ML_LEPTR] = leptr;
        regs[mlLink(i) + Hda::ML_LSDIID] = lsdiid;
    }

    uint32_t read32(uint32_t o) override {
        ++operations;
        uint32_t v = regs.count(o) ? regs[o] : 0;
        if (o == Hda::GCTL) {
            if (pending > 0 && --pending == 0) crst = crstTarget;
            v = (v & ~Hda::GCTL_CRST) | crst;
        }
        trace.push_back({'R', o, v, 32});
        return v;
    }
    uint16_t read16(uint32_t o) override {
        ++operations;
        const uint32_t word = regs.count(o & ~3u) ? regs[o & ~3u] : 0;
        const uint16_t v = (o & 2) ? uint16_t(word >> 16) : uint16_t(word);
        trace.push_back({'R', o, v, 16});
        return v;
    }
    void write32(uint32_t o, uint32_t v) override {
        ++operations;
        trace.push_back({'W', o, v, 32});
        if (o == Hda::GCTL) {
            const uint32_t target = v & Hda::GCTL_CRST;
            const int latency = (!target && crstEnterLatency != -2) ? crstEnterLatency : crstLatency;
            crstTarget = target;
            pending = latency < 0 ? -1 : latency;
            if (latency == 0) crst = target;
            regs[o] = v & ~Hda::GCTL_CRST;
            return;
        }
        regs[o] = v;
    }
    void write16(uint32_t o, uint16_t v) override {
        ++operations;
        trace.push_back({'W', o, v, 16});
    }
    uint8_t read8(uint32_t o) override {   // no A2 path reads bytes
        ++operations;
        trace.push_back({'R', o, 0, 8});
        return 0;
    }
    void write8(uint32_t o, uint8_t v) override {
        ++operations;
        trace.push_back({'W', o, v, 8});
    }
    std::map<uint8_t, uint32_t> pci;   // other config dwords (TCSEL/PGCTL at 0x44)
    std::vector<std::pair<uint8_t, uint32_t>> pciWrites;
    uint32_t read32(uint8_t o) override {
        ++pciOperations;
        return o == Hda::PCI_CGCTL ? cgctl : (pci.count(o) ? pci[o] : 0);
    }
    void write32(uint8_t o, uint32_t v) override {
        ++pciOperations;
        pciWrites.push_back({o, v});
        if (o == Hda::PCI_CGCTL) { cgctl = v; cgctlWrites.push_back(v); }
        else pci[o] = v;
    }
    void sleep(uint32_t minUs, uint32_t) override { ++sleeps; clock += minUs; }
    uint64_t nowUs() override { return clock; }

    bool touched(uint32_t from, uint32_t to) const {
        for (const Access &a : trace) if (a.offset >= from && a.offset < to) return true;
        return false;
    }
    unsigned writes(uint32_t o) const {
        unsigned n = 0;
        for (const Access &a : trace) if (a.kind == 'W' && a.offset == o) ++n;
        return n;
    }
};

}  // namespace HdaModel
