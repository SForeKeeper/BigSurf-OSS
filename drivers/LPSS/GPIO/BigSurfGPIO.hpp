// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "VoodooGPIO.hpp"
#include "LunarRegisters.hpp"
#include <IOKit/IOFilterInterruptEventSource.h>
struct LunarMMIO {
    volatile UInt32 *base=nullptr;
    uint32_t read(uint32_t offset) {return base[offset/4];}
    void write(uint32_t offset,uint32_t value) {base[offset/4]=value;}
};
class BigSurfGPIO : public VoodooGPIO {
    OSDeclareDefaultStructors(BigSurfGPIO);
    using super = VoodooGPIO;
    IOMemoryMap *mapping=nullptr;
    IOFilterInterruptEventSource *event=nullptr;
    // Lock order: lock (outer, sleepable) -> irqLock (inner, IRQ-disabled leaf
    // spinlock shared with filterInterrupt). Both survive stop() until free().
    IORecursiveLock *lock=nullptr;
    IOSimpleLock *irqLock=nullptr;
    LunarMMIO mmio;
    Lunar::Topology topology{};
    Lunar::SharedCommunityInterrupt sharedIrq{}; // irqLock only
    UInt32 revision=0;
    struct Client {OSObject *target; IOInterruptAction action; void *ref; unsigned type; bool enabled; bool wake; Lunar::SavedInterrupt saved; Lunar::SavedInterrupt configured;};
    Client clients[256]{};
    Lunar::DirectInterrupt direct{};
    UInt32 originalRestores=0, directRetakes=0;
    IOReturn restoreSurfaceTouch(); // Caller holds lock and guarantees awake MMIO.
    void dispatchPending(Lunar::Registers<LunarMMIO> &,unsigned,bool);
    bool stopped=true, pmStarted=false, wakeCapable=false, faultedAwake=false;
    bool powerButtonWakeCapable=false, powerButtonWakeRetained=false;
    UInt32 powerButtonWakeCount=0, powerButtonWakeStatus=0;
    UInt32 sleeps=0, resumes=0, restoreFailures=0, restored=0, wakeObservations=0, callbacks=0, parentInterrupts=0, strayMasked=0;
    void diagnostics();
    static bool filterInterrupt(OSObject *,IOFilterInterruptEventSource *);
    static void interrupt(OSObject *,IOInterruptEventSource *,int);
    bool firmware(IOACPIPlatformDevice *);
public:
    IOReturn setPowerState(unsigned long,IOService *) override;
    IOReturn setWakeEnabledForPin(int,bool) override;
    IOReturn readInputForPin(int, bool *) override;
    bool init(OSDictionary * = nullptr) override;
    void free() override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    IOReturn registerInterrupt(int,OSObject *,IOInterruptAction,void *) override;
    IOReturn unregisterInterrupt(int) override;
    IOReturn enableInterrupt(int) override;
    IOReturn disableInterrupt(int) override;
    IOReturn getInterruptType(int,int *) override;
    IOReturn setInterruptTypeForPin(int,int) override;
    IOReturn registerSurfaceTouchInterrupt(IOService *,UInt32,bool,OSObject *,IOInterruptAction,void *) override;
};
