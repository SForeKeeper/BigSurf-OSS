// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "ItlMld.hpp"
#include "StandbyPower.hpp"
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/IOCommandGate.h>
#include "NetworkAbi.hpp"

class BigSurfWiFi : public IOEthernetController {
    OSDeclareDefaultStructors(BigSurfWiFi)
    ItlMld *mld=nullptr;IOWorkLoop *workloop=nullptr;IOCommandGate *gate=nullptr;
    IOEthernetInterface *interface=nullptr;IOPCIDevice *pci=nullptr;
    bool attached=false,shuttingDown=false,stackBound=false,standbyAllowed=true;
    bigsurf::WifiStandbyCoordinator standby {};
    static IOReturn attachAction(OSObject *,void *,void *,void *,void *);
    static IOReturn detachAction(OSObject *,void *,void *,void *,void *);
    static IOReturn enableAction(OSObject *,void *,void *,void *,void *);
    static IOReturn disableAction(OSObject *,void *,void *,void *,void *);
    static IOReturn outputAction(OSObject *,void *,void *,void *,void *);
    static IOReturn powerAction(OSObject *,void *,void *,void *,void *);
    static IOReturn standbyAction(OSObject *,void *,void *,void *,void *);
    static IOReturn teardownStandbyAction(OSObject *,void *,void *,void *,void *);
    static IOReturn topResetAction(OSObject *,void *,void *,void *,void *);
    void publishStandbyProperties();
public:
    static bool moduleStart();
    static void moduleStop();
    bigsurf::Error requestTopReset();
    IOService *probe(IOService *,SInt32 *) override;
    bool start(IOService *) override;void stop(IOService *) override;void free() override;
    using IOEthernetController::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
    bool createWorkLoop() override;IOWorkLoop *getWorkLoop() const override;
    bool configureInterface(IONetworkInterface *) override;
    IOReturn registerWithPolicyMaker(IOService *) override;
    IOReturn setPowerState(unsigned long,IOService *) override;
    IOReturn enable(IONetworkInterface *) override;IOReturn disable(IONetworkInterface *) override;
    IOReturn getHardwareAddress(IOEthernetAddress *) override;
    UInt32 outputPacket(mbuf_t,void *) override;
    bool setLinkStatus(UInt32,const IONetworkMedium * =nullptr,UInt64 =0,OSData * =nullptr) override;
    UInt32 getFeatures() const override {return 0;}
    IOReturn setPromiscuousMode(IOEnetPromiscuousMode) override;
    IOReturn setMulticastMode(IOEnetMulticastMode) override;
    bool mlAssociationEnabled=false;
    ItlMld *backend() const {return mld;}
    IOEthernetInterface *networkInterface() const {return interface;}
    IOCommandGate *commandGate() const {return gate;}
    bool stopping() const {return __atomic_load_n(&shuttingDown,__ATOMIC_ACQUIRE);}
    void markStopping() {__atomic_store_n(&shuttingDown,true,__ATOMIC_RELEASE);}
};
