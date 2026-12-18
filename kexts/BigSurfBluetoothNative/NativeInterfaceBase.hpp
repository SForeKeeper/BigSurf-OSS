// SPDX-License-Identifier: GPL-2.0-or-later
// Exact x86_64 25G241 exported class declaration. No implementation/metaclass
// for this Apple class is defined here. See NativeABI.md for binary evidence.
#pragma once
#include <IOKit/IOService.h>
class IODMACommand;
class IOMapper;
class IOCommandGate;
class AppleConvergedIPCMemoryCommand;
class AppleConvergedIPCIOCommand;
struct ACIPCSharedMemoryOptions;
enum AppleConvergedIPCIODirection : unsigned;
enum acipcDirection : unsigned;
struct IOACIPCCompletion {
    void *target;
    void (*action)(void *,void *,IOReturn,uint64_t,void *);
    void *parameter;
};
static_assert(sizeof(IOACIPCCompletion)==24,"native completion descriptor");
class AppleConvergedIPCInterface : public IOService {
    OSDeclareAbstractStructors(AppleConvergedIPCInterface)
private:
    unsigned char nativeTail[0x48];
public:
    bool matchPropertyTable(OSDictionary *,SInt32 *) override;
    virtual IOReturn prepareImageCommand(IOMemoryDescriptor *,IODMACommand **);
    virtual IOReturn finishImageCommand(IODMACommand **);
    virtual IOReturn sendImage(IODMACommand **,unsigned,void **,IOACIPCCompletion *);
    virtual IOReturn readRegister(unsigned,unsigned char *,unsigned *);
    virtual IOReturn prepareMemoryCommand(IOMemoryDescriptor *,AppleConvergedIPCIODirection,AppleConvergedIPCMemoryCommand **,bool);
    virtual IOReturn finishMemoryCommand(AppleConvergedIPCMemoryCommand **);
    virtual IOReturn write(AppleConvergedIPCMemoryCommand **,IOACIPCCompletion *);
    virtual IOReturn read(AppleConvergedIPCMemoryCommand **,uint64_t *,void **,IOACIPCCompletion *);
    virtual IOReturn abortChannel(acipcDirection,IOACIPCCompletion *);
    virtual IOReturn startChannel(acipcDirection,IOACIPCCompletion *);
    virtual IOCommandGate *getCommandGate() const;
    virtual AppleConvergedIPCIOCommand *getIOCommand();
    virtual uint64_t getMaxChunkSize() const;
    virtual IOMapper *getMapper() const;
    virtual bool isSkywalkEnabled() const;
    virtual IOReturn mapSharedMemory(IOMemoryDescriptor *,uint16_t,ACIPCSharedMemoryOptions *,IOACIPCCompletion *);
    virtual bool compareProp(OSDictionary *,const OSSymbol *);
};
static_assert(sizeof(IOService)==0x88,"exact Tahoe IOService prefix");
static_assert(sizeof(AppleConvergedIPCInterface)==0xd0,"exact native interface layout");
