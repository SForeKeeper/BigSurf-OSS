// Kernel resources for one native NHI. BigSurfThunderbolt serializes every
// operation, including timer/interrupt delivery and disposal, on its work loop.
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOInterruptEventSource.h>
#include <libkern/OSByteOrder.h>
#include "NativeControl.hpp"
#include "NativeOsc.hpp"
#include "NativeDiscovery.hpp"
#include "NativeStandby.hpp"

namespace bstb { namespace native {
inline bool bootArg(const char *key) {
    unsigned value = 0;
    return PE_parse_boot_argn(key, &value, sizeof(value)) && value == 1;
}
template<class Observe> struct SystemBus {
    IOACPIPlatformDevice *bus;
    Observe observe;
    bool support(uint32_t &mask) { return bus && bus->evaluateInteger("OSCP", &mask) == kIOReturnSuccess; }
    OscReply call(bool usb, bool query, uint32_t mask) {
        // ACPI ToUUID encodes the first three fields little endian.
        static const uint8_t platform[16] = {0x6e,0xb0,0x11,0x08,0x27,0x4a,0xf9,0x44,0x8d,0x60,0x3c,0xbb,0xc2,0x2e,0x7b,0x48};
        static const uint8_t usb4[16] = {0x3a,0xd1,0xa0,0x23,0xab,0x26,0x6c,0x48,0x9c,0x5f,0x0f,0xfa,0x52,0x5a,0x57,0x5a};
        uint32_t words[] = {uint32_t(query), usb ? 0 : mask, mask};
        unsigned count = usb ? 3 : 2;
        OSObject *args[] = {OSData::withBytes(usb ? usb4 : platform, 16), OSNumber::withNumber(1, 32),
                            OSNumber::withNumber(count, 32), OSData::withBytes(words, count * 4)};
        OSObject *object = nullptr;
        OscReply r {};
        if (args[0] && args[1] && args[2] && args[3] &&
            bus->evaluateObject("_OSC", &object, args, 4) == kIOReturnSuccess) {
            auto *data = OSDynamicCast(OSData, object);
            if (data && data->getLength() == count * 4) {
                memcpy(r.data, data->getBytesNoCopy(), count * 4);
                r.valid = true;
            }
        }
        observe();
        OSSafeReleaseNULL(object);
        for (auto *arg : args) if (arg) arg->release();
        return r;
    }
};

inline IOReturn configure(IOPCIDevice *pci, uint32_t type, unsigned n) {
    // IOPCIDevice::configureInterrupts occupies reserved slot 3 in 25G241.
    // As in MldTransport, check the adjacent public method's ABI before dispatch.
    using Find = UInt32 (IOPCIDevice::*)(UInt32, IOByteCount *);
    Find find = &IOPCIDevice::extendedFindPCICapability;
    uintptr_t member[2];
    static_assert(sizeof(find) == sizeof(member), "IOPCIDevice member pointer ABI");
    memcpy(member, &find, sizeof(find));
    if (member[0] != 2393 || member[1]) return kIOReturnUnsupported;
    using Call = IOReturn (*)(IOPCIDevice *, UInt32, UInt32, UInt32, IOOptionBits);
    auto table = *reinterpret_cast<void *const *const *>(pci);
    return reinterpret_cast<Call>(table[2400 / sizeof(void *)])(pci, type, n, n, 0);
}

struct Nhi {
    Control ctl {};
    Osc osc {};
    IOMemoryMap *bar {};
    IOBufferMemoryDescriptor *memory {};
    IODMACommand *dma {};
    IOInterruptEventSource *irq[2] {};
    IOTimerEventSource *timer {};
    bool requested {}, owned {}, prepared {}, opened {}, savedCommand {};
    uint16_t command {}, originalPM = 0xffff;
    uint32_t savedMasks[64] {}; // two interrupt bits per hop, 10-bit hop count
    unsigned maskWords {};
    bool powerChanged {}, rollbackPending {}, fenced {}, reconcile {}, replayPending {};
    thread_call_t replayCall {}, pciCall {};
    PciPublication pciPublication[2] {};
    BootFabric::PciApprovals pciApprovals {};
    IONotifier *disconnect[6] {};
    Control::Pending *allocateFrame() {
        return static_cast<Control::Pending *>(IOMalloc(sizeof(Control::Pending)));
    }
    void freeFrame(Control::Pending *item) { IOFree(item, sizeof(*item)); }
    UInt8 msiCap {}, msixCap {};
    int source[2] {-1, -1}, replySource = -1;
    uint32_t interrupts {}, osu4 = ~0U, oscm = ~0U, scme = ~0U;
    uint32_t pmcsr = ~0U, vs9 {}, vs22 {}, ltr {}, trpMask {}, childCount {};
    uint64_t childId {};
    RootStandby rootStandby {};
    unsigned standbyEpoch {}, rootReplyGeneration {};
    bool standbyConfig {}, rescanAfterStandby {};
    BootFabric *fabric {}, *candidate {};
    bool haveSnapshot {};
    uint64_t consumedEvent {};
    uint32_t committedEpoch {}, committedOverflow {}, committedBadCrc {};
    BootFabric::Changes::Started startedRouters {};
    static uint64_t milliseconds() {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000000;
    }
    BootOrigins origins {};
    BootTakeover takeover {};
    bool dmaBlocked {};
    unsigned unknownBefore {}, handoverUnknown {};
    bool rootConfirmed {}, scanPending {}, scanning {}, inventoryValid {}, consumerReadable {};
    uint64_t handoverBegin {}, rxStart {}, handoverEnd {};
    bool boundaryTaken {}, handover {}, afterDisconnect {}, hpdReadable {};
    bool liveConsumer {}, deferredConsumerSeen {};
    unsigned usb3Ports {}, domainMask {}, hpdHigh {}, hpdLow {}, hpdSamples {}, resetRequests {}, resetBefore {}, writesBefore {};
    int rootReplySource = -1;
    unsigned rootReplyPort {}, handoverResets {}, handoverWrites {};
    unsigned inventoryEpoch {}, scanAttempts {}, handoverDpUnplugs {}, rxOverflowBefore {}, badCrcBefore {};
    bool classifiedUnplugs {};
    const char *inventoryState = "waiting for ownership";
    const char *state = "idle";

