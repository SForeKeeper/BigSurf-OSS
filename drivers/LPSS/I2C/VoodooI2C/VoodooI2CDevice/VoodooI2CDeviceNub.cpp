//
//  VoodooI2CDeviceNub.cpp
//  VoodooI2C
//
//  Created by Alexandre on 07/08/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#include "../VoodooI2CController/VoodooI2CControllerDriver.hpp"
#include "VoodooI2CDeviceNub.hpp"

#include <Availability.h>
#include "../../Dependencies/BigSurfIdentity.hpp"
#include "../../Dependencies/BigSurfInterrupt.hpp"
#include "../../../GPIO/SurfaceTouchRoute.hpp"

#ifndef __ACIDANTHERA_MAC_SDK
#error "This kext SDK is unsupported. Download from https://github.com/acidanthera/MacKernelSDK"
#endif

#define super IOService
OSDefineMetaClassAndStructors(VoodooI2CDeviceNub, IOService);

bool VoodooI2CDeviceNub::attach(IOService* provider, IOService* child) {
    const char *interruptMode = nullptr;

    if (!super::attach(provider))
        return false;

    controller_name = provider->getName();
    setProperty("acpi-device", child);
    acpi_device = OSDynamicCast(IOACPIPlatformDevice, child);

    if (!acpi_device) {
        IOLog("%s::%s Could not get ACPI device\n", controller_name, child->getName());
        return false;
    }

    controller = OSDynamicCast(VoodooI2CControllerDriver, provider);

    if (!controller) {
        IOLog("%s::%s Could not get controller\n", controller_name, child->getName());
        return false;
    }

    if (getDeviceResources() != kIOReturnSuccess) {
        IOLog("%s::%s Could not get device resources\n", controller_name, child->getName());
        return false;
    }

    if (has_gpio_interrupts) {
        interruptMode = "GPIO";
    } else if (has_apic_interrupts) {
        interruptMode = "APIC";
    } else {
        interruptMode = "Polling";
    }

    setProperty("Interrupt Mode", interruptMode);
    setName(child->getName());

    return true;
}

IOReturn VoodooI2CDeviceNub::disableInterrupt(int source) {
    if (has_gpio_interrupts) {
        return gpio_controller?gpio_controller->disableInterrupt(gpio_pin):kIOReturnNotReady;
    } else {
        return acpi_device->disableInterrupt(source);
    }
}

IOReturn VoodooI2CDeviceNub::enableInterrupt(int source) {
    const IOReturn result=has_gpio_interrupts?
        (gpio_controller?gpio_controller->enableInterrupt(gpio_pin):kIOReturnNotReady):
        acpi_device->enableInterrupt(source);
    setProperty("BigSurfInterruptEnableStatus",UInt32(result),32);
    return result;
}

IOReturn VoodooI2CDeviceNub::evaluateDSM(const char *uuid, UInt32 index, OSObject **result) {
    IOReturn ret;
    uuid_t guid;
    uuid_parse(uuid, guid);

    // convert to mixed-endian
    *(reinterpret_cast<uint32_t *>(guid)) = OSSwapInt32(*(reinterpret_cast<uint32_t *>(guid)));
    *(reinterpret_cast<uint16_t *>(guid) + 2) = OSSwapInt16(*(reinterpret_cast<uint16_t *>(guid) + 2));
    *(reinterpret_cast<uint16_t *>(guid) + 3) = OSSwapInt16(*(reinterpret_cast<uint16_t *>(guid) + 3));

    OSObject *params[] = {
        OSData::withBytes(guid, 16),
        OSNumber::withNumber(I2C_DSM_REVISION, 32),
        OSNumber::withNumber(index, 32),
        OSArray::withCapacity(1),
    };

    ret = acpi_device->evaluateObject("XDSM", result, params, 4);
    if (ret != kIOReturnSuccess) {
        ret = acpi_device->evaluateObject("_DSM", result, params, 4);
    } else {
        IOLog("%s::%s Warning: support for XDSM method is deprecated and will be removed in a future release, please remove related rename.\n", controller_name, getName());
    }

    params[0]->release();
    params[1]->release();
    params[2]->release();
    params[3]->release();
    return ret;
}

