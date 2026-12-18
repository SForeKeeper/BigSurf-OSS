// SPDX-License-Identifier: MIT
// Compile the production adapter with a small IOKit fake and the real portable DRM core.
#define BIGSURF_ACCEL_KEXT 1
#include "../src/DrmClient.cpp"
#include "../../BigSurfXe/tests/core/Check.hpp"
#include <cstring>
#include <cerrno>
bool allocFail=false, initFail=false, attachFail=false, startFail=false;
uint64_t stubNow=0;
bool rootUser=false, adminUser=false, is64=true; int credentials=0, delegated=0;
task_t clientTask=reinterpret_cast<void *>(0x1234); OSObject truth; OSObject *kOSBooleanTrue=&truth;
OSObject *displayEntitlement=nullptr;
OSObject *IOUserClient::copyClientEntitlement(task_t task, const char *name) {
 CHECK(task==clientTask); CHECK(!std::strcmp(name,"com.apple.private.iokit.displayservice"));
 if(displayEntitlement) displayEntitlement->retain(); return displayEntitlement;
}
kauth_cred_t kauth_cred_get() { ++credentials; return nullptr; }
extern "C" int kauth_cred_issuser(kauth_cred_t) { return rootUser; }
int kauth_cred_ismember_gid(kauth_cred_t, gid_t gid, int *member) { CHECK_EQ(gid,80u); *member=adminUser; return 0; }
proc_t proc_self() { return reinterpret_cast<void *>(1); }
int proc_is64bit(proc_t) { return is64; } void proc_rele(proc_t) {}
struct Nub : IOService {
 int opens=0, ioctls=0, closes=0, openErr=0, ioctlErr=0; bool unavailable=false; unsigned long cmd=0; int lastMinor=-1;
 int busyReads=0, busyErr=0; uint64_t busyNs=0;   // #1050: "bsxeClientBusy" answers busyNs or busyErr
 IOReturn callPlatformFunction(const char *name, bool, void *a, void *b, void *c, void *d) override {
  if (unavailable) return kIOReturnOffline;
  if (!std::strcmp(name,"bsxeDrmOpen")) { ++opens; CHECK(std::strcmp(static_cast<char *>(a),"dri/renderD128")==0);
    *static_cast<int *>(b)=314; *static_cast<int *>(c)=openErr; return 0; }
  if (!std::strcmp(name,"bsxeDrmIoctl")) { ++ioctls; lastMinor=*static_cast<int *>(a); cmd=*static_cast<unsigned long *>(b);
    *static_cast<int *>(d)=ioctlErr; return 0; }
  if (!std::strcmp(name,"bsxeClientBusy")) { auto *q=static_cast<BsxeClientBusy *>(a); ++busyReads;
    CHECK_EQ(q->version,BSXE_CLIENT_BUSY_VERSION); CHECK_EQ(q->minor,314);
    CHECK_EQ(closes,0);   // a reading never names a minor after its open was closed
    // the open's time split over two engine classes: the client publishes their sum
    q->err=busyErr; if (!busyErr) { q->reading.ns[0]=busyNs-busyNs/4; q->reading.ns[3]=busyNs/4; } return 0; }
  CHECK(!std::strcmp(name,"bsxeDrmClose")); ++closes; lastMinor=*static_cast<int *>(a); return 0;
 }
};
int main() {
 BigSurfAccel accel; Nub nub; accel.provider=&nub; IOUserClient *handler=nullptr;
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,5,&handler),77); CHECK_EQ(delegated,1); CHECK_EQ(credentials,0);
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,nullptr),kIOReturnBadArgument);
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler),kIOReturnNotPrivileged); CHECK(!handler);
 adminUser=true; is64=false;
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler),kIOReturnBadArgument);
 is64=true; adminUser=false;
 displayEntitlement=&truth; // NotAdmin exception: bound head and display-service entitlement only
 CHECK_EQ(accel.newUserClient(clientTask,nullptr,bsxe::kDrmClientType,&handler),kIOReturnNotPrivileged);
 accel.fPresentationReady=true; displayEntitlement=nullptr;
 CHECK_EQ(accel.newUserClient(clientTask,nullptr,bsxe::kDrmClientType,&handler),kIOReturnNotPrivileged);
 OSObject wrongDisplay; displayEntitlement=&wrongDisplay;
 CHECK_EQ(accel.newUserClient(clientTask,nullptr,bsxe::kDrmClientType,&handler),kIOReturnNotPrivileged);
 CHECK_EQ(wrongDisplay.objectRefs,1); displayEntitlement=&truth; is64=false;
 CHECK_EQ(accel.newUserClient(clientTask,nullptr,bsxe::kDrmClientType,&handler),kIOReturnBadArgument);
 is64=true; CHECK_EQ(accel.newUserClient(clientTask,nullptr,bsxe::kDrmClientType,&handler),0);
 CHECK(handler); CHECK_EQ(handler->clientClose(),0); handler->release(); handler=nullptr; CHECK_EQ(truth.objectRefs,1);
 nub.opens=0; nub.closes=0; accel.fPresentationReady=false; displayEntitlement=nullptr; rootUser=true;
 for (int f=0; f<4; ++f) {
  allocFail=f==0; initFail=f==1; attachFail=f==2; startFail=f==3;
  CHECK(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler)!=kIOReturnSuccess); CHECK(!handler); CHECK_EQ(nub.refs,1);
 }
 allocFail=initFail=attachFail=startFail=false; nub.openErr=ENOENT;
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler),kIOReturnNoDevice); CHECK_EQ(nub.refs,1);
 nub.openErr=0; CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler),0);
 CHECK(handler); CHECK_EQ(nub.refs,3);   // the client's reference and its GPU time's (#1050)
 auto *client=static_cast<IOAccelBigSurfDRMClient *>(handler);
 uint64_t command=0x20006401u, result=999; IOExternalMethodArguments args{};
 args.scalarInput=&command; args.scalarInputCount=1; args.scalarOutput=&result; args.scalarOutputCount=1;
 CHECK_EQ(client->externalMethod(0,&args,nullptr,nullptr,nullptr),0); CHECK_EQ(result,0u); CHECK_EQ(nub.ioctls,1);
 CHECK_EQ(nub.cmd,command); CHECK_EQ(nub.lastMinor,314); CHECK_EQ(client->externalMethod(7,&args,nullptr,nullptr,nullptr),kIOReturnUnsupported);
 client->stop(&accel); result=999; args.scalarOutputCount=1;
 CHECK_EQ(client->externalMethod(0,&args,nullptr,nullptr,nullptr),0); CHECK_EQ(result,static_cast<uint64_t>(ENXIO));
 CHECK_EQ(nub.ioctls,1); CHECK_EQ(nub.refs,3); CHECK_EQ(client->clientClose(),0); CHECK_EQ(nub.closes,1);
 CHECK_EQ(client->clientClose(),0); CHECK_EQ(nub.closes,1); client->release(); CHECK_EQ(nub.refs,1);
 // #1050: the open's GPU time behind the client's two registry properties
 handler=nullptr; nub.closes=0; stubNow=5000000000ull;
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler),0); CHECK(handler);
 OSObject *spent=handler->getProperty("accumulatedGPUTime"), *last=handler->getProperty("lastSubmittedTime");
 CHECK(spent && last); OSSerialize out;
 CHECK(spent->serialize(&out)); CHECK_EQ(out.value,0u); CHECK_EQ(nub.busyReads,1);
 CHECK(last->serialize(&out)); CHECK_EQ(out.value,0u); CHECK_EQ(nub.busyReads,1);   // one reading serves a poll's two keys
 stubNow+=BSXE_BUSY_MIN_WINDOW_NS-1; nub.busyNs=7; CHECK(spent->serialize(&out)); CHECK_EQ(out.value,0u); CHECK_EQ(nub.busyReads,1);
 stubNow+=1000000000; nub.busyNs=250000000; const uint64_t ran=stubNow;
 CHECK(last->serialize(&out)); CHECK_EQ(out.value,ran); CHECK_EQ(nub.busyReads,2);
 CHECK(spent->serialize(&out)); CHECK_EQ(out.value,250000000u);
 stubNow+=1000000000;   // idle since: the time stays and so does the stamp
 CHECK(last->serialize(&out)); CHECK_EQ(out.value,ran); CHECK_EQ(nub.busyReads,3);
 stubNow+=1000000000; nub.busyErr=ENXIO;   // no reading (window closed): the last one stands
 CHECK(spent->serialize(&out)); CHECK_EQ(out.value,250000000u); CHECK_EQ(nub.busyReads,4);
 stubNow+=1000000000; nub.busyErr=0; nub.busyNs=100;   // the time never falls
 CHECK(spent->serialize(&out)); CHECK_EQ(out.value,250000000u); CHECK(last->serialize(&out)); CHECK_EQ(out.value,ran);
 // A reader holds a property past the client's life: after clientClose nothing asks the nub (its handler checks),
 // and the property keeps the nub until the reader lets go.
 spent->retain(); stubNow+=1000000000; nub.busyNs=900000000; const int reads=nub.busyReads;
 CHECK_EQ(handler->clientClose(),0); CHECK_EQ(nub.closes,1); handler->release(); handler=nullptr;
 CHECK(spent->serialize(&out)); CHECK_EQ(out.value,250000000u); CHECK_EQ(nub.busyReads,reads);
 CHECK_EQ(nub.refs,2); spent->release(); CHECK_EQ(nub.refs,1);
 accel.provider=nullptr; handler=nullptr;
 CHECK_EQ(accel.newUserClient(nullptr,nullptr,bsxe::kDrmClientType,&handler),kIOReturnOffline); CHECK(!handler);
 return finishSuite("accel-drm-adapter");
}
