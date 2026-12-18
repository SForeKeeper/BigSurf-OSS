// SPDX-License-Identifier: MIT
// Compiled to assembly only. Never loaded or executed.
#include <IOKit/IODMACommand.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOMapper.h>
#include <IOKit/pci/IOPCIDevice.h>
extern "C" {
__attribute__((used)) auto gpu_slot_configRead32 =
    static_cast<UInt32 (IOPCIDevice::*)(IOPCIAddressSpace, UInt8)>(&IOPCIDevice::configRead32);
__attribute__((used)) auto gpu_slot_descriptorLength = &IOMemoryDescriptor::getLength;
__attribute__((used)) auto gpu_slot_getPhysicalSegment = &IOMemoryDescriptor::getPhysicalSegment;
__attribute__((used)) auto gpu_slot_mapLength = &IOMemoryMap::getLength;
__attribute__((used)) auto gpu_slot_getVirtualAddress = &IOMemoryMap::getVirtualAddress;
__attribute__((used)) auto gpu_slot_getMapOptions = &IOMemoryMap::getMapOptions;
__attribute__((used)) auto gpu_slot_mapDescriptor = &IOMemoryMap::getMemoryDescriptor;
__attribute__((used)) auto gpu_slot_descriptorMap = &IOMemoryDescriptor::map;
__attribute__((used)) auto gpu_slot_mapToPhysicalAddress = &IOMapper::mapToPhysicalAddress;
__attribute__((used)) auto gpu_slot_getDeviceMemoryWithRegister = &IOPCIDevice::getDeviceMemoryWithRegister;
__attribute__((used)) auto gpu_slot_mapDeviceMemoryWithRegister = &IOPCIDevice::mapDeviceMemoryWithRegister;
__attribute__((used)) auto gpu_slot_setMemoryDescriptor = &IODMACommand::setMemoryDescriptor;
__attribute__((used)) auto gpu_slot_clearMemoryDescriptor = &IODMACommand::clearMemoryDescriptor;
__attribute__((used)) auto gpu_slot_prepare = &IODMACommand::prepare;
__attribute__((used)) auto gpu_slot_complete = &IODMACommand::complete;
__attribute__((used)) auto gpu_slot_runAction = &IOCommandGate::runAction;
__attribute__((used)) auto gpu_slot_getWorkLoop = &IOEventSource::getWorkLoop;
__attribute__((used)) auto gpu_slot_addEventSource = &IOWorkLoop::addEventSource;
__attribute__((used)) auto gpu_slot_removeEventSource = &IOWorkLoop::removeEventSource;
__attribute__((used)) auto gpu_slot_genIOVMSegments =
    static_cast<IOReturn (IODMACommand::*)(UInt64 *, void *, UInt32 *)>(&IODMACommand::genIOVMSegments);
__attribute__((used)) auto gpu_slot_getBytesNoCopy =
    static_cast<void *(IOBufferMemoryDescriptor::*)()>(&IOBufferMemoryDescriptor::getBytesNoCopy);
__attribute__((used)) unsigned long gpu_segment_size = sizeof(IODMACommand::SegmentOptions);
#define FIELD(name) __attribute__((used)) unsigned long gpu_segment_##name = __builtin_offsetof(IODMACommand::SegmentOptions, name)
FIELD(fStructSize);
FIELD(fNumAddressBits);
FIELD(fMaxSegmentSize);
FIELD(fMaxTransferSize);
FIELD(fAlignment);
FIELD(fAlignmentLength);
FIELD(fAlignmentInternalSegments);
}