IOReturn VoodooI2CDeviceNub::getDeviceResourcesDSM(UInt32 index, OSObject **result) {
    if (evaluateDSM(I2C_DSM_TP7G, DSM_SUPPORT_INDEX, result) != kIOReturnSuccess) {
        IOLog("%s::%s Could not find suitable _DSM or XDSM method\n", getName(), acpi_device->getName());
        return kIOReturnNotFound;
    }

    OSData *data = OSDynamicCast(OSData, *result);

    if (!data) {
        IOLog("%s::%s Could not get valid return for available TP7G indexes\n", getName(), acpi_device->getName());
        return kIOReturnNotFound;
    }

    UInt8 availableIndex = *(reinterpret_cast<UInt8 const*>(data->getBytesNoCopy()));
    OSSafeReleaseNULL(data);
    *result = nullptr;

    if (!(availableIndex & (1 << index))) {
        IOLog("%s::%s Returned index 0x%x from _DSM or XDSM method is not supported\n", getName(), acpi_device->getName(), availableIndex);
        return kIOReturnUnsupportedMode;
    }

    return evaluateDSM(I2C_DSM_TP7G, index, result);
}

IOReturn VoodooI2CDeviceNub::parseResourcesCRS(VoodooI2CACPIResourcesParser* res_parser) {
    OSObject *result = nullptr;
    OSData *data = nullptr;
    if (acpi_device->evaluateObject("_CRS", &result) != kIOReturnSuccess ||
        !(data = OSDynamicCast(OSData, result))) {
        IOLog("%s::%s Could not find or evaluate _CRS method\n", getName(), acpi_device->getName());
        OSSafeReleaseNULL(result);
        return kIOReturnNotFound;
    }

    uint8_t const* crs = reinterpret_cast<uint8_t const*>(data->getBytesNoCopy());
    res_parser->parseACPIResources(crs, 0, data->getLength());
    uint32_t interruptFlags=0;
    const bool valid=SurfaceTouchRoute::interruptResource(crs,data->getLength(),interruptFlags);
    setProperty("BigSurfTouchCRSValid",valid);
    if(data->getLength()<=4096)setProperty("BigSurfTouchCRSRaw",data);
    if(valid)setProperty("BigSurfACPIExtendedInterruptFlags",interruptFlags,32);

    OSSafeReleaseNULL(data);

    IOLog("%s::%s Found valid resources from _CRS method\n", getName(), acpi_device->getName());

    return kIOReturnSuccess;
}

IOReturn VoodooI2CDeviceNub::parseResourcesDSM(VoodooI2CACPIResourcesParser* res_parser) {
    OSObject *result = nullptr;
    OSData *data = nullptr;
    if (getDeviceResourcesDSM(TP7G_RESOURCES_INDEX, &result) != kIOReturnSuccess ||
        !(data = OSDynamicCast(OSData, result))) {
        IOLog("%s::%s Could not retrieve resources from _DSM or XDSM method\n", getName(), acpi_device->getName());
        OSSafeReleaseNULL(result);
        return kIOReturnNotFound;
    }

    uint8_t const* crs = reinterpret_cast<uint8_t const*>(data->getBytesNoCopy());
    res_parser->parseACPIResources(crs, 0, data->getLength());

    OSSafeReleaseNULL(data);

    IOLog("%s::%s Found valid resources from _DSM or XDSM method\n", getName(), acpi_device->getName());
    return kIOReturnSuccess;
}

