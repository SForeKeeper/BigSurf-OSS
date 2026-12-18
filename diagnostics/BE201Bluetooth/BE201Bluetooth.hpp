// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
class BE201ActiveTransport;
class BigSurfBE201Bluetooth : public IOService {
    OSDeclareDefaultStructors(BigSurfBE201Bluetooth)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    void transportInterrupt();
private:
    BE201ActiveTransport *transport {nullptr};
    IOPCIDevice *pci {nullptr};
    IOMemoryMap *bar {nullptr};
    bool opened {false};
    bool memoryWasEnabled {false};
    bool memoryChanged {false};
    void releaseResources();
    uint32_t readRegister(size_t offset) const;
};
