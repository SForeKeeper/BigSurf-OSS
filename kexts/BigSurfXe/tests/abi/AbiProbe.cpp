// SPDX-License-Identifier: MIT
// BigSurfXe exact-target ABI probe (T-ABI). Compiled to assembly only with the
// kext's C++ flags; never linked, loaded or executed. Each xe_slot_<entry>
// holds an Itanium member pointer to an IOKit virtual that BigSurfXe's C++
// units may call; tools/audit-xe.py decodes slot = (value - 1) / 8 and compares
// it with slots.json and the 25G241 KDK DWARF. Every IOKit virtual the C++
// units call must appear here (T-ABI-COVER).
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMultiMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <IOKit/IOUserClient.h>

// OSObject::init is protected; a public using-declaration names the same
// virtual so the probe can take its member pointer (subclasses call it as
// super::init()).
struct XeProbeOSObjectAccess : public OSObject {
    using OSObject::init;
};

#define SLOT(entry, expr) __attribute__((used)) auto xe_slot_##entry = (expr)

// Lane D D2 K3 (glue/xnu/uapi/BigSurfXeAccel.cpp): one subclass per superclass the kext derives from, each with its
// metaclass and structors defined so the compiler emits its whole vtable here. T-ABI-VTABLE counts the entries of
// __ZTV<n><probe class> and compares them with the 25G241 superclass vtable (slots.json "vtables"): a subclass vtable
// built from the pinned MacKernelSDK headers must be exactly as long as the one the kernel was built with (A-HW1-1:
// the accelerator derives from IOService, no IOGraphicsFamily class), or every slot past the difference dispatches wrongly.
class XeProbeAccelerator : public IOService {
    OSDeclareDefaultStructors(XeProbeAccelerator)
};
OSDefineMetaClassAndStructors(XeProbeAccelerator, IOService)
class XeProbeUserClient : public IOUserClient {
    OSDeclareDefaultStructors(XeProbeUserClient)
};
OSDefineMetaClassAndStructors(XeProbeUserClient, IOUserClient)

// Field offsets the user client reads and writes (T-ABI-STRUCT, slots.json "structs"): offsetof here against the
// 25G241 kernel DWARF's DW_AT_data_member_location; `_size` is sizeof against DW_AT_byte_size.
#define OFF(type, field) __attribute__((used)) unsigned long xe_off_##type##_##field = __builtin_offsetof(type, field)
#define SIZE(type) __attribute__((used)) unsigned long xe_off_##type##__size = sizeof(type)