IOReturn VoodooI2CDeviceNub::validateAPICInterrupt() {
    auto controllers=OSDynamicCast(OSArray,acpi_device->getProperty(gIOInterruptControllersKey));
    auto specifiers=OSDynamicCast(OSArray,acpi_device->getProperty(gIOInterruptSpecifiersKey));
    if(!controllers||!specifiers||!controllers->getCount()||controllers->getCount()!=specifiers->getCount())return kIOReturnUnsupported;
    auto name=OSDynamicCast(OSString,controllers->getObject(0));
    auto data=OSDynamicCast(OSData,specifiers->getObject(0));
    uint32_t gsi=0;
    if(name&&data&&bigSurfAPICDescriptor(name->getCStringNoCopy(),
        static_cast<const uint8_t*>(data->getBytesNoCopy()),data->getLength(),gsi)) {
        setProperty("BigSurfAPICGSI",gsi,32);
        setProperty("BigSurfAPICController",name);
        // The historical AppleAPIC pin limit justifies a platform workaround,
        // not arbitrary GSI-to-pad discovery. Only this observed Surface tuple
        // is authorized; the GPIO provider validates its CURRENT raw registers.
        constexpr uint32_t kAppleAPICPins=48;
        if(gsi>=kAppleAPICPins) {
            const auto bytes=static_cast<const uint8_t*>(data->getBytesNoCopy());
            const uint32_t flags=uint32_t(bytes[4])|uint32_t(bytes[5])<<8|uint32_t(bytes[6])<<16|uint32_t(bytes[7])<<24;
            setProperty("BigSurfAPICFlags",flags,32);
            auto id=OSDynamicCast(OSData,acpi_device->getProperty("name"));
            const auto text=id?static_cast<const uint8_t*>(id->getBytesNoCopy()):nullptr;
            const bool knownID=id&&(id->getLength()==8||(id->getLength()==9&&text[8]==0))&&!memcmp(text,"MSHW0584",8);
            if(getProperty("BigSurfTouchCRSValid")!=kOSBooleanTrue||
               !SurfaceTouchRoute::apic(acpi_device->getName(),knownID?"MSHW0584":nullptr,name->getCStringNoCopy(),gsi,flags)) {
                setProperty("BigSurfAPICRouteRejected",true);
                return kIOReturnUnsupported;
            }
            apic_route_gsi=gsi; surface_touch_route=true; direct_irq_level=bool(flags&1); has_gpio_interrupts=true;
            gpio_pin=SurfaceTouchRoute::pin;
            strlcpy(gpio_resource_source,SurfaceTouchRoute::source,sizeof(gpio_resource_source));
            setProperty("BigSurfAPICBeyondAppleAPIC",true);
            setProperty("BigSurfGPIOFromAPICRoute",true);
            setProperty("gpioPin",gpio_pin,16);
            setProperty("BigSurfGPIOResourceSource",gpio_resource_source);
            // Bit1 is type-valid, NOT active-low. No gpioIRQ is selected until
            // live PADCFG0 RXINV/RXEVCFG validation succeeds at registration.
            return kIOReturnSuccess;
        }
        has_apic_interrupts=true;
        IOLog("%s::%s Using firmware-routed APIC GSI %u\n",getName(),acpi_device->getName(),gsi);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

IOReturn VoodooI2CDeviceNub::getDeviceResources() {
    VoodooI2CACPIResourcesParser crs_parser, dsm_parser, resource_parser;

    parseResourcesCRS(&crs_parser);
    parseResourcesDSM(&dsm_parser);

    if (!crs_parser.found_i2c && !dsm_parser.found_i2c) {
        IOLog("%s::%s Could not find an I2C Serial Bus declaration\n", getName(), acpi_device->getName());
        return kIOReturnNotFound;
    }

    bool use_crs_resources = true;

    if (!crs_parser.found_i2c || (dsm_parser.found_i2c && dsm_parser.found_gpio_interrupts)) {
        IOLog("%s::%s Prefer resources from _DSM or XDSM method\n", getName(), acpi_device->getName());
        use_crs_resources = false;
    }

    resource_parser = use_crs_resources ? crs_parser : dsm_parser;

    use_10bit_addressing = resource_parser.i2c_info.address_mode_10Bit;
    setProperty("addrWidth", use_10bit_addressing ? 10 : 7, 8);

    i2c_address = resource_parser.i2c_info.address;
    setProperty("i2cAddress", i2c_address, 16);

    setProperty("sclHz", resource_parser.i2c_info.bus_speed, 32);

    // There is actually no way to avoid APIC interrupt if it is valid
    if (validateAPICInterrupt() == kIOReturnSuccess)
        return kIOReturnSuccess;

    IOPCIDevice *pci_device { nullptr };

    pci_device = controller->nub->controller->physical_device.pci_device;

    bool force_polling = checkKernelArg("-vi2c-force-polling");
    force_polling = force_polling || ((pci_device != nullptr) && (pci_device->getProperty("force-polling") != nullptr));

    if (force_polling) {
        IOLog("%s::%s Forced polling mode, skipping GPIO interrupts\n", getName(), acpi_device->getName());
        return kIOReturnSuccess;
    }

    if (resource_parser.found_gpio_interrupts) {
        IOLog("%s::%s Found valid GPIO interrupts\n", getName(), acpi_device->getName());

        setProperty("gpioPin", resource_parser.gpio_interrupts.pin_number, 16);
        setProperty("gpioIRQ", resource_parser.gpio_interrupts.irq_type, 16);

        has_gpio_interrupts = true;
        if (!bigSurfCanonicalACPIPath(resource_parser.gpio_interrupts.resource_source,
            gpio_resource_source, sizeof(gpio_resource_source))) return kIOReturnBadArgument;
        setProperty("BigSurfGPIOResourceSource", gpio_resource_source);
        gpio_pin = resource_parser.gpio_interrupts.pin_number;
        gpio_irq = resource_parser.gpio_interrupts.irq_type;
    }

    if (!has_apic_interrupts && !has_gpio_interrupts)
        IOLog("%s::%s Warning: Could not find any APIC nor GPIO interrupts. Your chosen satellite will run in polling mode if implemented.\n", getName(), acpi_device->getName());

    return kIOReturnSuccess;
}

bool VoodooI2CDeviceNub::gpioPublished(void* target, void*, IOService* service, IONotifier*) {
    auto self = static_cast<VoodooI2CDeviceNub*>(target);
    auto gpio = OSDynamicCast(VoodooGPIO, service);
    OSString* identity = OSDynamicCast(OSString, service->getProperty("BigSurfACPIResourceSource"));
    if (!gpio || self->gpio_controller || !identity ||
        !bigSurfMatchesSource(self->gpio_resource_source, identity->getCStringNoCopy())) return true;
    gpio->retain();
    self->gpio_controller = gpio;
    self->setProperty("BigSurfGPIOReady", kOSBooleanTrue);
    self->registerService();
    return true;
}

bool VoodooI2CDeviceNub::watchGPIOController() {
    if (!gpio_resource_source[0]) return false;
    OSDictionary* match = IOService::serviceMatching("VoodooGPIO");
    OSDictionary* properties = OSDictionary::withCapacity(1);
    OSString* identity = OSString::withCString(gpio_resource_source);
    if (!match || !properties || !identity) {
        OSSafeReleaseNULL(match); OSSafeReleaseNULL(properties); OSSafeReleaseNULL(identity);
        return false;
    }
    properties->setObject("BigSurfACPIResourceSource", identity);
    match->setObject(gIOPropertyMatchKey, properties);
    properties->release(); identity->release();
    // First-match notification handles already-published and arbitrarily late
    // providers without blocking controller start or discarding this device nub.
    gpio_notifier = addMatchingNotification(gIOFirstMatchNotification, match,
        gpioPublished, this, nullptr);
    match->release();
    return gpio_notifier != nullptr;
}

IOReturn VoodooI2CDeviceNub::getInterruptType(int source, int* interrupt_type) {
    IOReturn result;
    if(surface_touch_route) {
        result=source==0&&interrupt_type&&gpio_controller?kIOReturnSuccess:kIOReturnBadArgument;
        if(result==kIOReturnSuccess) *interrupt_type=direct_irq_level?kIOInterruptTypeLevel:kIOInterruptTypeEdge;
    } else if(has_gpio_interrupts) {
        result=gpio_controller?gpio_controller->getInterruptType(gpio_pin,interrupt_type):kIOReturnNotReady;
    } else result=acpi_device->getInterruptType(source,interrupt_type);
    setProperty("BigSurfInterruptTypeStatus",UInt32(result),32);
    return result;
}

IOWorkLoop* VoodooI2CDeviceNub::getWorkLoop(void) const {
    return work_loop;
}

IOReturn VoodooI2CDeviceNub::readI2C(UInt8* values, UInt16 length) {
    return command_gate->attemptAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::readI2CGated), values, &length);
}

