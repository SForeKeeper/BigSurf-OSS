// SPDX-License-Identifier: MIT
// Host stand-ins for the IOKit classes glue/xnu/platform/bsxe_dma.cpp uses (MacKernelSDK IODMACommand.h, IOMapper.h,
// IOMemoryDescriptor.h, IOPlatformExpert.h, IOPCIDevice.h, IOLib.h): just the members it calls. The behaviour is in
// tests/platform/DmaMapTest.cpp, which counts every mapper and segment call.
#ifndef BSXE_TEST_IOFAKE_HPP
#define BSXE_TEST_IOFAKE_HPP

#include <stddef.h>
#include <stdint.h>

typedef uint64_t UInt64;
typedef uint32_t UInt32;
typedef int32_t SInt32;
typedef uint8_t UInt8;
typedef int IOReturn;
typedef uint64_t IOPhysicalAddress;
typedef uint64_t IOByteCount;
typedef uint32_t IOOptionBits;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = 0x2bc;
enum { kIODirectionInOut = 3 };

class OSObject {
public:
    virtual ~OSObject() {}
    void release() { delete this; }
};
class OSDictionary : public OSObject {
public:
    OSObject *getObject(const char *) { return nullptr; }
};
class OSData : public OSObject {
public:
    const void *getBytesNoCopy() { return nullptr; }
    unsigned getLength() { return 0; }
};
template <class T> T *bsxeFakeCast(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(type, inst) bsxeFakeCast<type>(inst)

class IOPlatformExpert;
class IOService : public OSObject {
public:
    virtual OSObject *copyProperty(const char *) { return nullptr; }
    static IOPlatformExpert *getPlatform() { return nullptr; }
};
class IOPlatformExpert : public IOService {};
class IOPCIDevice : public IOService {};
class IOMemoryMap;

class IOMemoryDescriptor : public OSObject {
public:
    uint64_t pa = 0, len = 0;
    static IOMemoryDescriptor *withPhysicalAddress(IOPhysicalAddress pa, IOByteCount len, unsigned direction);
    ~IOMemoryDescriptor() override;
};

class IOMapper : public OSObject {
public:
    static IOMapper *gSystem;
    static IOMapper *copyMapperForDevice(IOService *device);
    virtual uint64_t mapToPhysicalAddress(uint64_t iova) = 0;
};

class IODMACommand : public OSObject {
public:
    enum MappingOptions { kMapped = 0, kBypassed = 1, kNonCoherent = 2 };
    struct Segment64 {
        UInt64 fIOVMAddr, fLength;
    };
    struct SegmentOptions {
        uint8_t fStructSize, fNumAddressBits;
        uint64_t fMaxSegmentSize, fMaxTransferSize;
        uint32_t fAlignment, fAlignmentLength, fAlignmentInternalSegments;
    };
    typedef bool (*SegmentFunction)(IODMACommand *, Segment64, void *, UInt32);
    SegmentOptions spec{};
    IOMapper *mapper = nullptr;
    IOMemoryDescriptor *md = nullptr;
    uint64_t iova = 0;  // base IOVA the mapper gave the descriptor
    static IODMACommand *withSpecification(SegmentFunction out, const SegmentOptions *spec, MappingOptions mapping,
                                           IOMapper *mapper, void *refCon);
    IOReturn setMemoryDescriptor(const IOMemoryDescriptor *md, bool autoPrepare);
    IOReturn clearMemoryDescriptor(bool autoComplete);
    const IOMemoryDescriptor *getIOMemoryDescriptor() const { return md; }
    IOReturn gen64IOVMSegments(UInt64 *offset, Segment64 *segments, UInt32 *numSegments);
    ~IODMACommand() override;
};
bool kIODMACommandOutputHost64(IODMACommand *, IODMACommand::Segment64, void *, UInt32);

void *IOMalloc(size_t size);
void IOFree(void *p, size_t size);

#endif
