// SPDX-License-Identifier: BSD-3-Clause
#include "BE201WiFi.hpp"
#include "BootCore.hpp"
#include <libkern/OSByteOrder.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <libkern/c++/OSData.h>

OSDefineMetaClassAndStructors(BigSurfBE201WiFi, IOService)

namespace {
struct RegisterIO {
    volatile void *base;
    uint32_t read(uint32_t offset) { return OSReadLittleInt32(base, offset); }
    void write(uint32_t offset, uint32_t value) { OSWriteLittleInt32(base, offset, value); OSSynchronizeIO(); }
    void delay(unsigned usec) { IODelay(usec); }
};
}

IOService *BigSurfBE201WiFi::probe(IOService *provider, SInt32 *score) {
    auto *device = OSDynamicCast(IOPCIDevice, provider);
    if (!device || !be201::target(device->configRead16(kIOPCIConfigVendorID),
                                  device->configRead16(kIOPCIConfigDeviceID))) return nullptr;
    return IOService::probe(provider, score);
}

bool BigSurfBE201WiFi::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || !pci->open(this)) { pci = nullptr; return false; }
    opened = true;
    dma.mapper = IOMapper::copyMapperForDevice(pci);
    // Do not enable memory decode or bus mastering: this phase observes the
    // firmware-provided PCI state and cannot safely launch an incomplete DMA engine.
    const uint16_t command = pci->configRead16(kIOPCIConfigCommand);
    int bootRequested=0;
    PE_parse_boot_argn("bigsurf-wifi-boot",&bootRequested,sizeof(bootRequested));
    if(bootRequested==1 && !(command&2)) {
        pci->setMemoryEnable(true);
        enabledMemory=(pci->configRead16(kIOPCIConfigCommand)&2)!=0;
    }
    setProperty("PCIVendor", pci->configRead16(kIOPCIConfigVendorID), 16);
    setProperty("PCIDevice", pci->configRead16(kIOPCIConfigDeviceID), 16);
    setProperty("PCISubsystemVendor", pci->configRead16(kIOPCIConfigSubSystemVendorID), 16);
    setProperty("PCISubsystemDevice", pci->configRead16(kIOPCIConfigSubSystemID), 16);
    setProperty("PCICommand", command, 16);
    if (!getProperty("FirmwareName")) setProperty("FirmwareName", "none-embedded");
    setProperty("PNVMBaseline", "iwlwifi-bz-b0-fm-c0.pnvm");
    setProperty("FirmwareAlive", false);
    setProperty("PNVMComplete", false);
    setProperty("FirmwareRunning", false);
    setProperty("NetworkInterfacePublished", false);
    setProperty("Stage", "pci-identified");
    if (auto *firmware = OSDynamicCast(OSData, getProperty("FirmwareImage"))) {
        be201::Image image;
        const auto result = be201::inspect(static_cast<const uint8_t *>(firmware->getBytesNoCopy()),
                                          firmware->getLength(), image);
        setProperty("FirmwareValidationResult", static_cast<uint32_t>(result), 32);
        setProperty("FirmwareCore", image.core, 32);
        setProperty("FirmwareIMLBytes", static_cast<uint64_t>(image.imlLength), 64);
        setProperty("FirmwareRuntimeSections", image.sections, 32);
        setProperty("FirmwareAliveNotificationVersion", image.aliveVersion, 8);
        setProperty("FirmwareValidated", result == be201::Result::Valid);
    } else setProperty("FirmwareValidated", false);
    // Config-space observations only (ECAM). A probe-only boot with BAR0 reads
    // froze the Surface (#59), so register access needs an explicit flag and
    // a device in D0.
    uint8_t pmOffset = 0;
    uint16_t pmcsr = 0xffff;
    if (pci->findPCICapability(kIOPCIPowerManagementCapability, &pmOffset) && pmOffset)
        pmcsr = pci->configRead16(pmOffset + 4);
    setProperty("PCIPowerManagementOffset", pmOffset, 8);
    setProperty("PCIPMCSR", pmcsr, 16);
    setProperty("PCIBAR0Low", pci->configRead32(kIOPCIConfigBaseAddress0), 32);
    setProperty("PCIBAR0High", pci->configRead32(kIOPCIConfigBaseAddress1), 32);
    const bool inD0 = pmcsr != 0xffff && (pmcsr & 3) == 0;
    int flag = 0, mmioRequested = 0;
    static const char *const mmioFlags[] = {"bigsurf-wifi-mmio", "bigsurf-wifi-wake", "bigsurf-wifi-reset", "bigsurf-wifi-boot"};
    for (const char *name : mmioFlags)
        if (PE_parse_boot_argn(name, &flag, sizeof(flag)) && flag == 1) mmioRequested = 1;
    IOLog("BE201WiFi: config command=0x%04x pmcsr=0x%04x mmio=%s\n", command, pmcsr,
          !mmioRequested ? "not-requested" : inD0 ? "requested" : "refused-not-D0");
    setProperty("Stage", "pci-config-identified");
    if (!mmioRequested) setProperty("MMIOAccess", "not-requested");
    else if (!inD0) { setProperty("MMIOAccess", "refused-not-D0"); setProperty("Stage", "device-not-d0"); }
    else if (pci->configRead16(kIOPCIConfigCommand) & 2) {
        setProperty("MMIOAccess", "requested");
        IOLog("BE201WiFi: reading BAR0 HW_REV/RF_ID\n");
        bar = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
        if (bar && bar->getLength() >= 0xa0) {
            auto base = reinterpret_cast<volatile void *>(bar->getVirtualAddress());
            const uint32_t rev = OSReadLittleInt32(base, 0x28);
            const uint32_t rf = OSReadLittleInt32(base, 0x9c);
            setProperty("RawHWRevision", rev, 32);
            setProperty("RawRFID", rf, 32);
            IOLog("BE201WiFi: HW_REV=0x%08x RF_ID=0x%08x\n", rev, rf);
            setProperty("Stage", rev == 0xffffffff || rf == 0xffffffff ?
                        "mmio-unavailable" : "mmio-identity-read");
            int reset = 0;
            if (PE_parse_boot_argn("bigsurf-wifi-reset", &reset, sizeof(reset)) && reset == 1) {
                if (command & 4) setProperty("ResetBlocked", "pci-bus-master-already-enabled");
                else if (rev != UINT32_MAX && rf != UINT32_MAX) {
                    RegisterIO io {base};
                    const auto result = be201::resetAndActivate(io);
                    setProperty("ResetResult", static_cast<uint32_t>(result), 32);
                    setProperty("ResetActivationReady", result == be201::ResetResult::Ready);
                    setProperty("Stage", result == be201::ResetResult::Ready ? "bz-reset-activation-confirmed" : "bz-reset-activation-failed");
                }
            }
            int wake = 0;
            if (PE_parse_boot_argn("bigsurf-wifi-wake", &wake, sizeof(wake)) && wake == 1 &&
                rev != UINT32_MAX && rf != UINT32_MAX) {
                RegisterIO io {base};
                const auto result = be201::wake(io);
                setProperty("WakeResult", static_cast<uint32_t>(result), 32);
                setProperty("Stage", result == be201::WakeResult::Ready ? "bz-mac-access-confirmed" :
                            result == be201::WakeResult::Busy ? "bz-mac-access-already-owned" :
                            result == be201::WakeResult::Removed ? "device-inaccessible" : "bz-mac-access-timeout");
            }
        } else setProperty("Stage", "bar0-unavailable");
    } else setProperty("Stage", "memory-decode-disabled");
    setProperty("BlockedAt", "firmware-startup-disabled");
    int prepare = 0;
    if (PE_parse_boot_argn("bigsurf-wifi-dma", &prepare, sizeof(prepare)) && prepare == 1) {
        const bool mapped = dma.allocate();
        setProperty("DmaMappingsPrepared", mapped);
        setProperty("DmaAddressesPublishedToHardware", false);
        setProperty("RxTransferDescriptorsPrepared", mapped ? be201::BootDma::RxCount : 0, 32);
        if (mapped) {
            setProperty("Stage", "dma-layout-prepared-not-started");
            loop = IOWorkLoop::workLoop();
            if (loop) interrupt = IOInterruptEventSource::interruptEventSource(this, interruptAction, pci, 0);
            if (interrupt && loop->addEventSource(interrupt) == kIOReturnSuccess) {
                interruptAdded = true;
                // Registration proves OS routing resources can be acquired;
                // hardware cause routing is deliberately not configured yet.
                interrupt->disable();
            }
            setProperty("InterruptSourceRegistered", interruptAdded);
            setProperty("InterruptSourceEnabled", false);
            setProperty("BlockedAt", "firmware-startup-disabled");
        } else setProperty("Stage", "dma-mapping-failed");
    }
    setProperty("MissingComponents", "MSI delivery verification; PHY/regulatory initialization; scan/association/data path; power management");
    int boot=0;
    if(PE_parse_boot_argn("bigsurf-wifi-boot",&boot,sizeof(boot)) && boot==1)bootFirmware();
    IOLog("BigSurfBE201WiFi: staged diagnostic complete; inspect Stage/FirmwareAlive/PNVMComplete\n");
    registerService();
    return true;
}

void BigSurfBE201WiFi::releaseResources() {
    if (interrupt) {
        interrupt->disable();
        if (loop && interruptAdded) loop->removeEventSource(interrupt);
        interrupt->release(); interrupt = nullptr; interruptAdded = false;
    }
    if (loop) { loop->release(); loop = nullptr; }
    dma.release();
    if (dma.mapper && !dma.exposed) { dma.mapper->release(); dma.mapper = nullptr; }
    if (bar) { bar->release(); bar = nullptr; }
    if (enabledMemory && pci) {pci->setMemoryEnable(false);enabledMemory=false;}
    if (opened && pci) pci->close(this);
    opened = false; pci = nullptr;
}
void BigSurfBE201WiFi::interruptAction(OSObject *owner, IOInterruptEventSource *source, int count) {
    // Defensive only: this source remains disabled until hardware cause mapping
    // and acknowledgement are implemented. Never spin on an unacknowledged IRQ.
    source->disable();
    if (auto *self = OSDynamicCast(BigSurfBE201WiFi, owner))
        self->setProperty("UnexpectedInterruptCount", static_cast<uint32_t>(count), 32);
}
void BigSurfBE201WiFi::stop(IOService *provider) {
    releaseResources();
    IOService::stop(provider);
}