IOReturn VoodooI2CDeviceNub::readI2CGated(UInt8* values, UInt16* length) {
    UInt16 flags = I2C_M_RD;

    if (use_10bit_addressing)
        flags |= I2C_M_TEN;
    VoodooI2CControllerBusMessage msgs[] = {
        {
            .address = i2c_address,
            .buffer = values,
            .flags = flags,
            .length = *length,
        },
    };

    return controller->transferI2C(msgs, 1);
}

IOReturn VoodooI2CDeviceNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) {
    IOReturn result;
    if(surface_touch_route) {
        result=source!=0?kIOReturnBadArgument:!gpio_controller?kIOReturnNotReady:
            gpio_controller->registerSurfaceTouchInterrupt(this,apic_route_gsi,direct_irq_level,target,handler,refcon);
    } else if(has_gpio_interrupts) {
        if(!gpio_controller) result=kIOReturnNotReady;
        else result=bigSurfRegisterGPIOInterrupt(gpio_controller, gpio_pin, gpio_irq,
                                            target, handler, refcon);
    } else result=acpi_device->registerInterrupt(source,target,handler,refcon);
    if(has_gpio_interrupts&&result==kIOReturnSuccess) gpio_interrupt_registered=true;
    setProperty("BigSurfInterruptRegisterStatus",UInt32(result),32);
    return result;
}

