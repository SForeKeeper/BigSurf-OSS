//
//  VoodooI2CPCIController.cpp
//  VoodooI2C
//
//  Created by Alexandre on 02/08/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#include "VoodooI2CPCIController.hpp"
#include "VoodooI2CControllerDriver.hpp"

#define super VoodooI2CController
OSDefineMetaClassAndStructors(VoodooI2CPCIController, VoodooI2CController);

void VoodooI2CPCIController::configurePCI() {
    auto pci_device = physical_device.pci_device;
    IOByteCount offset;
    UInt32 reg;

    /*
     * Make sure I2C Controller is in D0 power state. Some 10th gen firmwares
     * leave the controller disabled and macOS does not set the power state on
     * initial boot.
     * Based on PR #246 (credit @startpenghubingzhou and @phu54321)
     */
    if (pci_device->extendedFindPCICapability(kIOPCIPowerManagementCapability, &offset)) {
        IOLog("%s::%s Setting PCI Power state D0\n", getName(), physical_device.name);
        reg = pci_device->extendedConfigRead32(offset + 4);
        reg = (reg & ~kPCIPMCSPowerStateMask) | kPCIPMCSPowerStateD0;
        pci_device->extendedConfigWrite32(offset + 4, reg);
    }

    pci_device->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
    pci_device->setBusMasterEnable(true);
    pci_device->setMemoryEnable(true);
}

IOReturn VoodooI2CPCIController::getACPIDevice() {
    // Get ACPI device path
    OSObject* acpi_path_object = physical_device.pci_device->copyProperty(kACPIDevicePathKey);
    OSString* acpi_path = OSDynamicCast(OSString, acpi_path_object);
    if (!acpi_path) {
        OSSafeReleaseNULL(acpi_path_object);
        return kIOReturnError;
    }

    // Get ACPI device
    IORegistryEntry* entry = IORegistryEntry::fromPath(acpi_path->getCStringNoCopy());
    acpi_path->release();

    physical_device.acpi_device = OSDynamicCast(IOACPIPlatformDevice, entry);
    if (!physical_device.acpi_device) {
        OSSafeReleaseNULL(entry);
        return kIOReturnError;
    }

    return kIOReturnSuccess;
}

IOReturn VoodooI2CPCIController::setPowerState(unsigned long whichState, IOService* whatDevice) {
    if (whatDevice != this || !powerLock) return kIOPMAckImplied;
    IOLockLock(powerLock);
    pmOn = whichState != 0;
    if (!stopped && !standby.held) applyPowerState(pmOn);
    IOLockUnlock(powerLock);
    return kIOPMAckImplied;
}

void VoodooI2CPCIController::applyPowerState(bool whichState) {

    if (whichState == 0) {  // index of kIOPMPowerOff state in VoodooI2CIOPMPowerStates
        if (physical_device.awake) {
            setProperty("BigSurfLPSSSleepCount",++physical_device.sleeps,32);
            physical_device.awake = false;
            setProperty("BigSurfLPSSReady",false);
            // Linux intel_lpss_suspend: a non-UART LPSS function enters reset
            // before D3; the resume path's LPSS reset sequence deasserts it. The
            // child bus driver has already disabled the core (PM order).
            writeRegister(0, (LPSS_PRIV + LPSS_PRIV_RESETS));
            unmapMemory();
            IOLog("%s::%s Going to sleep\n", getName(), physical_device.name);
        }
    } else {
        if (!physical_device.awake) {
            setProperty("BigSurfLPSSResumeCount",++physical_device.resumes,32);
            setProperty("BigSurfLPSSReady",false);
            configurePCI();
            if (mapMemory() != kIOReturnSuccess || physical_device.mmap->getLength()<0x848) {
                IOLog("%s::%s Could not map memory\n", getName(), physical_device.name);
                setProperty("BigSurfLPSSResumeFailed",true);setProperty("BigSurfLPSSPMFailureCount",++physical_device.failures,32);unmapMemory();
                return;
            }
            skylakeLPSSResetHack();
            // Readback excludes an inaccessible/dead aperture; child must not initialise it.
            if(readRegister(0xfc)!=0x44570140) {
                setProperty("BigSurfLPSSResumeFailed",true);setProperty("BigSurfLPSSPMFailureCount",++physical_device.failures,32);unmapMemory();return;
            }
            physical_device.awake = true;
            setProperty("BigSurfLPSSResumeFailed",false);
            setProperty("BigSurfLPSSReady",true);
            IOLog("%s::%s Woke up\n", getName(), physical_device.name);
        }
    }
}

