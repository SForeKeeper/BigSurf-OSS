// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "NativeInterfaceBase.hpp"
#include <IOKit/IOCommandGate.h>
class BigSurfBTNativeAdapter;
class BigSurfBTNativeInterface : public AppleConvergedIPCInterface {
    OSDeclareDefaultStructors(BigSurfBTNativeInterface)
public:
    bool configure(BigSurfBTNativeAdapter *,unsigned);
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOWorkLoop *getWorkLoop() const override;
    bool matchPropertyTable(OSDictionary *,SInt32 *) override;
    IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
    IOReturn prepareImageCommand(IOMemoryDescriptor *,IODMACommand **) override;
    IOReturn finishImageCommand(IODMACommand **) override;
    IOReturn sendImage(IODMACommand **,unsigned,void **,IOACIPCCompletion *) override;
    IOReturn readRegister(unsigned,unsigned char *,unsigned *) override;
    IOReturn prepareMemoryCommand(IOMemoryDescriptor *,AppleConvergedIPCIODirection,AppleConvergedIPCMemoryCommand **,bool) override;
    IOReturn finishMemoryCommand(AppleConvergedIPCMemoryCommand **) override;
    IOReturn write(AppleConvergedIPCMemoryCommand **,IOACIPCCompletion *) override;
    IOReturn read(AppleConvergedIPCMemoryCommand **,uint64_t *,void **,IOACIPCCompletion *) override;
    IOReturn abortChannel(acipcDirection,IOACIPCCompletion *) override;
    IOReturn startChannel(acipcDirection,IOACIPCCompletion *) override;
    IOCommandGate *getCommandGate() const override;
    AppleConvergedIPCIOCommand *getIOCommand() override;
    uint64_t getMaxChunkSize() const override;
    IOMapper *getMapper() const override;
    bool isSkywalkEnabled() const override;
    IOReturn mapSharedMemory(IOMemoryDescriptor *,uint16_t,ACIPCSharedMemoryOptions *,IOACIPCCompletion *) override;
    bool compareProp(OSDictionary *,const OSSymbol *) override;
    unsigned protocol() const { return index; }
    BigSurfBTNativeAdapter *adapter() const { return parent; }
private:
    BigSurfBTNativeAdapter *parent=nullptr;
    unsigned index=0;
    IOCommandGate *gate=nullptr;
};
