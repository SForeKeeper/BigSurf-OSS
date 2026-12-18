#pragma once
#include <IOKit/IOLib.h>
#define BIGSURF_ACCEL_CLAIM_KEY "bigsurfxe-claimed"
class IOFramebuffer;
class BigSurfAccel:public IOService {public:IOFramebuffer *fFramebuffers[4]={};unsigned fFramebufferCount=0;};
class AppleGraphicsDeviceControl:public IOService {public:bool start(IOService *) override;};
class BigSurfAGDC:public AppleGraphicsDeviceControl {public:
 IOService *fDisplayPCI=nullptr;IOFramebuffer *fDisplayFramebuffers[4]={};unsigned fDisplayCount=0;volatile int fAssociationReported=0;
 void free() override; struct AGDCProbe *fProbe=nullptr; IOReturn setEdrSdp(const unsigned long *,unsigned long); IOReturn postGammaCapability(struct BigSurfAGDCExtendedCapability &);
 bool start(IOService *) override;
 IOReturn vendor_doDeviceAttribute(unsigned int,unsigned long *,unsigned long,unsigned long *,unsigned long *,IOExternalMethodArguments *);
};
