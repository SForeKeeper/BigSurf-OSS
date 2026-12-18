// SPDX-License-Identifier: MIT
// #36 R2-B: early RAM redirect. BigSurfDisplayEarly runs once before IONDRVSupport: it qualifies the inherited
// console, allocates and binds a RAM framebuffer, flips the inherited plane to it, publishes the range to GFX0,
// redirects the PE console, and yields GFX0 to BigSurfXe. After start(), only BigSurfXe's claim/reclaim calls may
// touch display registers; the claim lock serializes those calls with the retained initial scanout.
#include "EarlyRedirect.hpp"
#ifdef BIGSURF_DISPLAY_EARLY
#include "InitialRamScanout.hpp"
#include "PanelFacts.hpp"
#include "TakeoverFallback.hpp"
#include "../GPU/GpuController.hpp"
#include "../GPU/GpuDma.hpp"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

using namespace BigSurfDisplay;
namespace {
constexpr uint32_t retirementTimeoutUs=100000; // floor; activate derives the budget
constexpr char claimFunction[]="BigSurfDisplayClaim";       // #47 I8, BigSurfXe stage 2 (bsxe_display_xnu.cpp)
constexpr char reclaimFunction[]="BigSurfDisplayReclaim";   // #47 I8, BigSurfXe display step dead
IOReturn switchReturn(Status s) {
    switch(s) {
    case Status::Ok:return kIOReturnSuccess;
    case Status::Busy:case Status::Timeout:return kIOReturnBusy;
    case Status::NotReady:return kIOReturnNotReady;
    case Status::Invalid:case Status::Unsupported:return kIOReturnUnsupported;
    default:return kIOReturnIOError;
    }
}
int bootArg(const char *name) {
    int value=0;
    return PE_parse_boot_argn(name,&value,sizeof(value))?value:0;
}
}
class BigSurfDisplayEarly;
// #102 C-4: constructed and run only in start(); nothing runs them later (no
// timer, thread, notifier or user client). tools/test-display.py
// source.early_ports_only_in_start checks this.
struct EarlyPorts final : RedirectPorts {
    explicit EarlyPorts(BigSurfDisplayEarly &owner):s(owner) {}
    BigSurfDisplayEarly &s;
    Status prepare() override;
    Status flip() override;
    bool flipAttempted() const override;
    Status flipBack() override;
    Status addDeviceRange() override;
    Status removeDeviceRange() override;
    Status redirectConsole() override;
    Status restoreConsole() override;
    Status verify() override;
    Status release() override;
};
class BigSurfDisplayEarly final : public IOService {
    OSDeclareDefaultStructors(BigSurfDisplayEarly);
    using super=IOService;
    friend struct EarlyPorts;
    BigSurfGpu::Controller controller_;
    DisplayCoreOwner displayCore_{controller_};
    TakeoverGate takeover_{displayCore_.registers()}; // BigSurfXe claim/reclaim, serialized on takeoverLock_
    RamHandoff handoff_{controller_,RamLayout{true,earlyTailBytes}};
    InitialRamScanout *initial_=nullptr;
    IODeviceMemory *inherited_=nullptr;
    IOMemoryMap *inheritedMap_=nullptr; // identity only; never read or written
    IODeviceMemory *range_=nullptr;
    OSArray *firmwareRanges_=nullptr,*ourRanges_=nullptr; // both kept for stale readers
    PE_Video original_{};
    Scanout scanout_{};
    BigSurfGpu::Span window_{};
    uint64_t stolen_=0;
    uint32_t inheritedSurface_=0; // the GOP plane's PLANE_SURF (GGTT)
    bool opened_=false,coreOpened_=false,rangeAdded_=false;
    RedirectOutcome outcome_{};
    IOLock *takeoverLock_=nullptr;
    EarlyArgs readArgs();
    void step(const char *name);
    void publish();
    void publishContract();
    void publishPanel();
    IOReturn takeover(bool reclaim,void *verdict);
    void publishTakeover(ReclaimVerdict);
public:
    IOService *probe(IOService *,SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
};
OSDefineMetaClassAndStructors(BigSurfDisplayEarly,IOService);

IOService *BigSurfDisplayEarly::probe(IOService *provider,SInt32 *score) {
    if(bootArg("bigsurf-ram")!=3)return nullptr;
    if(!BigSurfGpu::Controller::matches(provider))return nullptr;
    return super::probe(provider,score);
}
EarlyArgs BigSurfDisplayEarly::readArgs() {
    EarlyArgs a{};
    int verbose=0;
    a.ram=bootArg("bigsurf-ram");
    a.verbose=PE_parse_boot_argn("-v",&verbose,sizeof(verbose));
    a.display=bootArg("bigsurf-display");
    a.xe=bootArg("bigsurfxe");
    a.xeContract=bootArg("bigsurf-ram-xe");
    a.gpuTest=bootArg("bigsurf-gpu-test");
    a.probe=bootArg("bigsurf-display-probe");
    a.windowGiven=PE_parse_boot_argn("bigsurf-ggtt-start",&a.windowBase,sizeof(a.windowBase)) &&
                  PE_parse_boot_argn("bigsurf-ggtt-bytes",&a.windowBytes,sizeof(a.windowBytes));
    auto name=OSSymbol::withCString("BigSurfXe");
    a.xeLoaded=!name || OSMetaClass::getMetaClassWithName(name)!=nullptr;
    if(name)name->release();
    return a;
}
void BigSurfDisplayEarly::step(const char *name) {
    setProperty("BigSurfRamScanoutStep",name);
    IOLog("BigSurfDisplay early step %s\n",name);
}
bool BigSurfDisplayEarly::start(IOService *provider) {
    if(!super::start(provider))return false;
    setProperty("BigSurfRamScanout","armed");
    const auto args=readArgs();
    if(auto refusal=earlyRedirectRefusal(args)) {
        setProperty("BigSurfRamScanout",refusal);
        IOLog("BigSurfDisplay early %s\n",refusal);
        return true; // stays attached, inert, so the refusal is visible
    }
    window_={args.windowBase,args.windowBytes};
    takeoverLock_=IOLockAlloc();
    // #46: the RAM block follows the GOP mode (2880x1920 needs 0x1519000 bytes,
    // more than the 1024x768 window of 0x1000000). Console facts only, no MMIO.
    {
        PE_Video video{};
        auto platform=getPlatform();
        if(platform && platform->getConsoleInfo(&video)==kIOReturnSuccess) {
            const ConsoleVideo console{video.v_baseAddr,video.v_rowBytes,video.v_width,video.v_height,video.v_depth,
                                       video.v_display,video.v_offset,video.v_length,video.v_rotate};
            const auto need=earlyScanoutBytes(console);
            setProperty("BigSurfRamScanoutNeedBytes",need,64);
            if(auto refusal=earlyWindowRefusal(console,window_.bytes)) {
                setProperty("BigSurfRamScanout",refusal);
                IOLog("BigSurfDisplay early %s need=0x%llx window=0x%llx\n",refusal,need,window_.bytes);
                return true;
            }
        }
    }
    EarlyPorts ports(*this);
    outcome_=runEarlyRedirect(ports);
    publish();
    if(outcome_.state==RedirectState::Redirected)publishPanel();
    if(args.xeContract==1 && outcome_.state==RedirectState::Redirected)publishContract();
    return true;
}
void BigSurfDisplayEarly::publish() {
    const auto state=redirectStateName(outcome_.state);
    // The remote tool's verdict: "redirected" with result 0.
    setProperty("BigSurfRamScanout",state);
    setProperty("BigSurfRamScanoutResult",uint64_t(outcome_.status),32);
    setProperty("BigSurfRamScanoutFailedStep",redirectStepName(outcome_.failed));
    setProperty("BigSurfRamScanoutRollback",uint64_t(outcome_.rollback),32);
    if(outcome_.state==RedirectState::Redirected) {
        step("done");
        setProperty("BigSurfDisplayCapability","inherited-mode-system-ram-iondrv");
    }
    // Wording: test-display-remote.py LOG-NO-REFUSAL flags "failed|refused|retained" lines.
    IOLog("BigSurfDisplay early redirect state=%s at=%s result=%u undo=%u ram=0x%llx\n",state,
          redirectStepName(outcome_.failed),unsigned(outcome_.status),unsigned(outcome_.rollback),
          handoff_.physicalBase());
}
// #102 C-3/C-4, bigsurf-ram-xe=1 after a redirect only. The RAM, the memory
// service, the display leases and the console stay; only the PCI open goes.
// Software state only: no MMIO, no FORCEWAKE (powerIdle is the service's own
// record). BigSurfXe stage 2 reads these from this nub.
void BigSurfDisplayEarly::publishContract() {
    const auto open=controller_.yieldProvider();
    const auto memory=controller_.memorySnapshot();
    setProperty("BigSurfRamScanoutProviderOpen",open==BigSurfGpu::Result::Ok?"yielded":"held");
    setProperty("BigSurfRamScanoutPatIndex",uint64_t(memory.pat),32);
    setProperty("BigSurfRamScanoutInheritedSurface",uint64_t(inheritedSurface_),64);
    setProperty("BigSurfRamScanoutWindowBase",window_.base,64);
    setProperty("BigSurfRamScanoutWindowBytes",window_.bytes,64);
    setProperty("BigSurfRamScanoutPowerIdle",memory.powerIdle);
    setProperty("BigSurfRamScanoutContract",uint64_t(1),32);
    IOLog("BigSurfDisplay early xe contract open=%s yield=%u pat-index=%u idle=%u\n",
          open==BigSurfGpu::Result::Ok?"yielded":"held",unsigned(open),unsigned(memory.pat),unsigned(memory.powerIdle));
}
// D4b, after a redirect, before the contract yields the PCI open: the panel
// timing the policy holds, the OpRegion EDID (captureGpuFirmware) and, for the
// cursor plane (Stage 4), the inherited cursor and DBUF registers, read once.
void BigSurfDisplayEarly::publishPanel() {
    if(!initial_)return;
    const auto pipe=initial_->pipe();
    const auto &timing=initial_->resources().timings[pipe];
    const auto panel=panelTimingOf(timing.mode,timing.longestFrameLines());
    if(panelTimingValid(panel))if(auto list=OSArray::withCapacity(PanelTimingFields)) {
        for(unsigned i=0;i<PanelTimingFields;++i)if(auto n=OSNumber::withNumber(panel.field[i],64)) {
            list->setObject(n);n->release();
        }
        setProperty("BigSurfPanelTiming",list);list->release();
    }
    // intel_cursor_regs.h, skl_universal_plane_regs.h, skl_watermark_regs.h (DBUF_CTL_S0-S3).
    const uint32_t step=uint32_t(pipe)*0x1000;
    uint32_t cursor[15]{};auto &registers=displayCore_.registers();
    const uint32_t offsets[15]={0x70080+step,0x7017c+step,0x70140+step,0x70144+step,0x70148+step,0x7014c+step,
        0x70150+step,0x70154+step,0x70158+step,0x7015c+step,0x7027c+step,0x45008,0x44fe8,0x44300,0x44304};
    bool read=true;
    for(unsigned i=0;i<15 && read;++i)read=registers.read32(offsets[i],cursor[i])==Status::Ok;
    char text[320];
    if(read)snprintf(text,sizeof(text),"cur_ctl=0x%x cur_buf_cfg=0x%x cur_wm=0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x,0x%x"
                     " plane_buf_cfg_1=0x%x dbuf_ctl=0x%x,0x%x,0x%x,0x%x",cursor[0],cursor[1],cursor[2],cursor[3],
                     cursor[4],cursor[5],cursor[6],cursor[7],cursor[8],cursor[9],cursor[10],cursor[11],cursor[12],
                     cursor[13],cursor[14]);
    else snprintf(text,sizeof(text),"unread");
    setProperty("BigSurfInheritedCursor",text);
    IOLog("BigSurfDisplay early panel refresh=0x%x edid=%u %s\n",panelRefresh1616(panel),
          unsigned(getProperty("BigSurfPanelEdid")!=nullptr),text);
}
IOReturn BigSurfDisplayEarly::callPlatformFunction(const OSSymbol *name,bool wait,void *p1,void *p2,void *p3,void *p4) {
    if(name && name->isEqualTo(claimFunction))return takeover(false,nullptr);
    if(name && name->isEqualTo(reclaimFunction))return takeover(true,p1);
    return super::callPlatformFunction(name,wait,p1,p2,p3,p4);
}
// #47 I8: p1 of the reclaim = uint32_t * (optional) receiving the ReclaimVerdict.
// The one post-start display operation, serialized against reclaim on the retained scanout.
IOReturn BigSurfDisplayEarly::takeover(bool reclaim,void *verdict) {
    if(!takeoverLock_ || outcome_.state!=RedirectState::Redirected || !initial_)return kIOReturnNotReady;
    ReclaimVerdict result=ReclaimVerdict::None;
    IOLockLock(takeoverLock_);
    const auto status=reclaim?takeover_.reclaim(result):
                              takeover_.claim(uint8_t(initial_->pipe()),initial_->planeSnapshot().surface);
    IOLockUnlock(takeoverLock_);
    if(verdict)*static_cast<uint32_t *>(verdict)=uint32_t(result);
    if(status==Status::Ok || reclaim)publishTakeover(result);
    return switchReturn(status);
}
void BigSurfDisplayEarly::publishTakeover(ReclaimVerdict verdict) {
    const auto state=takeoverStateName(takeover_.state());
    setProperty("BigSurfTakeover",state);
    setProperty("BigSurfTakeoverReclaim",reclaimVerdictName(verdict));
    IOLog("BigSurfDisplay early takeover state=%s reclaim=%s\n",state,reclaimVerdictName(verdict));
}
void BigSurfDisplayEarly::free() {
    if(takeoverLock_){IOLockFree(takeoverLock_);takeoverLock_=nullptr;}
    super::free();
}
void BigSurfDisplayEarly::stop(IOService *provider) {
    // No hot unload: a redirected or retained console still uses this RAM.
    if(outcome_.state==RedirectState::Redirected || outcome_.state==RedirectState::Retained)
        IOLog("BigSurfDisplay early stop with %s RAM scanout; leases retained until reboot\n",
              redirectStateName(outcome_.state));
    super::stop(provider);
}

Status EarlyPorts::prepare() {
    auto &o=s;
    o.step("pci-open");
    if(!o.controller_.open(o.getProvider(),&o)) {o.setProperty("BigSurfRamScanoutStepResult","refused-pci-open");return Status::Busy;}
    o.opened_=true;
    o.step("console");
    auto platform=o.getPlatform();
    if(!platform || platform->getConsoleInfo(&o.original_)!=kIOReturnSuccess)return Status::NotReady;
    const auto &v=o.original_;
    ConsoleVideo snapshot{v.v_baseAddr,v.v_rowBytes,v.v_width,v.v_height,v.v_depth,v.v_display,v.v_offset,
                          v.v_length,v.v_rotate};
    auto status=normalizeConsoleVideo(snapshot,o.scanout_);
    if(status==Status::Ok)status=validateScanoutGeometry(o.scanout_);
    if(status!=Status::Ok)return status;
    o.inherited_=o.controller_.inheritedFramebuffer(o.scanout_.base,o.scanout_.length,&o.stolen_);
    if(!o.inherited_)return Status::Ownership;
    // RamHandoff identifies the inherited console by this map; it is never accessed.
    o.inheritedMap_=o.inherited_->map(kIOMapAnywhere|kIOMapInhibitCache);
    if(!o.inheritedMap_)return Status::IO;
    o.setProperty("BigSurfRamScanoutStolenOffset",o.stolen_,64);
    o.step("dma");
    const auto dma=BigSurfGpu::qualifyDma(o.controller_.device());
    o.setProperty("BigSurfRamScanoutDma",BigSurfGpu::dmaChoiceName(dma.choice));
    o.setProperty("BigSurfRamScanoutDmaReason",BigSurfGpu::dmaReasonName(dma.reason));
    if(dma.choice==BigSurfGpu::DmaChoice::Refuse)return Status::Unsupported;
    const auto mode=dma.choice==BigSurfGpu::DmaChoice::DeviceMapped?
        BigSurfGpu::DmaMode::DeviceMapped:BigSurfGpu::DmaMode::QualifiedIdentity;
    o.step("plane");
    status=o.displayCore_.open();
    if(status!=Status::Ok)return status;
    o.coreOpened_=true;
    InheritedProbe probe{};
    status=probeInheritedScanout(o.displayCore_,o.scanout_,probe);
    o.setProperty("BigSurfRamScanoutPlane",uint64_t(status),32);
    if(status!=Status::Ok) {
        // #46: what the probe saw (values it already read, no extra MMIO): the
        // check that ended it and each active pipe's plane with its first failed check.
        char text[512];int used=snprintf(text,sizeof(text),"refusal=%s pipes=0x%x",
                                         probe.refusal?probe.refusal:"unnamed",probe.activePipes);
        for(unsigned pipe=0;pipe<2 && used>0 && size_t(used)<sizeof(text);++pipe)if(probe.read[pipe]) {
            const auto &c=probe.candidates[pipe];
            used+=snprintf(text+used,sizeof(text)-size_t(used),
                           "; %c: check=%s surf=0x%x live=0x%x ctl=0x%x size=0x%x stride=0x%x pipesrc=0x%x"
                           " ps=0x%x win-pos=0x%x win-size=0x%x htotal=0x%x vtotal=0x%x",
                           'A'+int(pipe),probe.mismatch[pipe]?probe.mismatch[pipe]:"none",c.surface,c.live,
                           c.control,c.size,c.stride,c.pipeSource,c.scaler,c.scalerPosition,c.scalerSize,
                           c.htotal,c.vtotal);
        }
        o.setProperty("BigSurfRamScanoutPlaneMatch",text);
        return status;
    }
    o.inheritedSurface_=probe.surface;
    {
        // Inherited, preserved, not owned (#36): CMTG secondary, VRR TG, pipe scaler.
        const auto &route=probe.routes[probe.pipe];const auto &plane=probe.plane;char text[288];
        // #46: plane-size/stride/pipesrc are the 2880x1920 verdict rows' inputs
        // (test-display-remote.py EARLY-PLANE-SIZE, EARLY-PIPESRC).
        snprintf(text,sizeof(text),"ddi2=0x%x vrr=0x%x ps=0x%x win-pos=0x%x win-size=0x%x pipesrc=0x%x htotal=0x%x vtotal=0x%x"
                 " plane-size=0x%x stride=0x%x",
                 route.ddiControl2,route.vrrControl,plane.scaler,plane.scalerPosition,plane.scalerSize,
                 plane.pipeSource,plane.htotal,plane.vtotal,plane.size,plane.stride);
        o.setProperty("BigSurfRamScanoutInherited",text);
    }
    o.step("memory");
    auto memory=o.controller_.prepareMemory(o.window_,mode);
    o.setProperty("BigSurfRamScanoutPatWrites",uint64_t(o.controller_.memorySnapshot().patWrites),32);
    o.setProperty("BigSurfRamScanoutMemory",uint64_t(memory),32);
    if(memory!=BigSurfGpu::Result::Ok)return Status::IO;
    o.step("inherited-pte");
    const auto span=(o.scanout_.rowBytes*o.scanout_.height+4095)&~uint64_t(4095);
    memory=o.controller_.verifyInheritedMapping({probe.surface,span},o.stolen_);
    o.setProperty("BigSurfRamScanoutInheritedPte",uint64_t(memory),32);
    if(memory!=BigSurfGpu::Result::Ok)return Status::Ownership;
    o.step("allocate");
    o.initial_=new InitialRamScanout(o.displayCore_,o.handoff_,probe,o.scanout_,probe.surface,
                                     mode==BigSurfGpu::DmaMode::DeviceMapped);
    if(!o.initial_)return Status::IO;
    status=o.initial_->prepare(o.inheritedMap_);
    const auto counts=o.controller_.memorySnapshot();
    o.setProperty("BigSurfRamScanoutWrites",counts.writes,64);
    o.setProperty("BigSurfRamScanoutBarriers",counts.barriers,64);
    if(status!=Status::Ok)return status;
    if(!o.handoff_.physicalBase())return Status::Ownership;
    o.setProperty("BigSurfRamScanoutPhysical",o.handoff_.physicalBase(),64);
    o.setProperty("BigSurfRamScanoutBytes",o.handoff_.allocationBytes(),64);
    o.setProperty("BigSurfRamScanoutGpu",o.handoff_.gpuAddress(),64);
    IOLog("BigSurfDisplay early prepared pipe=%u old=0x%x ram=0x%llx phys=0x%llx bytes=0x%llx\n",unsigned(probe.pipe),
          probe.surface,o.handoff_.gpuAddress(),o.handoff_.physicalBase(),o.handoff_.allocationBytes());
    return Status::Ok;
}
Status EarlyPorts::flip() {
    auto &o=s;
    o.step("flip");
    PlaneRetirement retired{};
    const auto status=o.initial_->activate(retirementTimeoutUs,retired);
    o.setProperty("BigSurfRamScanoutRetirementBudget",uint64_t(o.initial_->budgetUs()),32);
    const auto &u=o.initial_->underrun();
    o.setProperty("BigSurfRamScanoutUnderrun",uint64_t(u.flags),32);
    o.setProperty("BigSurfRamScanoutUnderrunMasked",u.masked());
    uint32_t words[6]={u.before[0],u.before[1],u.before[2],u.after[0],u.after[1],u.after[2]};
    o.setProperty("BigSurfRamScanoutPipeInterrupts",words,sizeof(words));
    o.setProperty("BigSurfRamScanoutFlip",uint64_t(status),32);
    // #44: the readiness check behind the flip's last lease Busy ("none" when
    // there was none), how many Busy results it polled through, and whether it
    // retired on a verified latch with the closing re-check still Busy.
    const auto check=o.initial_->flipBusyCheck();
    o.setProperty("BigSurfRamScanoutFlipCheck",check?check:"none");
    o.setProperty("BigSurfRamScanoutFlipBusyCount",uint64_t(o.initial_->flipBusyCount()),32);
    o.setProperty("BigSurfRamScanoutFlipLatchedBusy",o.initial_->flipLatchedLeaseBusy());
    // #36: every policy refusal with its values, and the inherited watermarks.
    constexpr size_t textBytes=1536;
    if(auto text=static_cast<char *>(IOMalloc(textBytes))) {
        const auto &checks=o.initial_->policyChecks();
        formatPolicyChecks(checks,PolicyCheckKind::Failed,text,textBytes);
        o.setProperty("BigSurfRamScanoutPolicyFailures",text);
        o.setProperty("BigSurfRamScanoutPolicyFailureCount",uint64_t(checks.failed),32);
        formatPolicyChecks(checks,PolicyCheckKind::Inherited,text,textBytes);
        o.setProperty("BigSurfRamScanoutWatermarks",text);
        IOFree(text,textBytes);
    }
    IOLog("BigSurfDisplay early flip result=%u old=0x%x ram=0x%x latch=%u retired=%u underrun=0x%x busy=%u check=%s\n",
          unsigned(status),retired.previousSurface,retired.currentSurface,retired.observedFrame,retired.retiredFrame,u.flags,
          unsigned(o.initial_->flipBusyCount()),check?check:"none");
    return status;
}
bool EarlyPorts::flipAttempted() const { return s.handoff_.hardwareMayUseRam(); }
Status EarlyPorts::flipBack() {
    auto &o=s;
    o.step("flip-back");
    PlaneRetirement retired{};
    if(!o.initial_)return Status::NotReady;
    // #44: after a failed flip the session is Faulted with the write possibly
    // landed; revertFlip puts the inherited surface back (no console moved).
    const bool failedFlip=o.initial_->state()!=InitialRamState::Active;
    const auto status=failedFlip?o.initial_->revertFlip(retirementTimeoutUs,retired):
        o.initial_->returnToInherited(retirementTimeoutUs,retired);
    o.setProperty("BigSurfRamScanoutFlipBack",uint64_t(status),32);
    if(failedFlip) {
        const auto check=o.initial_->flipBusyCheck();
        o.setProperty("BigSurfRamScanoutFlipBackCheck",check?check:"none");
        o.setProperty("BigSurfRamScanoutFlipBackBusyCount",uint64_t(o.initial_->flipBusyCount()),32);
    }
    IOLog("BigSurfDisplay early flip-back result=%u old=0x%x surface=0x%x\n",unsigned(status),
          retired.previousSurface,retired.currentSurface);
    return status;
}
Status EarlyPorts::addDeviceRange() {
    auto &o=s;
    o.step("device-memory");
    auto pci=o.controller_.device();
    if(!pci)return Status::NotReady;
    auto bar0=pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    auto bar2=pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    auto firmware=pci->getDeviceMemory();
    if(!firmware || !bar0 || !bar2)return Status::NotReady;
    // Never overlap an existing range: IOBootNDRV takes the first that holds the base.
    const auto phys=o.handoff_.physicalBase(),bytes=o.handoff_.allocationBytes();
    for(unsigned i=0;i<firmware->getCount();++i) {
        auto r=OSDynamicCast(IOMemoryDescriptor,firmware->getObject(i));
        if(!r)return Status::Ownership;
        IOByteCount run=0;
        const auto p=r->getPhysicalSegment(0,&run,kIOMemoryMapperNone);
        if(overlaps({p,r->getLength()},{phys,bytes}))return Status::Ownership;
    }
    o.range_=IODeviceMemory::withRange(phys,bytes); // tag 0: no BAR register lookup returns it
    if(!o.range_)return Status::IO;
    o.ourRanges_=OSArray::withArray(firmware,firmware->getCount()+1);
    if(!o.ourRanges_ || !o.ourRanges_->setObject(o.range_))return Status::IO;
    // Keep the firmware array alive: a concurrent getProperty reader may hold it.
    firmware->retain();o.firmwareRanges_=firmware;
    pci->setDeviceMemory(o.ourRanges_);
    o.rangeAdded_=true;
    const auto count=pci->getDeviceMemoryCount();
    if(!count || pci->getDeviceMemoryWithIndex(count-1)!=o.range_ ||
       pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)!=bar0 ||
       pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2)!=bar2)
        return Status::Ownership;
    o.setProperty("BigSurfRamScanoutDeviceMemoryIndex",uint64_t(count-1),32);
    return Status::Ok;
}
Status EarlyPorts::removeDeviceRange() {
    auto &o=s;
    o.step("device-memory-restore");
    if(!o.rangeAdded_)return Status::Ok;
    auto pci=o.controller_.device();
    if(!pci || !o.firmwareRanges_)return Status::NotReady;
    pci->setDeviceMemory(o.firmwareRanges_); // ourRanges_ stays retained for stale readers
    if(pci->getDeviceMemory()!=o.firmwareRanges_)return Status::IO;
    o.rangeAdded_=false;
    return Status::Ok;
}
Status EarlyPorts::redirectConsole() {
    auto &o=s;
    o.step("console-redirect");
    auto platform=o.getPlatform();
    if(!platform)return Status::NotReady;
    PE_Video video=o.original_;
    // Bit 0: a physical address. initialize_screen maps it (VM_WIMG_IO) and
    // PE_state.video keeps it; IOBootNDRV masks bits 0-1. A bare physical
    // address would be taken as a kernel virtual address once VM is up.
    video.v_baseAddr=static_cast<unsigned long>(o.handoff_.physicalBase()|1);
    video.v_offset=0;video.v_length=0;
    const auto result=platform->setConsoleInfo(&video,kPEBaseAddressChange);
    o.setProperty("BigSurfRamScanoutConsole",uint64_t(result),32);
    return result==kIOReturnSuccess?Status::Ok:Status::IO;
}
Status EarlyPorts::restoreConsole() {
    auto &o=s;
    o.step("console-restore");
    auto platform=o.getPlatform();
    if(!platform)return Status::NotReady;
    PE_Video video=o.original_;
    // Back to the inherited aperture, again as a physical address (bit 0).
    video.v_baseAddr=static_cast<unsigned long>(o.original_.v_baseAddr|1);
    video.v_offset=0;video.v_length=0;
    if(platform->setConsoleInfo(&video,kPEBaseAddressChange)!=kIOReturnSuccess)return Status::IO;
    PE_Video now{};
    if(platform->getConsoleInfo(&now)!=kIOReturnSuccess || (now.v_baseAddr&~3UL)!=(o.original_.v_baseAddr&~3UL))
        return Status::IO;
    return Status::Ok;
}
Status EarlyPorts::verify() {
    auto &o=s;
    o.step("verify");
    auto platform=o.getPlatform();
    auto pci=o.controller_.device();
    PE_Video now{};
    if(!platform || !pci || platform->getConsoleInfo(&now)!=kIOReturnSuccess)return Status::NotReady;
    const auto &v=o.original_;
    if((now.v_baseAddr&~3UL)!=o.handoff_.physicalBase() || now.v_rowBytes!=v.v_rowBytes ||
       now.v_width!=v.v_width || now.v_height!=v.v_height || now.v_depth!=v.v_depth)
        return Status::Ownership;
    // The IOBootNDRV rule over the nub's actual ranges must pick ours.
    NdrvRange ranges[16]{};
    const auto count=pci->getDeviceMemoryCount();
    if(!count || count>16)return Status::Ownership;
    for(unsigned i=0;i<count;++i) {
        auto r=pci->getDeviceMemoryWithIndex(i);
        if(!r)return Status::Ownership;
        IOByteCount run=0;
        ranges[i]={r->getPhysicalSegment(0,&run,kIOMemoryMapperNone),r->getLength()};
    }
    const int index=bootNdrvRange(now.v_baseAddr,now.v_rowBytes,now.v_height,ranges,count);
    o.setProperty("BigSurfRamScanoutNdrvRange",uint64_t(uint32_t(index)),32);
    if(index<0 || pci->getDeviceMemoryWithIndex(unsigned(index))!=o.range_)return Status::Ownership;
    return Status::Ok;
}
Status EarlyPorts::release() {
    // As BigSurfFramebuffer::releaseResources: display leases, then the RAM
    // (through the live memory service), then the controller.
    auto &o=s;
    o.step("release");
    if(o.initial_) {
        const auto status=o.initial_->closeDisplay(retirementTimeoutUs);
        if(status!=Status::Ok)return status;
        delete o.initial_;o.initial_=nullptr;
    }
    if(o.coreOpened_) {
        const auto status=o.displayCore_.close();
        if(status!=Status::Ok)return status;
        o.coreOpened_=false;
    }
    auto status=o.handoff_.close();
    if(status!=Status::Ok)return status;
    if(o.inheritedMap_) {o.inheritedMap_->release();o.inheritedMap_=nullptr;}
    if(o.inherited_) {o.inherited_->release();o.inherited_=nullptr;}
    if(o.opened_) {
        if(o.controller_.close()!=BigSurfGpu::Result::Ok)return Status::Busy;
        o.opened_=false;
    }
    return Status::Ok;
}
#endif
