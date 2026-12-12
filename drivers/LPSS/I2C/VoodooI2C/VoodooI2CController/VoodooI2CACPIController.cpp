//
//  VoodooI2CACPIController.cpp
//  VoodooI2C
//
//  Created by Alexandre on 02/08/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#include "VoodooI2CACPIController.hpp"
#include "VoodooI2CControllerConstants.hpp"

#define super VoodooI2CController
OSDefineMetaClassAndStructors(VoodooI2CACPIController, VoodooI2CController);

#define LPSS_PRIVATE_CLOCK_GATING       0x800

void VoodooI2CACPIController::setClkGating(VoodooI2CState enabled) {
    if (!legacy_intel_lpss)
        return;

    writeRegister(enabled, LPSS_PRIVATE_CLOCK_GATING);
}

IOReturn VoodooI2CACPIController::setACPIPowerState(VoodooI2CState enabled) {
    const char *method=enabled ? "_PS0" : "_PS3";
    IOReturn result=physical_device.acpi_device->evaluateObject(method);
    // Power methods are optional; an existing method's execution failure is not.
    return result==kIOReturnNotFound ? kIOReturnSuccess : result;
}

IOReturn VoodooI2CACPIController::setPowerState(unsigned long whichState, IOService * whatDevice) {
    if (whatDevice != this)
        return kIOPMAckImplied;

    if (whichState == 0) {  // index of kIOPMPowerOff state in VoodooI2CIOPMPowerStates
        if (physical_device.awake) {
            physical_device.awake = false;
            setClkGating(kVoodooI2CStateOff);
            unmapMemory();
            setACPIPowerState(kVoodooI2CStateOff);
            IOLog("%s::%s Going to sleep\n", getName(), physical_device.name);
        }
    } else {
        if (!physical_device.awake) {
            if(setACPIPowerState(kVoodooI2CStateOn)!=kIOReturnSuccess) return kIOPMAckImplied;
            if (mapMemory() != kIOReturnSuccess) {
                IOLog("%s::%s Could not map memory\n", getName(), physical_device.name);
                return kIOPMAckImplied;
            }
            setClkGating(kVoodooI2CStateOn);
            physical_device.awake = true;
            IOLog("%s::%s Woke up\n", getName(), physical_device.name);
        }
    }
    return kIOPMAckImplied;
}

bool VoodooI2CACPIController::start(IOService* provider) {
    if (!super::start(provider)) {
        return false;
    }

    legacy_intel_lpss = getProperty(kI2CPropIntelLpssKey) != nullptr;
    physical_device.acpi_device = OSDynamicCast(IOACPIPlatformDevice, provider);
    setACPIPowerState(kVoodooI2CStateOn);

    if (mapMemory() != kIOReturnSuccess) {
        IOLog("%s::%s Could not map memory\n", getName(), physical_device.name);
        return false;
    }

    setClkGating(kVoodooI2CStateOn);

    if (publishNub() != kIOReturnSuccess) {
        IOLog("%s::%s Could not publish nub\n", getName(), physical_device.name);
        return false;
    }

    registerService();

    return true;
}

void VoodooI2CACPIController::stop(IOService* provider) {
    setClkGating(kVoodooI2CStateOff);
    setACPIPowerState(kVoodooI2CStateOff);

    super::stop(provider);
}