void VoodooI2CDeviceNub::releaseResources() {
    if (gpio_notifier) {
        gpio_notifier->remove();
        gpio_notifier = nullptr;
    }
    if(gpio_interrupt_registered) unregisterInterrupt(0);
    OSSafeReleaseNULL(gpio_controller);
    if (command_gate) {
        command_gate->disable();
        work_loop->removeEventSource(command_gate);
        OSSafeReleaseNULL(command_gate);
    }

    OSSafeReleaseNULL(work_loop);
}

bool VoodooI2CDeviceNub::start(IOService* provider) {
    if (!super::start(provider))
        return false;

    work_loop = IOWorkLoop::workLoop();

    if (!work_loop) {
        IOLog("%s Could not get work loop\n", getName());
        goto exit;
    }

    command_gate = IOCommandGate::commandGate(this);
    if (!command_gate || (work_loop->addEventSource(command_gate) != kIOReturnSuccess)) {
        IOLog("%s Could not open command gate\n", getName());
        goto exit;
    }

    setProperty("IOName", reinterpret_cast<const char*>(OSDynamicCast(OSData, getProperty("name"))->getBytesNoCopy()));

    setProperty("VoodooI2CServices Supported", kOSBooleanTrue);
    if (has_gpio_interrupts) {
        setProperty("BigSurfGPIOReady", kOSBooleanFalse);
        if (!watchGPIOController()) goto exit;
    } else {
        registerService();
    }

    return true;
exit:
    releaseResources();
    return false;
}

void VoodooI2CDeviceNub::stop(IOService* provider) {
    releaseResources();
    super::stop(provider);
}

IOReturn VoodooI2CDeviceNub::unregisterInterrupt(int source) {
    if(has_gpio_interrupts&&!gpio_interrupt_registered) return kIOReturnSuccess;
    const IOReturn result=has_gpio_interrupts?
        (gpio_controller?gpio_controller->unregisterInterrupt(gpio_pin):kIOReturnNotReady):
        acpi_device->unregisterInterrupt(source);
    if(has_gpio_interrupts) gpio_interrupt_registered=false;
    setProperty("BigSurfInterruptUnregisterStatus",UInt32(result),32);
    if(surface_touch_route) setProperty("BigSurfGPIOOriginalRestoreStatus",UInt32(result),32);
    return result;
}

IOReturn VoodooI2CDeviceNub::writeI2C(UInt8 *values, UInt16 length) {
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::writeI2CGated), values, &length);
}

IOReturn VoodooI2CDeviceNub::writeI2CGated(UInt8* values, UInt16* length) {
    UInt16 flags = 0;
    if (use_10bit_addressing)
        flags = I2C_M_TEN;

    VoodooI2CControllerBusMessage msgs[] = {
        {
            .address = i2c_address,
            .buffer = values,
            .flags = flags,
            .length = *length,
        },
    };
    return controller->transferI2C(msgs, 1);
}

IOReturn VoodooI2CDeviceNub::writeReadI2C(UInt8 *write_buffer, UInt16 write_length, UInt8 *read_buffer, UInt16 read_length) {
    return command_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &VoodooI2CDeviceNub::writeReadI2CGated), write_buffer, &write_length, read_buffer, &read_length);
}
IOReturn VoodooI2CDeviceNub::writeReadI2CGated(UInt8* write_buffer, UInt16* write_length, UInt8* read_buffer, UInt16* read_length) {
    UInt16 read_flags = I2C_M_RD;
    if (use_10bit_addressing)
        read_flags |= I2C_M_TEN;

    UInt16 write_flags = 0;

    if (use_10bit_addressing)
        write_flags = I2C_M_TEN;
    VoodooI2CControllerBusMessage msgs[] = {
        {
            .address = i2c_address,
            .buffer = write_buffer,
            .flags = write_flags,
            .length = *write_length,
        },
        {
            .address = i2c_address,
            .buffer = read_buffer,
            .flags = read_flags,
            .length = *read_length,
        }
    };
    return controller->transferI2C(msgs, 2);
}
