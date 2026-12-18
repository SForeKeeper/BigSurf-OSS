// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include "BootDma.hpp"

class BigSurfBE201WiFi : public IOService {
    OSDeclareDefaultStructors(BigSurfBE201WiFi)
    IOPCIDevice *pci = nullptr;
    IOMemoryMap *bar = nullptr;
    bool opened = false;
    bool enabledMemory = false;
    IOWorkLoop *loop = nullptr;
    IOInterruptEventSource *interrupt = nullptr;
    bool interruptAdded = false;
    be201::BootDma dma;
    static void interruptAction(OSObject *, IOInterruptEventSource *, int);
    void releaseResources();
    void bootFirmware();
public:
    IOService *probe(IOService *, SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
};
