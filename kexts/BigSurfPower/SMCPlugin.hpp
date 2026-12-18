// Kernel part of the -bsp-smc VirtualSMC plugin. Included once,
// inside BigSurfPower.cpp's anonymous namespace, after Transport, cpuNumber, schedule and symbols.
//
// No link-time dependency on VirtualSMC: its plugin interface is IOKit-level (a first-publish
// notification on the "APP0001" service name and callPlatformFunction("VirtualSMCSubmitPlugin")
// with a VirtualSMCAPI::Plugin, VirtualSMC kern_vsmc.cpp callPlatformFunction). The SDK's exported
// helpers are not called: registerHandler is the notification below, addKey is the push_back below,
// and the value's init/update are three field stores and a memcpy (VirtualSMC kern_value.cpp).
// SMCValue overrides every non-inline virtual of VirtualSMCValue, so the binary imports no
// VirtualSMC symbol (tools/build-power.py fails the build if it does). Without VirtualSMC the
// notification never fires and nothing else happens.
struct SMCState : bsp::smc::Shared {
    void *refresh {};
    uint64_t cpuMask {}, refreshes {};
    uint32_t submitted {};
    unsigned keys {};
};
SMCState smcState;
VirtualSMCAPI::Plugin smcPlugin {xStringify(PRODUCT_NAME),parseModuleVersion(xStringify(MODULE_VERSION)),VirtualSMCAPI::Version,{},{}};
void smcStatus(const char *text) {
    IOLog("BigSurfPower: build=%s smc %s\n",BSP_BUILD_ID,text);
    if(auto root=IORegistryEntry::getRegistryRoot())root->setProperty("BigSurfPowerSMC",text);
}
void scheduleNS(void *call,uint64_t ns) {
    uint64_t deadline=0;
    reinterpret_cast<void(*)(uint32_t,uint32_t,uint64_t*)>(symbols[contract::Deadline])(uint32_t(ns>UINT32_MAX?UINT32_MAX:ns),1,&deadline);
    reinterpret_cast<int(*)(void*,uint64_t)>(symbols[contract::ScheduleCall])(call,deadline);
}
class SMCValue final : public VirtualSMCValue {
    bsp::smc::Key key;
public:
    explicit SMCValue(const bsp::smc::Key &k) : key(k) {
        size=2;type=k.type;attr=SMC_KEY_ATTRIBUTE_READ;serializeLevel=SerializeLevel::None;
    }
    SMC_RESULT update(const SMC_DATA *src) override {memcpy(data,src,size);return SmcSuccess;}
protected:
    SMC_RESULT readAccess() override {
        Transport io;
        bsp::smc::read(key,smcState,io,mach_absolute_time(),data,[](uint64_t delay){scheduleNS(smcState.refresh,delay);});
        return SmcSuccess;
    }
};
// One NOSYNC cross-call per CPU that reads only IA32_THERM_STATUS (Linux coretemp reads it on the
// core it describes); interrupts stay on in the caller and nobody waits.
void smcCoreRead(void*) {Transport io;bsp::smc::refreshCore(smcState,io,cpuNumber());}
void smcRefresh(void*,void*) {
    constexpr int NoSync=2; // osfmk/i386/mp_events.h: typedef enum { SYNC, ASYNC, NOSYNC } mp_sync_t
    reinterpret_cast<int(*)(uint64_t,int,void(*)(void*),void*)>(symbols[contract::CpusCall])(smcState.cpuMask,NoSync,smcCoreRead,nullptr);
    __atomic_fetch_add(&smcState.refreshes,UINT64_C(1),__ATOMIC_RELAXED);
    if(bsp::smc::afterRefresh(smcState.clock,mach_absolute_time()))scheduleNS(smcState.refresh,bsp::smc::RefreshNS);
}
// Read-only counters: whether the cache refresh runs only while keys are read.
int smcSysctl SYSCTL_HANDLER_ARGS {
    char text[256];auto &s=smcState;const uint64_t now=mach_absolute_time();
    const uint64_t lastRead=__atomic_load_n(&s.clock.lastRead,__ATOMIC_RELAXED),lastRefresh=__atomic_load_n(&s.clock.lastRefresh,__ATOMIC_RELAXED);
    snprintf(text,sizeof(text),"submitted=%u keys=%u reads=%llu refreshes=%llu armed=%u last_read_ms_ago=%llu last_refresh_ms_ago=%llu",
        __atomic_load_n(&s.submitted,__ATOMIC_RELAXED),s.keys,__atomic_load_n(&s.reads,__ATOMIC_RELAXED),__atomic_load_n(&s.refreshes,__ATOMIC_RELAXED),
        __atomic_load_n(&s.clock.armed,__ATOMIC_RELAXED),lastRead && now>lastRead?(now-lastRead)/1000000:0,lastRefresh && now>lastRefresh?(now-lastRefresh)/1000000:0);
    return SYSCTL_OUT(req,text,strlen(text)+1);
}
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,smc,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,smcSysctl,"A","-bsp-smc key reads and cache refreshes");
bool smcPublished(void*,void*,IOService *vsmc,IONotifier*) {
    if(!vsmc || __atomic_load_n(&smcState.submitted,__ATOMIC_ACQUIRE))return false;
    auto self=ADDPR(selfInstance);char text[160];
    if(!self){smcStatus("not submitted: no BigSurfPower service");return false;}
    const IOReturn result=vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin,true,self,&smcPlugin,nullptr,nullptr);
    if(result==kIOReturnSuccess)__atomic_store_n(&smcState.submitted,1,__ATOMIC_RELEASE);
    snprintf(text,sizeof(text),"%s keys=%u to %s result=0x%x",result==kIOReturnSuccess?"submitted":"submission failed",smcState.keys,vsmc->getName(),result);
    smcStatus(text);
    return result==kIOReturnSuccess;
}
void smcStart(void *(*allocate)(void(*)(void*,void*),void*)) {
    auto &s=smcState;Transport io;uint64_t value=0;char text[160];
    // Linux coretemp/x86_pkg_temp read TjMax once at probe.
    if(!io.read(0x1a2,s.target) || !bsp::thermal(s.target,UINT64_C(1)<<31,true).valid){smcStatus("inactive: no TjMax");return;}
    io.read(0x606,s.unit);
    const bool pp0=io.read(0x639,value) && value, pp1=io.read(0x641,value) && value;
    unsigned cores=0;
    for(unsigned i=0;i<bsp::MaxCPUs;++i)if(cpus[i].seen){++cores;s.cpuMask|=UINT64_C(1)<<i;}
    bsp::smc::Key keys[bsp::smc::MaxKeys];
    s.keys=bsp::smc::buildKeys(keys,cores,pp0,pp1);
    for(unsigned i=0;i<s.keys;++i) {
        auto v=new SMCValue(keys[i]);
        if(!v || !smcPlugin.data.push_back<4>(VirtualSMCKeyValue::create(keys[i].name,v))){smcStatus("inactive: key allocation failed");return;}
    }
    s.refresh=allocate(smcRefresh,nullptr);
    if(!s.refresh){smcStatus("inactive: refresh allocation failed");return;}
    registerPowerNode();sysctl_register_oid(&sysctl__kern_bigsurf_power_smc);
    auto matching=IOService::nameMatching(VirtualSMCAPI::ServiceName);
    if(!matching){smcStatus("inactive: matching allocation failed");return;}
    snprintf(text,sizeof(text),"waiting for %s keys=%u pp0=%u pp1=%u tjmax=%u",VirtualSMCAPI::ServiceName,s.keys,pp0,pp1,unsigned((s.target>>16)&255));
    smcStatus(text);
    // Fires at once if VirtualSMC is already published, else when it publishes; never without it.
    if(!IOService::addMatchingNotification(gIOFirstPublishNotification,matching,smcPublished,nullptr))smcStatus("inactive: notification failed");
    matching->release();
}