IOReturn VoodooI2CPCIController::standbyInterval(bool enter, VoodooI2CControllerDriver *bus) {
    IOLockLock(powerLock);
    IOReturn result = standbyLocked(enter, bus);
    IOLockUnlock(powerLock);
    return result;
}

IOReturn VoodooI2CPCIController::standbyLocked(bool enter, VoodooI2CControllerDriver *bus) {
    if (stopped || !physical_device.pci_device) return kIOReturnNotReady;
    if (!enter && !standby.held) return kIOReturnSuccess;
    auto map = physical_device.mmap;
    if (physical_device.awake && !map) return kIOReturnNotReady;
    auto address = map ? map->getPhysicalAddress() : 0;
    auto bar = map ? reinterpret_cast<volatile UInt32 *>(map->getVirtualAddress()) : nullptr;
    auto write = [&](UInt32 value, unsigned offset) { bar[offset / 4] = value; };
    auto delay = [](unsigned ms) { IOSleep(ms); };
    if (enter) {
        bool ok = standby.enter(*physical_device.pci_device, address, false,
            [&](unsigned offset) { return bar[offset / 4]; }, write, delay,
            [&]() { return bus && bus->applyBusPower(false) == kIOReturnSuccess; });
        if (ok || standby.saved) setProperty("BigSurfLPSSReady", false);
        setProperty("BigSurfStandbyEntryPMCSR", standby.pciState.pmcsr, 16);
        return ok ? kIOReturnSuccess : kIOReturnDeviceError;
    }
    bool ok = standby.leave(*physical_device.pci_device, address, write, delay);
    if (!ok) return kIOReturnDeviceError;
    if (pmOn != physical_device.awake) applyPowerState(pmOn);
    setProperty("BigSurfLPSSReady", physical_device.awake);
    auto &pci = standby.pciState;
    if (pci.pmcsrOffset) pci.pmcsr = physical_device.pci_device->configRead16(pci.pmcsrOffset);
    setProperty("BigSurfStandbyExitPMCSR", pci.pmcsr, 16);
    if (pmOn && !physical_device.awake) {
        standby.held = true;
        return kIOReturnNotReady;
    }
    return kIOReturnSuccess;
}

void VoodooI2CPCIController::skylakeLPSSResetHack() {
    // Linux intel_lpss_init_dev: assert reset (write 0), deassert, then program
    // the physical BAR remap.
    UInt64 address = physical_device.mmap->getPhysicalAddress();
    writeRegister(0, (LPSS_PRIV + LPSS_PRIV_RESETS));
    writeRegister((LPSS_PRIV_RESETS_FUNC | LPSS_PRIV_RESETS_IDMA), (LPSS_PRIV + LPSS_PRIV_RESETS));
    writeRegister(static_cast<UInt32>(address), LPSS_PRIV + 0x40);
    writeRegister(static_cast<UInt32>(address >> 32), LPSS_PRIV + 0x44);
}

bool VoodooI2CPCIController::start(IOService* provider) {
    powerLock = IOLockAlloc();
    if (!powerLock || !super::start(provider)) {
        return false;
    }

    physical_device.pci_device = OSDynamicCast(IOPCIDevice, provider);

    if (getACPIDevice() != kIOReturnSuccess) {
        IOLog("%s::%s Could not get ACPI device for PCI provider\n", getName(), physical_device.name);
        return false;
    }

    configurePCI();

    if (mapMemory() != kIOReturnSuccess || physical_device.mmap->getLength()<0x848) {
        IOLog("%s::%s Could not map memory\n", getName(), physical_device.name);
        return false;
    }

    skylakeLPSSResetHack();
    if(readRegister(0xfc)!=0x44570140) {unmapMemory();physical_device.awake=false;return false;}

    if (publishNub() != kIOReturnSuccess) {
        IOLog("%s::%s Could not publish nub\n", getName(), physical_device.name);
        return false;
    }

    setProperty("BigSurfLPSSSleepCount",uint64_t(0),32);
    setProperty("BigSurfLPSSResumeCount",uint64_t(0),32);
    setProperty("BigSurfLPSSPMFailureCount",uint64_t(0),32);
    setProperty("BigSurfLPSSReady",true);
    setProperty("BigSurfLPSSResumeFailed",false);
    registerService();

    return true;
}

void VoodooI2CPCIController::stop(IOService* provider) {
    IOLockLock(powerLock);
    if (standby.held) standbyLocked(false);
    stopped = true;
    IOLockUnlock(powerLock);
    OSSafeReleaseNULL(physical_device.acpi_device);
    super::stop(provider);
}

void VoodooI2CPCIController::free() {
    if (powerLock) IOLockFree(powerLock);
    super::free();
}
