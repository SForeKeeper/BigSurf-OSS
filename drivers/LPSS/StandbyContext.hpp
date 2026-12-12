// Private LPSS image owned by the adapter's power lock. BigSurfPower invokes
// the child before D3 and waits for a decoded mapping before releasing it.
#pragma once
#include "../../kexts/BigSurfPower/StandbyPeer.hpp"

namespace BigSurfLPSS {
struct StandbyContext {
    bsp::StandbyPciState pciState {};
    uint32_t registers[64] {};
    bool saved {}, held {}, alreadyD3 {};

    template<class Pci>
    bool mapped(Pci &pci, uint64_t address, uint32_t bar, uint16_t command) const {
        if (!address || command == 0xffff || !(command & bsp::StandbyPciCommandMemory)) return false;
        if (bar == 0xffffffff || (bar & 1)) return false;
        uint64_t base = bar & bsp::StandbyPciBarAddressMask;
        if ((bar & 6) == 4) base |= uint64_t(pci.configRead32(bsp::StandbyPciBar0 + 4)) << 32;
        return base == address;
    }

    // An unmapped, runtime-suspended function either already occupies D3 or
    // needs just the PCI transition. Its native owner has already reset it.
    template<class Pci, class Read, class Write, class Delay, class Quiesce>
    bool enter(Pci &pci, uint64_t address, bool uart, Read read, Write write, Delay delay, Quiesce quiesce) {
        if (held) return false;
        held = true;
        if (!address) {
            pciState.pmcsrOffset = bsp::findStandbyPmcsr(pci);
            pciState.pmcsr = pciState.pmcsrOffset ? pci.configRead16(pciState.pmcsrOffset) : 0xffff;
            alreadyD3 = pciState.pmcsr != 0xffff && (pciState.pmcsr & 3) == 3;
            if (alreadyD3) return true;
        }
        return pciState.enterPrepared(pci, delay, [&](uint32_t bar, uint16_t command) {
            return !address || mapped(pci, address, bar, command);
        }, [&]() {
            if (!address) return true;
            if (!quiesce()) return false;
            // intel_lpss_suspend saves 64 DWORDs and only asserts I2C reset.
            for (unsigned i = 0; i < 64; ++i) registers[i] = read(0x200 + 4 * i);
            if (!uart) write(0, 0x204);
            saved = true;
            return true;
        });
    }

    template<class Pci, class Write, class Delay>
    bool leave(Pci &pci, uint64_t address, Write write, Delay delay) {
        if (!held) return true;
        if (!alreadyD3) {
            if (!pci.lockForArbitration()) return false;
            bool ok = pciState.restoreLocked(pci, false, delay);
            // A failed entry may have no PCI shadow. Even then the mapping
            // must decode before we release either the bus or its clients.
            if (ok && address) ok = mapped(pci, address, pci.configRead32(bsp::StandbyPciBar0),
                                           pci.configRead16(bsp::StandbyPciCommand));
            if (ok && saved) {
                write(7, 0x204);
                for (unsigned i = 0; i < 64; ++i) write(registers[i], 0x200 + 4 * i);
            }
            pci.unlockForArbitration();
            if (!ok) return false;
        }
        held = saved = alreadyD3 = false;
        return true;
    }
};
}