extern "C" {
// OSObject / IORegistryEntry
SLOT(OSObject_retain, &OSObject::retain);
SLOT(OSObject_release, static_cast<void (OSObject::*)() const>(&OSObject::release));
SLOT(IORegistryEntry_getProperty_cstr,
     static_cast<OSObject *(IORegistryEntry::*)(const char *) const>(&IORegistryEntry::getProperty));
SLOT(IORegistryEntry_copyProperty_cstr,
     static_cast<OSObject *(IORegistryEntry::*)(const char *) const>(&IORegistryEntry::copyProperty));
SLOT(IORegistryEntry_setProperty_cstr_object,
     static_cast<bool (IORegistryEntry::*)(const char *, OSObject *)>(&IORegistryEntry::setProperty));
SLOT(IORegistryEntry_setProperty_cstr_string,
     static_cast<bool (IORegistryEntry::*)(const char *, const char *)>(&IORegistryEntry::setProperty));
SLOT(IORegistryEntry_setProperty_cstr_bool,
     static_cast<bool (IORegistryEntry::*)(const char *, bool)>(&IORegistryEntry::setProperty));
SLOT(IORegistryEntry_setProperty_cstr_number,
     static_cast<bool (IORegistryEntry::*)(const char *, unsigned long long, unsigned int)>(
         &IORegistryEntry::setProperty));

SLOT(IORegistryEntry_removeProperty_cstr,
     static_cast<void (IORegistryEntry::*)(const char *)>(&IORegistryEntry::removeProperty));

// libkern containers (PLAN addendum A26: called by the X6 service)
SLOT(OSDictionary_setObject_cstr,
     static_cast<bool (OSDictionary::*)(const char *, const OSMetaClassBase *)>(&OSDictionary::setObject));
SLOT(OSArray_setObject,
     static_cast<bool (OSArray::*)(const OSMetaClassBase *)>(&OSArray::setObject));
SLOT(OSData_getBytesNoCopy,
     static_cast<const void *(OSData::*)() const>(&OSData::getBytesNoCopy));
SLOT(OSData_getLength, &OSData::getLength);
SLOT(OSString_getCStringNoCopy, &OSString::getCStringNoCopy);

SLOT(OSDictionary_getObject_cstr,
     static_cast<OSObject *(OSDictionary::*)(const char *) const>(&OSDictionary::getObject));
SLOT(OSIterator_getNextObject, &OSIterator::getNextObject);
SLOT(OSObject_init, static_cast<bool (OSObject::*)()>(&XeProbeOSObjectAccess::init));
SLOT(OSMetaClass_alloc, &OSMetaClass::alloc);

// A31: virtuals the vendored shim (nmx_platform.cpp) calls
SLOT(IORegistryEntry_getParentEntry, &IORegistryEntry::getParentEntry);
SLOT(IORegistryEntry_getChildEntry, &IORegistryEntry::getChildEntry);
SLOT(IORegistryEntry_getChildIterator, &IORegistryEntry::getChildIterator);
SLOT(IORegistryEntry_getName,
     static_cast<const char *(IORegistryEntry::*)(const IORegistryPlane *) const>(&IORegistryEntry::getName));
SLOT(IORegistryIterator_getNextObject, &IORegistryIterator::getNextObject);
SLOT(IOGeneralMemoryDescriptor_prepare, &IOGeneralMemoryDescriptor::prepare);
SLOT(IOGeneralMemoryDescriptor_complete, &IOGeneralMemoryDescriptor::complete);
SLOT(OSArray_getCount, &OSArray::getCount);
SLOT(OSArray_getObject, &OSArray::getObject);
SLOT(OSNumber_unsigned64BitValue, &OSNumber::unsigned64BitValue);
SLOT(OSString_getLength, &OSString::getLength);
SLOT(OSBoolean_isTrue, &OSBoolean::isTrue);
// IOACPIPlatformDevice lives in IOACPIFamily (not a declared library, PLAN D3); the
// 25G241 KDK has no IOACPIFamily dSYM, so the slots come from the class as described
// in the pinned IOPCIFamily release DWARF.
SLOT(IOACPIPlatformDevice_validateObject_cstr,
     static_cast<IOReturn (IOACPIPlatformDevice::*)(const char *)>(&IOACPIPlatformDevice::validateObject));
SLOT(IOACPIPlatformDevice_evaluateObject_cstr,
     static_cast<IOReturn (IOACPIPlatformDevice::*)(const char *, OSObject **, OSObject **, IOItemCount,
                                                   IOOptionBits)>(&IOACPIPlatformDevice::evaluateObject));

// IONotifier (A26)
SLOT(IONotifier_remove, &IONotifier::remove);
// IODTNVRAM is deliberately not probed and its virtuals are forbidden: the pinned
// MacKernelSDK IONVRAM.h has an older virtual list than 25G241 (sync() compiles
// to slot 0x11d, release DWARF has 0x10b). Any IODTNVRAM virtual call shows up
// as uncovered in T-ABI-COVER. Reach NVRAM through IORegistryEntry instead.

// IOService
SLOT(IOService_probe, &IOService::probe);
SLOT(IOService_start, &IOService::start);
SLOT(IOService_stop, &IOService::stop);
SLOT(IOService_open, &IOService::open);
SLOT(IOService_close, &IOService::close);
SLOT(IOService_registerService, &IOService::registerService);
SLOT(IOService_callPlatformFunction_symbol,
     static_cast<IOReturn (IOService::*)(const OSSymbol *, bool, void *, void *, void *, void *)>(
         &IOService::callPlatformFunction));
SLOT(IOService_callPlatformFunction_char,
     static_cast<IOReturn (IOService::*)(const char *, bool, void *, void *, void *, void *)>(
         &IOService::callPlatformFunction));
SLOT(IOService_registerInterest,
     static_cast<IONotifier *(IOService::*)(const OSSymbol *, IOServiceInterestHandler, void *, void *)>(
         &IOService::registerInterest));
SLOT(IOService_terminate, &IOService::terminate);
SLOT(IOService_attach, &IOService::attach);
SLOT(IOService_detach, &IOService::detach);
SLOT(IOService_getProvider, &IOService::getProvider);
SLOT(IOService_getWorkLoop, &IOService::getWorkLoop);
SLOT(IOService_registerInterrupt, &IOService::registerInterrupt);
SLOT(IOService_unregisterInterrupt, &IOService::unregisterInterrupt);
SLOT(IOService_getInterruptType, &IOService::getInterruptType);
SLOT(IOService_enableInterrupt, &IOService::enableInterrupt);
SLOT(IOService_disableInterrupt, &IOService::disableInterrupt);
// #683 H2.2 (glue/xnu/service/BigSurfXe.cpp pmJoin/pmLeave/setPowerState, S4 or S0ix opt-in): the power-plane join.
SLOT(IOService_PMinit, &IOService::PMinit);
SLOT(IOService_PMstop, &IOService::PMstop);
SLOT(IOService_addPowerChild, &IOService::addPowerChild);
SLOT(IOService_registerPowerDriver, &IOService::registerPowerDriver);
SLOT(IOService_setPowerState, &IOService::setPowerState);

// IOPCIDevice
// The (UInt8 offset) overloads are not visible in the pinned MacKernelSDK; the
// IOByteCount ones are inline wrappers over the non-virtual extendedConfig*
// exports (T-KPI covers those).
SLOT(IOPCIDevice_configRead32_space,
     static_cast<UInt32 (IOPCIDevice::*)(IOPCIAddressSpace, UInt8)>(&IOPCIDevice::configRead32));
SLOT(IOPCIDevice_configWrite32_space,
     static_cast<void (IOPCIDevice::*)(IOPCIAddressSpace, UInt8, UInt32)>(&IOPCIDevice::configWrite32));
SLOT(IOPCIDevice_configRead16_space,
     static_cast<UInt16 (IOPCIDevice::*)(IOPCIAddressSpace, UInt8)>(&IOPCIDevice::configRead16));
SLOT(IOPCIDevice_configWrite16_space,
     static_cast<void (IOPCIDevice::*)(IOPCIAddressSpace, UInt8, UInt16)>(&IOPCIDevice::configWrite16));
SLOT(IOPCIDevice_setBusMasterEnable, &IOPCIDevice::setBusMasterEnable);
SLOT(IOPCIDevice_setMemoryEnable, &IOPCIDevice::setMemoryEnable);
SLOT(IOPCIDevice_setIOEnable, &IOPCIDevice::setIOEnable);
SLOT(IOPCIDevice_findPCICapability,
     static_cast<UInt32 (IOPCIDevice::*)(UInt8, UInt8 *)>(&IOPCIDevice::findPCICapability));
SLOT(IOPCIDevice_getBusNumber, &IOPCIDevice::getBusNumber);
SLOT(IOPCIDevice_getDeviceNumber, &IOPCIDevice::getDeviceNumber);
SLOT(IOPCIDevice_getFunctionNumber, &IOPCIDevice::getFunctionNumber);
SLOT(IOPCIDevice_getDeviceMemoryWithRegister, &IOPCIDevice::getDeviceMemoryWithRegister);
SLOT(IOPCIDevice_mapDeviceMemoryWithRegister, &IOPCIDevice::mapDeviceMemoryWithRegister);
SLOT(IOPCIDevice_hasPCIPowerManagement, &IOPCIDevice::hasPCIPowerManagement);
SLOT(IOPCIDevice_enablePCIPowerManagement, &IOPCIDevice::enablePCIPowerManagement);

// Work loop and event sources
SLOT(IOWorkLoop_addEventSource, &IOWorkLoop::addEventSource);
SLOT(IOWorkLoop_removeEventSource, &IOWorkLoop::removeEventSource);
SLOT(IOWorkLoop_runAction, &IOWorkLoop::runAction);
SLOT(IOWorkLoop_getThread, &IOWorkLoop::getThread);
SLOT(IOCommandGate_runAction, &IOCommandGate::runAction);
SLOT(IOEventSource_getWorkLoop, &IOEventSource::getWorkLoop);
SLOT(IOEventSource_enable, &IOEventSource::enable);
SLOT(IOEventSource_disable, &IOEventSource::disable);
SLOT(IOInterruptEventSource_enable, &IOInterruptEventSource::enable);
SLOT(IOInterruptEventSource_disable, &IOInterruptEventSource::disable);

// Memory descriptors and maps
SLOT(IOMemoryDescriptor_getLength, &IOMemoryDescriptor::getLength);
SLOT(IOMemoryDescriptor_getPhysicalSegment,
     static_cast<addr64_t (IOMemoryDescriptor::*)(IOByteCount, IOByteCount *, IOOptionBits)>(
         &IOMemoryDescriptor::getPhysicalSegment));
SLOT(IOMemoryDescriptor_prepare, &IOMemoryDescriptor::prepare);
SLOT(IOMemoryDescriptor_complete, &IOMemoryDescriptor::complete);
SLOT(IOMemoryDescriptor_readBytes, &IOMemoryDescriptor::readBytes);
SLOT(IOMemoryDescriptor_writeBytes, &IOMemoryDescriptor::writeBytes);
SLOT(IOMemoryDescriptor_map, &IOMemoryDescriptor::map);
SLOT(IOMemoryMap_getLength, &IOMemoryMap::getLength);
SLOT(IOMemoryMap_getVirtualAddress, &IOMemoryMap::getVirtualAddress);
SLOT(IOMemoryMap_getMapOptions, &IOMemoryMap::getMapOptions);
SLOT(IOMemoryMap_getMemoryDescriptor, &IOMemoryMap::getMemoryDescriptor);
SLOT(IOMemoryMap_unmap, &IOMemoryMap::unmap);
SLOT(IOBufferMemoryDescriptor_getBytesNoCopy,
     static_cast<void *(IOBufferMemoryDescriptor::*)()>(&IOBufferMemoryDescriptor::getBytesNoCopy));
SLOT(IOBufferMemoryDescriptor_getBytesNoCopy_range,
     static_cast<void *(IOBufferMemoryDescriptor::*)(vm_size_t, vm_size_t)>(
         &IOBufferMemoryDescriptor::getBytesNoCopy));
SLOT(IOBufferMemoryDescriptor_setLength, &IOBufferMemoryDescriptor::setLength);
SLOT(IOMultiMemoryDescriptor_initWithDescriptors, &IOMultiMemoryDescriptor::initWithDescriptors);

// DMA
SLOT(IODMACommand_setMemoryDescriptor, &IODMACommand::setMemoryDescriptor);
SLOT(IODMACommand_clearMemoryDescriptor, &IODMACommand::clearMemoryDescriptor);
SLOT(IODMACommand_prepare, &IODMACommand::prepare);
SLOT(IODMACommand_complete, &IODMACommand::complete);
SLOT(IODMACommand_synchronize, &IODMACommand::synchronize);
SLOT(IODMACommand_genIOVMSegments,
     static_cast<IOReturn (IODMACommand::*)(UInt64 *, void *, UInt32 *)>(&IODMACommand::genIOVMSegments));
SLOT(IOMapper_mapToPhysicalAddress, &IOMapper::mapToPhysicalAddress);

// IOUserClient and the accelerator (Lane D D2 K3: BigSurfXeAccel, IOAccelBigSurfXeDRMClient override these)
SLOT(IOService_init_dict, static_cast<bool (IOService::*)(OSDictionary *)>(&IOService::init));
SLOT(IOService_newUserClient_props,
     static_cast<IOReturn (IOService::*)(task_t, void *, UInt32, OSDictionary *, IOUserClient **)>(
         &IOService::newUserClient));
SLOT(IOUserClient_initWithTask_props,
     static_cast<bool (IOUserClient::*)(task_t, void *, UInt32, OSDictionary *)>(&IOUserClient::initWithTask));
SLOT(IOUserClient_clientClose, &IOUserClient::clientClose);
SLOT(IOUserClient_clientDied, &IOUserClient::clientDied);
SLOT(IOUserClient_externalMethod, &IOUserClient::externalMethod);

OFF(IOExternalMethodArguments, scalarInput);
OFF(IOExternalMethodArguments, scalarInputCount);
OFF(IOExternalMethodArguments, structureInput);
OFF(IOExternalMethodArguments, structureInputSize);
OFF(IOExternalMethodArguments, structureInputDescriptor);
OFF(IOExternalMethodArguments, scalarOutput);
OFF(IOExternalMethodArguments, scalarOutputCount);
OFF(IOExternalMethodArguments, structureOutput);
OFF(IOExternalMethodArguments, structureOutputSize);
OFF(IOExternalMethodArguments, structureOutputDescriptor);
OFF(IOExternalMethodArguments, structureOutputDescriptorSize);
SIZE(IOExternalMethodArguments);
}
