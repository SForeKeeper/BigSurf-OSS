// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include "FirmwareCore.hpp"
// A one-shot ROM command diagnostic, independent of Apple's Bluetooth ABI.
class BE201ActiveTransport {
public:
    bool run(IOService *owner, IOPCIDevice *device, IOMemoryMap *mapping);
    void finish();
    void handle();
private:
    IOService *owner {nullptr}; IOPCIDevice *pci {nullptr}; IOMemoryMap *bar {nullptr};
    IOBufferMemoryDescriptor *memory {nullptr}; IODMACommand *dma {nullptr};
    IOWorkLoop *loop {nullptr}; IOInterruptEventSource *interrupt {nullptr};
    IOLock *stateLock {nullptr};
    uint8_t *bytes {nullptr}; uint64_t address {0};
    bool interruptAdded {false}, published {false}, masterChanged {false};
    bool masterWasEnabled {false}, response {false}, failed {false}, gp0 {false};
    uint32_t interruptCount {0}, txCompletionCount {0}, rxCompletionCount {0};
    uint32_t lastBoot {0};
    uint64_t firmwareDeadline {0};
    uint16_t outstandingTX {0}; bool txPending {false}, bootRingsReset {false};
    uint16_t expectedOpcode {0}; uint8_t expectedImage {0};
    bool commandDone {false}, txDone {false}, bootEvent {false}, d0Pending {false},
        d0Done {false}, downloadDone {false};
    uint8_t lastEvent[257] {}; size_t lastEventSize {0};
    be201bt::Version version {};
    uint32_t read(size_t offset) const; void write(size_t offset, uint32_t value);
    bool allocate(); bool setupInterrupt(); bool reset(); bool startROM();
    void postRX(); bool command();
    bool send(uint16_t opcode,const uint8_t *parameters,size_t length,bool boot=false);
    void event(const uint8_t *data,size_t size);
    bool firmware(); bool secure(uint8_t type,const uint8_t *data,size_t size);
    bool download(const uint8_t *data,size_t size,uint32_t &bootAddress);
    bool boot(uint8_t image,uint32_t address);
    static void action(OSObject *, IOInterruptEventSource *, int);
    // Callback ownership is the parent IOService, which forwards to handle().
};
