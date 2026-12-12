// SPDX-License-Identifier: BSD-3-Clause
// The exact BigSurfWiFi::setLinkStatus body (extracted by
// tools/test-be201-runtime.py) runs against a double of the two
// IONetworkingFamily routines that turn a link report into the interface's
// link quality. The sequence is the one the driver produces: the report from
// start, the interface attach, port authorization, a disconnect, and a
// reconnect. apsd refuses an interface whose quality is off (#1042).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
using UInt32=uint32_t;using UInt64=uint64_t;
struct OSData;
// net/if_media.h and IONetworkMedium.h values.
constexpr UInt32 IFM_ETHER=0x20,IFM_AUTO=0,IFM_NMASK=0xe0,kIONetworkLinkValid=1,kIONetworkLinkActive=2;
constexpr UInt32 kIOMediumEthernetAuto=IFM_AUTO|IFM_ETHER;
// XNU IFNET_LQM_THRESH_UNKNOWN, _OFF and _GOOD.
constexpr int QualityUnknown=-1,QualityOff=-2,QualityGood=100;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
struct IONetworkMedium {UInt32 type=0;UInt32 getType() const {return type;}};
// IONetworkingFamily 25G241 (x86_64 kext in the KDK), reduced to the link
// quality rule:
// - IONetworkController::setLinkStatus sends a link event when one of the
//   low three status bits changes: link down for valid without active, link
//   up otherwise. The event's linkType is medium->getType(), 0 for no medium.
// - IOEthernetInterface::inputEvent calls ifnet_set_link_quality only for an
//   event whose linkType is IFM_ETHER: 100 on link up, -2 on link down.
// - IONetworkInterface::attachToDataLinkLayer sets 100 or -2 from the status
//   of a valid link when the ifnet is created.
class IOEthernetController {
public:
    UInt32 status=0;int quality=QualityUnknown;bool hasIfnet=false;const IONetworkMedium *selected=nullptr;
    virtual ~IOEthernetController()=default;
    const IONetworkMedium *getSelectedMedium() const {return selected;}
    virtual bool setLinkStatus(UInt32 next,const IONetworkMedium *medium,UInt64,OSData *) {
        const UInt32 changed=(next^status)&7,linkType=medium?medium->getType():0;status=next;
        if(changed && hasIfnet && (linkType&IFM_NMASK)==IFM_ETHER)quality=(next&3)==kIONetworkLinkValid?QualityOff:QualityGood;
        return true;
    }
    void attachToDataLinkLayer() {
        hasIfnet=true;
        if(status&kIONetworkLinkValid)quality=status&kIONetworkLinkActive?QualityGood:QualityOff;
    }
};
struct ItlMld {bool portAuthorized=false;bool authorized() const {return portAuthorized;}};
class BigSurfWiFi:public IOEthernetController {
public:
    ItlMld *mld=nullptr;
    bool setLinkStatus(UInt32,const IONetworkMedium * =nullptr,UInt64 =0,OSData * =nullptr) override;
};
#include "BigSurfWiFiLinkProduction.inc"

int main() {
    const IONetworkMedium ethernet{kIOMediumEthernetAuto};ItlMld mld;
    BigSurfWiFi wifi;wifi.mld=&mld;wifi.selected=&ethernet;
    // start reports a valid, inactive link before the network stack creates
    // the ifnet; the attach then sets the quality the Surface shows at boot.
    wifi.setLinkStatus(kIONetworkLinkValid);wifi.attachToDataLinkLayer();
    check(wifi.quality==QualityOff,"a valid, inactive link attaches with link quality off");
    // ItlMld::publishLink(true) after the 4-way handshake authorizes the port.
    mld.portAuthorized=true;wifi.setLinkStatus(kIONetworkLinkValid|kIONetworkLinkActive);
    check(wifi.status==(kIONetworkLinkValid|kIONetworkLinkActive) && wifi.quality==QualityGood,
          "an authorized link up reports good link quality");
    // The report every disconnect, connection-loss and firmware-restart path
    // of ItlMld makes.
    mld.portAuthorized=false;wifi.setLinkStatus(kIONetworkLinkValid);
    check(wifi.status==kIONetworkLinkValid && wifi.quality==QualityOff,"link down reports link quality off");
    // An active report while the port is closed is published as link down.
    wifi.setLinkStatus(kIONetworkLinkValid|kIONetworkLinkActive);
    check(wifi.status==kIONetworkLinkValid && wifi.quality==QualityOff,"an unauthorized link up leaves link quality off");
    mld.portAuthorized=true;wifi.setLinkStatus(kIONetworkLinkValid|kIONetworkLinkActive);
    check(wifi.quality==QualityGood,"the reconnected link reports good link quality again");
    std::printf("PASS LinkQualityProductionTests checks=%u\n",checks);
}
