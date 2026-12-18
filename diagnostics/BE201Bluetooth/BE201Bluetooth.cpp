// SPDX-License-Identifier: GPL-2.0-or-later
#include "BE201Bluetooth.hpp"
#include "ProbeCore.hpp"
#include "ActiveTransport.hpp"
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
OSDefineMetaClassAndStructors(BigSurfBE201Bluetooth, IOService)
uint32_t BigSurfBE201Bluetooth::readRegister(size_t offset) const {
    if (!bar || !be201bt::validRegister(bar->getLength(), offset)) return UINT32_MAX;
    return OSReadLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()), offset);
}
bool BigSurfBE201Bluetooth::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || !be201bt::identity(pci->configRead16(kIOPCIConfigVendorID),
                                 pci->configRead16(kIOPCIConfigDeviceID))) return false;
    if (!pci->open(this)) return false;
    opened = true;
    setProperty("ProbeStage", "pci-attached");
    setProperty("HCITransportReady", false);
    setProperty("FirmwareUploaded", false);
    setProperty("DesktopBluetoothReady", false);
    setProperty("ProbeLimit", "BAR snapshot only; no DMA, interrupts or firmware writes");
    setProperty("SubsystemVendor", pci->configRead16(kIOPCIConfigSubSystemVendorID), 16);
    setProperty("SubsystemDevice", pci->configRead16(kIOPCIConfigSubSystemID), 16);
    setProperty("PCIRevision", pci->configRead8(kIOPCIConfigRevisionID), 8);
    const uint16_t command = pci->configRead16(kIOPCIConfigCommand);
    memoryWasEnabled = (command & 2) != 0;
    if (!memoryWasEnabled) {
        pci->setMemoryEnable(true);
        memoryChanged = true;
        if (!(pci->configRead16(kIOPCIConfigCommand) & 2)) {
            setProperty("ProbeStage", "memory-decode-unavailable");
            releaseResources();
            return false;
        }
    }
    bar = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar || bar->getLength() < be201bt::RequiredBARLength) {
        setProperty("ProbeStage", "bar0-unavailable-or-short");
        releaseResources();
        return false;
    }
    setProperty("BAR0Length", static_cast<unsigned long long>(bar->getLength()), 64);
    const uint32_t revision = readRegister(be201bt::HardwareRevision);
    const uint32_t boot = readRegister(be201bt::BootStage);
    setProperty("HardwareRevision", revision, 32);
    setProperty("RadioRevision", readRegister(be201bt::RadioRevision), 32);
    setProperty("FunctionControl", readRegister(be201bt::FunctionControl), 32);
    setProperty("BootStageRaw", boot, 32);
    setProperty("BootImage", be201bt::bootImage(boot));
    setProperty("IPCStatus", readRegister(be201bt::IPCStatus), 32);
    setProperty("ImageResponse", readRegister(be201bt::ImageResponse), 32);
    const bool accessible = revision != UINT32_MAX && boot != UINT32_MAX;
    setProperty("ProbeStage", accessible ? "bar-snapshot-complete" : "bar-inaccessible");
    IOLog("BigSurfBE201Bluetooth: rev=0x%08x boot=0x%08x image=%s; initial BAR snapshot\n",
          revision, boot, be201bt::bootImage(boot));
    int active=0;
    PE_parse_boot_argn("be201bt-active", &active, sizeof(active));
    setProperty("ActiveTransportRequested", active == 1);
    if (active == 1 && accessible) {
        transport = new BE201ActiveTransport;
        if (transport) {
            setProperty("ProbeLimit", "one-shot HCI/optional firmware diagnostic; no desktop Bluetooth");
            transport->run(this,pci,bar);
            transport->finish();
            delete transport; transport=nullptr;
        } else setProperty("ProbeStage", "transport-allocation-failed");
    }
    // Active transactions, if requested, have been stopped before unmapping.
    // The default snapshot does not publish DMA or acknowledge interrupts.
    // Restore memory decode if this probe enabled it.
    releaseResources();
    registerService();
    return true;
}
void BigSurfBE201Bluetooth::transportInterrupt() {
    if (transport) transport->handle();
}
void BigSurfBE201Bluetooth::releaseResources() {
    if (transport) { transport->finish(); delete transport; transport=nullptr; }
    if (bar) { bar->release(); bar = nullptr; }
    if (pci && memoryChanged) { pci->setMemoryEnable(memoryWasEnabled); memoryChanged = false; }
    if (pci && opened) { pci->close(this); opened = false; }
}
void BigSurfBE201Bluetooth::stop(IOService *provider) {
    releaseResources();
    IOService::stop(provider);
}
void BigSurfBE201Bluetooth::free() {
    releaseResources();
    IOService::free();
}
