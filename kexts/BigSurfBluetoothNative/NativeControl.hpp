// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "NativeControlBase.hpp"
class BigSurfBTNativeAdapter;
class BigSurfBTNativeControl : public AppleConvergedIPCControl {
    OSDeclareDefaultStructors(BigSurfBTNativeControl)
public:
    bool configure(BigSurfBTNativeAdapter *);
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    void systemWillShutdown(IOOptionBits) override;
    IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;
    IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;
    void close(IOService *,IOOptionBits) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn setPowerState(unsigned long,IOService *) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
    bool matchPropertyTable(OSDictionary *,SInt32 *) override;
    IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
    void linkDown(uint32_t);
    BigSurfBTNativeAdapter *adapter() const { return parent; }
private:
    BigSurfBTNativeAdapter *parent=nullptr;
    IOReturn createDeviceFunction(bool,unsigned) override;
};