    uint32_t read(unsigned reg) const {
        return OSReadLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()), reg);
    }
    void write(unsigned reg, uint32_t value) {
        if (reg == REG_RESET && (value & REG_RESET_HRR)) ++resetRequests;
        OSWriteLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()), reg, value);
        OSSynchronizeIO();
    }
    bool mapPool(IOPCIDevice *pci) {
        constexpr unsigned bytes = sizeof(Pool);
        memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes, ~0xfffULL);
        if (!memory) return false;
        auto *mapper = IOMapper::copyMapperForDevice(pci);
        dma = IODMACommand::withSpecification(IODMACommand::OutputHost64, 64, bytes,
                                               IODMACommand::kMapped, bytes, 4096, mapper);
        OSSafeReleaseNULL(mapper);
        if (!dma || dma->setMemoryDescriptor(memory) != kIOReturnSuccess) return false;
        IODMACommand::Segment64 segment {};
        UInt32 count = 1;
        UInt64 offset = 0;
        if (dma->gen64IOVMSegments(&offset, &segment, &count) != kIOReturnSuccess || count != 1 ||
            offset != bytes || segment.fLength != bytes || (segment.fIOVMAddr & 255)) return false;
        ctl.pool = static_cast<Pool *>(memory->getBytesNoCopy());
        ctl.deviceBase = segment.fIOVMAddr;
        return ctl.pool != nullptr;
    }

    // Reserve the mode before getInterruptType resolves the PCI family's lazy
    // allocation. With 16 physical entries a two-vector request uses the
    // family's shared PBA dispatch, while programming two different messages
    // (allocateDeviceInterrupts / initDevice). Use pci.c's single
    // MSI fallback for that layout. Direct MSI-X needs matching mask indices.
    bool select(IOPCIDevice *pci) {
        constexpr uint32_t msi = 0x10000, msix = 0x20000;
        pci->findPCICapability(0x05, &msiCap);
        pci->findPCICapability(0x11, &msixCap);
        unsigned entries = msixCap ? 1U + (pci->configRead16(msixCap + 2) & 0x7ffU) : 0;
        // allocateDeviceInterrupts can also clamp the physical-vector count
        // to a pre-existing pci-msi-limit. Do not change the bridge's policy.
        auto *limit = OSDynamicCast(OSData, pci->getProperty("pci-msi-limit"));
        bool limitedPair = limit && limit->getLength() >= 4 && OSReadLittleInt32(limit->getBytesNoCopy(), 0) == 2;
        bool direct = entries == 2 || (entries > 2 && limitedPair);
        if (direct) {
            uint32_t table = pci->configRead32(msixCap + 4);
            auto *mapping = pci->mapDeviceMemoryWithRegister(0x18); // BAR2
            direct = (table & 7) == 2 && mapping && mapping->getLength() >= (table & ~7ULL) + entries * 16;
            OSSafeReleaseNULL(mapping);
        }
        ctl.msix = direct && configure(pci, msix, 2) == kIOReturnSuccess;
        if (!ctl.msix && (!msiCap || configure(pci, msi, 1) != kIOReturnSuccess)) return false;
        unsigned found = 0;
        for (int i = 0, type = 0; pci->getInterruptType(i, &type) == kIOReturnSuccess; ++i) {
            uint32_t flags = uint32_t(type);
            if (ctl.msix ? !(flags & msix) : (!(flags & msi) || (flags & msix))) continue;
            if (ctl.msix) {
                auto *specs = OSDynamicCast(OSArray, pci->getProperty("IOInterruptSpecifiers"));
                auto *spec = specs ? OSDynamicCast(OSData, specs->getObject(unsigned(i))) : nullptr;
                if (!spec || spec->getLength() < 4 || OSReadLittleInt32(spec->getBytesNoCopy(), 0) != found)
                    return false;
            }
            source[found++] = i;
            if (found == (ctl.msix ? 2U : 1U)) return true;
        }
        return false;
    }
    bool registered(IOPCIDevice *pci) const {
        bool x = msixCap && (pci->configRead16(msixCap + 2) & 0xc000) == 0x8000;
        uint16_t control = msiCap ? pci->configRead16(msiCap + 2) : 0;
        if (ctl.msix) return x && !(control & 1);
        return (!msixCap || !(pci->configRead16(msixCap + 2) & 0x8000)) && (control & 0x71) == 1;
    }
    void disableSources() {
        if (timer) timer->cancelTimeout();
        for (auto *event : irq) if (event) event->disable();
    }
    bool pause(bool &rxLost) {
        disableSources();
        return ctl.stopForStandby(*this, rxLost);
    }
    bool stopForRemoval(IOPCIDevice *pci) {
        disableSources();
        return ctl.stopForRemoval(*this, *pci, [&] {
            IOByteCount express = 0;
            return !pci->extendedFindPCICapability(kIOPCIPCIExpressCapability, &express) ||
                   (pci->configRead16(express + 0x0a) & (1U << 5));
        }, fenced);
    }
    bool run(IOPCIDevice *pci) {
        if (!registered(pci)) { state = "interrupt registration refused"; return false; }
        auto enable = [&] { for (auto *event : irq) if (event) event->enable(); };
        const auto result = startRootChannel(*this, *pci, enable, [&] { disableSources(); }, state, !reconcile);
        dmaBlocked = result == Handover::DmaBusy;
        if (result != Handover::Ready) return false;
        beginNativeRootInventory(*this);
        scanAttempts = 0;
        startedRouters = {};
        replySource = -1;
        // Kick the standby worker outside the completion loop. Bootstrap
        // already owns a root read and uses the normal config deadline.
        timer->setTimeoutMS(reconcile ? 1 : TimeoutMs);
        return true;
    }

    // Undo resource preparation when the late consumer check defers _OSC.
    // The DMA pool survives that deferral for the disconnect worker.
    bool releasePreparation(IOService *owner, IOPCIDevice *pci, IOWorkLoop *loop) {
        for (auto *&event : irq) {
            if (event && event->getWorkLoop()) loop->removeEventSource(event);
            OSSafeReleaseNULL(event);
        }
        for (unsigned i = 0; i < maskWords; ++i)
            write(REG_RING_INTERRUPT_BASE + 4 * i, savedMasks[i]);
        maskWords = 0;
        OSSafeReleaseNULL(bar);
        if (savedCommand) {
            pci->setBusMasterEnable(!fenced && (command & 4) != 0);
            pci->setMemoryEnable((command & 2) != 0);
            savedCommand = false;
        }
        prepared = false;
        if (powerChanged) {
            if (!bstb::restorePreparationPower(*pci, originalPM, IOSleep)) {
                state = "PCI power rollback pending";
                rollbackPending = true;
                timer->setTimeoutMS(1000);
                return false;
            }
            powerChanged = false;
        }
        rollbackPending = false;
        if (opened) { pci->close(owner); opened = false; }
        return true;
    }
    void dispose(IOService *owner, IOPCIDevice *pci, IOWorkLoop *loop) {
        if (!stopForRemoval(pci)) { state = "DMA quiesce pending"; return; }
        if (!releasePreparation(owner, pci, loop)) return;
        if (dma && dma->getMemoryDescriptor()) dma->clearMemoryDescriptor();
        OSSafeReleaseNULL(dma);
        OSSafeReleaseNULL(memory);
        ctl.pool = nullptr;
        if (timer && timer->getWorkLoop()) loop->removeEventSource(timer);
        OSSafeReleaseNULL(timer);
    }
};
}} // namespace bstb::native
