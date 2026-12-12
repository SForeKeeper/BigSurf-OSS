/* SPDX-License-Identifier: BSD-3-Clause */
#include "NetworkConfig.h"
#include "ServiceConfig.h"
#include <SystemConfiguration/SystemConfiguration.h>
#include <unistd.h>

int BSNetworkEnsureWithOps(const char *name,const struct BSNetworkConfigOps *ops,void *context) {
    if(!name || !BSServiceInterfaceValid(name) || !ops || !ops->begin || !ops->find ||
       !ops->create || !ops->commit || !ops->apply || !ops->finish)return BS_NETWORK_INVALID;
    int result=ops->begin(context);
    if(result) {ops->finish(context);return result;}
    const int existing=ops->find(context,name);
    if(existing<0)result=BS_NETWORK_FAILED;
    else if(existing)result=BS_NETWORK_EXISTING;
    else if(!ops->create(context,name) || !ops->commit(context))result=BS_NETWORK_FAILED;
    else result=ops->apply(context)?BS_NETWORK_CREATED:BS_NETWORK_COMMITTED_NOT_APPLIED;
    ops->finish(context);return result;
}

struct NativeNetwork {
    SCPreferencesRef preferences;
    SCNetworkSetRef location;
    int locked;
};
static int begin(void *opaque) {
    struct NativeNetwork *n=opaque;
    n->preferences=SCPreferencesCreate(NULL,CFSTR("BigSurf WiFi provisioning"),NULL);
    if(!n->preferences)return BS_NETWORK_FAILED;
    if(!SCPreferencesLock(n->preferences,false))return BS_NETWORK_BUSY;
    n->locked=1;n->location=SCNetworkSetCopyCurrent(n->preferences);
    return n->location?0:BS_NETWORK_FAILED;
}
static int nameMatches(SCNetworkInterfaceRef interface,const char *name) {
    if(!interface)return 0;
    CFStringRef bsd=SCNetworkInterfaceGetBSDName(interface);
    CFStringRef wanted=CFStringCreateWithCString(NULL,name,kCFStringEncodingASCII);
    const int same=bsd && wanted && CFEqual(bsd,wanted);
    if(wanted)CFRelease(wanted);return same;
}
static int find(void *opaque,const char *name) {
    struct NativeNetwork *n=opaque;
    CFArrayRef services=SCNetworkSetCopyServices(n->location);
    if(!services)return -1;
    int found=0;
    for(CFIndex i=0;i<CFArrayGetCount(services);++i) {
        SCNetworkServiceRef service=(SCNetworkServiceRef)CFArrayGetValueAtIndex(services,i);
        if(nameMatches(SCNetworkServiceGetInterface(service),name)){found=1;break;}
    }
    CFRelease(services);return found;
}
static int protocolMethod(SCNetworkServiceRef service,CFStringRef type,CFStringRef key,CFStringRef value) {
    SCNetworkProtocolRef protocol=SCNetworkServiceCopyProtocol(service,type);
    if(!protocol)return 0;
    const void *keys[]={key},*values[]={value};
    CFDictionaryRef configuration=CFDictionaryCreate(NULL,keys,values,1,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    const int ok=configuration && SCNetworkProtocolSetConfiguration(protocol,configuration) && SCNetworkProtocolSetEnabled(protocol,true);
    if(configuration)CFRelease(configuration);CFRelease(protocol);return ok;
}
static int create(void *opaque,const char *name) {
    struct NativeNetwork *n=opaque;
    CFArrayRef interfaces=SCNetworkInterfaceCopyAll();
    if(!interfaces)return 0;
    SCNetworkInterfaceRef interface=NULL;
    for(CFIndex i=0;i<CFArrayGetCount(interfaces);++i) {
        SCNetworkInterfaceRef candidate=(SCNetworkInterfaceRef)CFArrayGetValueAtIndex(interfaces,i);
        CFStringRef type=SCNetworkInterfaceGetInterfaceType(candidate);
        if(nameMatches(candidate,name) && type && CFEqual(type,kSCNetworkInterfaceTypeEthernet)) {
            interface=candidate;break;
        }
    }
    if(!interface){CFRelease(interfaces);return 0;}
    /* Snapshot current explicit priority. For an unordered location retain its
     * existing service enumeration before appending the new service. Never put
     * WiFi ahead of the wired management service. */
    CFArrayRef oldOrder=SCNetworkSetGetServiceOrder(n->location);
    CFMutableArrayRef order=oldOrder?CFArrayCreateMutableCopy(NULL,0,oldOrder):CFArrayCreateMutable(NULL,0,&kCFTypeArrayCallBacks);
    if(!order){CFRelease(interfaces);return 0;}
    if(!oldOrder) {
        CFArrayRef existing=SCNetworkSetCopyServices(n->location);
        if(!existing){CFRelease(order);CFRelease(interfaces);return 0;}
        for(CFIndex i=0;i<CFArrayGetCount(existing);++i) {
            SCNetworkServiceRef s=(SCNetworkServiceRef)CFArrayGetValueAtIndex(existing,i);
            CFArrayAppendValue(order,SCNetworkServiceGetServiceID(s));
        }
        CFRelease(existing);
    }
    SCNetworkServiceRef service=SCNetworkServiceCreate(n->preferences,interface);
    CFRelease(interfaces);
    int ok=service && SCNetworkServiceSetName(service,CFSTR("BigSurf WiFi")) &&
        SCNetworkServiceEstablishDefaultConfiguration(service) && SCNetworkServiceSetEnabled(service,true) &&
        protocolMethod(service,kSCNetworkProtocolTypeIPv4,kSCPropNetIPv4ConfigMethod,kSCValNetIPv4ConfigMethodDHCP) &&
        protocolMethod(service,kSCNetworkProtocolTypeIPv6,kSCPropNetIPv6ConfigMethod,kSCValNetIPv6ConfigMethodAutomatic) &&
        SCNetworkSetAddService(n->location,service);
    if(ok) {
        CFArrayAppendValue(order,SCNetworkServiceGetServiceID(service));
        ok=SCNetworkSetSetServiceOrder(n->location,order);
    }
    if(service)CFRelease(service);CFRelease(order);return ok;
}
static int commit(void *opaque) {return SCPreferencesCommitChanges(((struct NativeNetwork *)opaque)->preferences);}
static int apply(void *opaque) {return SCPreferencesApplyChanges(((struct NativeNetwork *)opaque)->preferences);}
static void finish(void *opaque) {
    struct NativeNetwork *n=opaque;
    if(n->location)CFRelease(n->location);
    if(n->locked)SCPreferencesUnlock(n->preferences);
    if(n->preferences)CFRelease(n->preferences);
    *n=(struct NativeNetwork){0};
}
int BSNetworkEnsure(const char *name) {
    if(geteuid()!=0)return BS_NETWORK_PERMISSION;
    struct NativeNetwork native={0};
    const struct BSNetworkConfigOps ops={begin,find,create,commit,apply,finish};
    return BSNetworkEnsureWithOps(name,&ops,&native);
}
