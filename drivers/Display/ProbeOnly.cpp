// SPDX-License-Identifier: MIT
// #36 K5: probe-only class. Its own IOMatchCategory (BigSurfDisplayProbe) lets
// it attach next to IONDRVFramebuffer, which stays the framebuffer. It is an
// IOService, never an IOFramebuffer, and is inert without bigsurf-display-probe.
//   =1  plane match, inherited-PTE check, PAT and DMA decision, the policy's
//       "would request". No plane, PAT, PTE, PMDemand or power-well write:
//       the wells are observed (status bits), never requested, and an off
//       well refuses (refused-power-well-off). The only writes are protocol
//       writes with no state change, the same protocol Lane D uses:
//       FORCEWAKE set/clear on both GTs, the dummy GT-wake writes, the
//       steering-semaphore/selector cycle around the primary-GT PAT read,
//       and the C10 message-bus command/response/timer writes behind the
//       C10 reads.
//   =2  adds the Stage-2 exercise in the boot's GGTT window: bind, verify,
//       unbind and verify-cleared 3 MiB under FORCEWAKE with Wa_22019338487.
//       PAT is not programmed at either level: the PTEs carry the reported
//       decision's index (the mapping has no consumer).
// #36 R2-A: built only into org.bigsurf.DisplayEarly (drivers/Display/early),
// an IOService-only bundle with Boot KC libraries, which OpenCore can inject;
// org.bigsurf.Display (BigSurfFramebuffer : IOFramebuffer) cannot be (H1).
// No IOGraphicsFamily symbol: framebuffers are recognised by class name.
#include "DisplayProbe.hpp"
#ifdef BIGSURF_DISPLAY_EARLY
#include "../GPU/GpuController.hpp"
#include "../GPU/GpuDma.hpp"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

using namespace BigSurfDisplay;
class BigSurfDisplayProbe final : public IOService {
    OSDeclareDefaultStructors(BigSurfDisplayProbe);
    using super=IOService;
    BigSurfGpu::Controller controller_;
    DisplayCoreOwner core_{controller_};
    BigSurfGpu::Span window_{};
    thread_call_t call_=nullptr;
    IOLock *lock_=nullptr;
    bool finished_=false,stopping_=false,retained_=false;
    int level_=0;
    static void entry(thread_call_param_t,thread_call_param_t);
    void run();
    bool stopping();
    const char *conflict() const;
    const char *waitForIondrv(IOService *provider);
    void finish(const char *state,unsigned result);
    void publishTrace();
    void join();
public:
    IOService *probe(IOService *,SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
};
OSDefineMetaClassAndStructors(BigSurfDisplayProbe,IOService);

namespace {
constexpr uint64_t exerciseBytes=3ULL*1024*1024;
// From the Boot KC the probe starts before the root volume is mounted; IONDRV
// arrives only with the System KC, so allow for the whole early boot.
constexpr unsigned iondrvWaitMs=180000,iondrvPollMs=250;
int bootArg(const char *name) {
    int value=0;
    return PE_parse_boot_argn(name,&value,sizeof(value))?value:0;
}
void requestText(char *out,size_t size,const PmDemandParams &p) {
    snprintf(out,size,"qclk-bw=%u voltage=%u pipes=%u dbufs=%u phys=%u plls=%u cdclk=%u ddi=%u scalers=%u",
             p.qclkBandwidth,p.voltageIndex,p.pipes,p.dbufs,p.phys,p.plls,p.cdclkMHz,p.ddiMHz,p.scalers);
}
}
IOService *BigSurfDisplayProbe::probe(IOService *provider,SInt32 *score) {
    const int level=bootArg("bigsurf-display-probe");
    if(level!=1 && level!=2)return nullptr;
    if(!BigSurfGpu::Controller::matches(provider))return nullptr;
    return super::probe(provider,score);
}
const char *BigSurfDisplayProbe::conflict() const {
    // The probe must never share the GPU with a takeover or another owner.
    if(bootArg("bigsurf-display")==1)return "refused-display-armed";
    if(bootArg("bigsurfxe"))return "refused-bigsurfxe-armed";
    if(bootArg("bigsurf-ram") || bootArg("bigsurf-gpu-test"))return "refused-conflicting-mode";
    // Loaded = its class is registered with libkern, whether or not an
    // instance has started or registered.
    auto name=OSSymbol::withCString("BigSurfXe");
    if(!name)return "refused-bigsurfxe-unknown";
    const bool loaded=OSMetaClass::getMetaClassWithName(name)!=nullptr;
    name->release();
    return loaded?"refused-bigsurfxe-loaded":nullptr;
}
bool BigSurfDisplayProbe::start(IOService *provider) {
    level_=bootArg("bigsurf-display-probe");
    if((level_!=1 && level_!=2) || !super::start(provider))return false;
    setProperty("BigSurfProbeLevel",uint64_t(level_),32);
    setProperty("BigSurfProbe","armed");
    // IONDRV may still be starting on this provider. Never block matching:
    // the probe waits for it on a one-shot kernel thread call.
    lock_=IOLockAlloc();
    if(lock_)call_=thread_call_allocate_with_options(entry,this,THREAD_CALL_PRIORITY_KERNEL,THREAD_CALL_OPTIONS_ONCE);
    if(!call_) {
        if(lock_) {IOLockFree(lock_);lock_=nullptr;}
        setProperty("BigSurfProbe","refused-resources");
        return true;
    }
    retain(); // released by join() once the callback can no longer run
    thread_call_enter(call_);
    return true;
}
void BigSurfDisplayProbe::join() {
    if(!call_)return;
    IOLockLock(lock_);
    stopping_=true;
    if(!thread_call_cancel(call_))
        while(!finished_)IOLockSleep(lock_,&finished_,THREAD_UNINT);
    IOLockUnlock(lock_);
    thread_call_free(call_);call_=nullptr;
    IOLockFree(lock_);lock_=nullptr;
    release();
}
void BigSurfDisplayProbe::stop(IOService *provider) {
    join();
    super::stop(provider);
}
bool BigSurfDisplayProbe::stopping() {
    IOLockLock(lock_);const bool value=stopping_;IOLockUnlock(lock_);
    return value;
}
void BigSurfDisplayProbe::entry(thread_call_param_t context,thread_call_param_t) {
    auto self=static_cast<BigSurfDisplayProbe *>(context);
    self->run();
    IOLockLock(self->lock_);
    self->finished_=true;
    IOLockWakeup(self->lock_,&self->finished_,false);
    // Tail jump, as MemoryExercise: no return into module code after the
    // joiner can observe completion.
    IOLockUnlock(self->lock_);
}
const char *BigSurfDisplayProbe::waitForIondrv(IOService *provider) {
    // Exactly one IOFramebuffer below the GPU, and it is IONDRV's.
    for(unsigned waited=0;;waited+=iondrvPollMs) {
        auto iterator=IORegistryIterator::iterateOver(provider,gIOServicePlane,kIORegistryIterateRecursively);
        if(!iterator)return "refused-registry";
        unsigned framebuffers=0,iondrv=0;bool ours=false;
        while(auto entry=iterator->getNextObject()) {
            if(entry->metaCast("BigSurfIntelFramebuffer") || entry->metaCast("BigSurfFramebuffer"))ours=true;
            if(!entry->metaCast("IOFramebuffer"))continue;
            ++framebuffers;
            if(entry->metaCast("IONDRVFramebuffer"))++iondrv;
        }
        iterator->release();
        if(ours)return "refused-framebuffer-owner";
        if(framebuffers==1 && iondrv==1)return nullptr;
        if(framebuffers>iondrv)return "refused-framebuffer-owner";
        if(waited>=iondrvWaitMs)return "refused-no-iondrv";
        if(stopping())return "refused-stopping";
        IOSleep(iondrvPollMs);
    }
}
// #36 H1: the display accesses behind a refusal, from DisplayIo's passive
// ring (no extra MMIO): "offset=value" oldest first, "w" marks a write.
void BigSurfDisplayProbe::publishTrace() {
    constexpr unsigned perEntry=20,bytes=DisplayIo::traceSize*perEntry+1;
    auto entries=static_cast<DisplayIo::TraceEntry *>(IOMalloc(sizeof(DisplayIo::TraceEntry)*DisplayIo::traceSize));
    auto text=static_cast<char *>(IOMalloc(bytes));
    if(entries && text) {
        const auto count=core_.io().trace(entries,DisplayIo::traceSize);
        size_t used=0;text[0]=0;
        for(unsigned i=0;i<count && used+perEntry<bytes;++i) {
            const auto &e=entries[i];
            const int n=snprintf(text+used,bytes-used,"%s%s%x=%x",i?" ":"",
                (e.offset&DisplayIo::traceWrite)?"w":"",e.offset&~DisplayIo::traceWrite,e.value);
            if(n<0)break;
            used+=size_t(n)<bytes-used?size_t(n):bytes-used-1;
        }
        setProperty("BigSurfProbeTrace",text);
        setProperty("BigSurfProbeTraceCount",uint64_t(count),32);
    }
    if(text)IOFree(text,bytes);
    if(entries)IOFree(entries,sizeof(DisplayIo::TraceEntry)*DisplayIo::traceSize);
}
void BigSurfDisplayProbe::finish(const char *state,unsigned result) {
    setProperty("BigSurfProbe",state);
    setProperty("BigSurfProbeResult",uint64_t(result),32);
    IOLog("BigSurfDisplay probe level=%d end state=%s result=%u\n",level_,state,result);
}
void BigSurfDisplayProbe::run() {
    IOLog("BigSurfDisplay probe level=%d begin\n",level_);
    auto refusal=conflict();
    if(refusal)return finish(refusal,0);
    auto provider=getProvider();
    if(!provider)return finish("refused-provider",0);
    refusal=waitForIondrv(provider);
    if(refusal)return finish(refusal,0);
    if(!PE_parse_boot_argn("bigsurf-ggtt-start",&window_.base,sizeof(window_.base)) ||
       !PE_parse_boot_argn("bigsurf-ggtt-bytes",&window_.bytes,sizeof(window_.bytes)) ||
       !BigSurfGpu::validPages(window_) || window_.bytes>256ULL*1024*1024 || window_.bytes<exerciseBytes ||
       !BigSurfGpu::contains({BigSurfGpu::lnlGgttStart,BigSurfGpu::lnlGgttEnd-BigSurfGpu::lnlGgttStart},window_))
        return finish("refused-window",0);
    // Re-check just before taking the device: nothing else may own the GPU.
    refusal=conflict();
    if(refusal)return finish(refusal,0);
    if(!controller_.open(provider,this))return finish("refused-pci-open",0);
    // The checked GOP console, as BigSurfFramebuffer::captureScanout.
    PE_Video video{};Scanout scanout{};uint64_t stolen=0;
    auto platform=getPlatform();
    ConsoleVideo snapshot{};
    if(platform && platform->getConsoleInfo(&video)==kIOReturnSuccess)
        snapshot={video.v_baseAddr,video.v_rowBytes,video.v_width,video.v_height,
                  video.v_depth,video.v_display,video.v_offset,video.v_length,video.v_rotate};
    if(!platform || normalizeConsoleVideo(snapshot,scanout)!=Status::Ok ||
       validateScanoutGeometry(scanout)!=Status::Ok) {
        if(controller_.close()!=BigSurfGpu::Result::Ok)retained_=true;
        return finish("refused-console",0);
    }
    if(auto aperture=controller_.inheritedFramebuffer(scanout.base,scanout.length,&stolen))aperture->release();
    else {
        if(controller_.close()!=BigSurfGpu::Result::Ok)retained_=true;
        return finish("refused-console",0);
    }
    setProperty("BigSurfProbeStolenOffset",stolen,64);
    // DMA decision before any GPU MMIO (read-only DMAR/GSTS inspection).
    const auto dma=BigSurfGpu::qualifyDma(controller_.device());
    setProperty("BigSurfProbeDma",BigSurfGpu::dmaChoiceName(dma.choice));
    setProperty("BigSurfProbeDmaReason",BigSurfGpu::dmaReasonName(dma.reason));
    if(dma.choice==BigSurfGpu::DmaChoice::Refuse) {
        if(controller_.close()!=BigSurfGpu::Result::Ok)retained_=true;
        return finish("refused-dma",unsigned(dma.reason));
    }
    const bool mapped=dma.choice==BigSurfGpu::DmaChoice::DeviceMapped;
    // Plane match and the policy's "would request" (no PMDemand post).
    DisplayProbeFindings found{};
    auto status=runDisplayProbe(core_,scanout,mapped,found);
    if(status!=Status::Ok)publishTrace();
    setProperty("BigSurfProbePower",found.power==Status::Ok?"observed":statusName(found.power));
    if(found.power!=Status::Ok && !found.retained) {
        if(controller_.close()!=BigSurfGpu::Result::Ok)retained_=true;
        // NotReady: a required well (or its fuse) is off; never requested here.
        return finish(found.power==Status::NotReady?"refused-power-well-off":"refused-power",unsigned(found.power));
    }
    setProperty("BigSurfProbePlane",found.plane==Status::Ok?"matched":statusName(found.plane));
    setProperty("BigSurfProbePolicy",found.policy==Status::Ok?"previewed":statusName(found.policy));
    if(found.plane==Status::Ok) {
        // #36: every refusal the preview evaluated, with its values, in one
        // pass; and the watermark/DDB values the flip-only path inherits.
        constexpr size_t textBytes=1536;
        if(auto text=static_cast<char *>(IOMalloc(textBytes))) {
            formatPolicyChecks(found.checks,PolicyCheckKind::Failed,text,textBytes);
            setProperty("BigSurfProbeFailures",text);
            setProperty("BigSurfProbeFailureCount",uint64_t(found.checks.failed),32);
            formatPolicyChecks(found.checks,PolicyCheckKind::Inherited,text,textBytes);
            setProperty("BigSurfProbeWatermarks",text);
            // Wording: LOG-NO-REFUSAL matches "failed"; the count is in the property.
            IOLog("BigSurfDisplay probe policy checks refusals=%u entries=%u\n",found.checks.failed,
                  found.checks.count);
            IOFree(text,textBytes);
        }
    }
    if(found.plane==Status::Ok) {
        setProperty("BigSurfProbePipe",uint64_t(found.probe.pipe),32);
        setProperty("BigSurfProbeSurface",uint64_t(found.probe.surface),32);
        // Inherited, preserved, not owned (#36): CMTG secondary, VRR TG, pipe scaler.
        const auto &route=found.probe.routes[found.probe.pipe];const auto &plane=found.probe.plane;
        char text[224];
        snprintf(text,sizeof(text),"ddi2=0x%x vrr=0x%x ps=0x%x win-pos=0x%x win-size=0x%x pipesrc=0x%x htotal=0x%x vtotal=0x%x",
                 route.ddiControl2,route.vrrControl,plane.scaler,plane.scalerPosition,plane.scalerSize,
                 plane.pipeSource,plane.htotal,plane.vtotal);
        setProperty("BigSurfProbeInherited",text);
        snprintf(text,sizeof(text),"%s start=%u end=%u window-us=%u",found.frames==Status::Ok?"advancing":statusName(found.frames),
                 found.frameStart,found.frameEnd,frameWindowUs);
        setProperty("BigSurfProbeFrames",text);
    }
    if(found.policy==Status::Ok || found.timing.mode.width) {
        char text[224];
        if(found.policy==Status::Ok) {
            requestText(text,sizeof(text),found.inherited);setProperty("BigSurfProbeInheritedRequest",text);
            requestText(text,sizeof(text),found.wouldRequest);setProperty("BigSurfProbeWouldRequest",text);
        }
        const auto &t=found.timing;
        snprintf(text,sizeof(text),"active=%ux%u total=%ux%u clock-khz=%llu source=%ux%u scaled=%u vrr=%u vmin=%u vmax=%u flipline=%u guardband=%u",
                 t.mode.width,t.mode.height,t.mode.hTotal,t.mode.vTotal,(unsigned long long)(t.mode.pixelClockHz/1000),
                 t.planeWidth(),t.planeHeight(),unsigned(t.scaled),unsigned(t.vrr.enabled),t.vrr.vmin,t.vrr.vmax,
                 t.vrr.flipline,unsigned(t.vrr.guardband));
        setProperty("BigSurfProbeTiming",text);
        if(found.policy==Status::Ok)setProperty("BigSurfProbeRetirementBudget",uint64_t(found.retirementBudgetUs),32);
    }
    if(found.retained) {retained_=true;return finish("retained-display",unsigned(status));}
    if(status!=Status::Ok && found.plane!=Status::Ok) {
        if(controller_.close()!=BigSurfGpu::Result::Ok)retained_=true;
        return finish("refused-plane",unsigned(status));
    }
    // A policy refusal after a plane match still records the read-only memory
    // decisions (PAT inspect, inherited PTEs); the exercise does not run.
    const char *failed=nullptr;unsigned code=0;
    if(status!=Status::Ok) {
        // A clean preview with a stalled PIPE_FRMCOUNT: the pipe is not running.
        failed=found.policy==Status::Ok && found.frames!=Status::Ok?"refused-frames":"refused-policy";
        code=unsigned(status);
    }
    // Memory service in inspect mode: PAT read, never programmed.
    const auto mode=mapped?BigSurfGpu::DmaMode::DeviceMapped:BigSurfGpu::DmaMode::QualifiedIdentity;
    auto memory=controller_.prepareMemory(window_,mode,BigSurfGpu::PatPolicy::Inspect);
    auto state=controller_.memorySnapshot();
    setProperty("BigSurfProbePat",BigSurfGpu::patDecisionName(state.patDecision));
    setProperty("BigSurfProbePatIndex",uint64_t(state.pat),32);
    setProperty("BigSurfProbePatWrites",uint64_t(state.patWrites),32);
    setProperty("BigSurfProbeMemory",uint64_t(memory),32);
    if(memory!=BigSurfGpu::Result::Ok && !failed) {failed="refused-memory";code=unsigned(memory);}
    if(memory==BigSurfGpu::Result::Ok) {
        const auto span=(scanout.rowBytes*scanout.height+4095)&~uint64_t(4095);
        memory=controller_.verifyInheritedMapping({found.probe.surface,span},stolen);
        setProperty("BigSurfProbeInheritedPte",uint64_t(memory),32);
        if(memory!=BigSurfGpu::Result::Ok && !failed) {failed="refused-pte";code=unsigned(memory);}
    }
    if(!failed && state.patDecision==BigSurfGpu::PatDecision::Refuse) {
        failed="refused-pat";code=unsigned(BigSurfGpu::Result::Conflict);
    }
    if(!failed && level_==2) {
        // Stage-2 exercise: no plane, PAT or display write; FORCEWAKE and the
        // Wa_22019338487 barrier are held/applied by the memory service.
        const auto before=controller_.memorySnapshot();
        BigSurfGpu::BufferHandle buffer{};
        auto result=controller_.allocateScanout(exerciseBytes,BigSurfGpu::pageSize,buffer);
        if(result==BigSurfGpu::Result::Ok)result=controller_.verifyBuffer(buffer);
        if(buffer.id) {
            const auto freed=controller_.freeBuffer(buffer); // unbind + verify-cleared + free
            if(result==BigSurfGpu::Result::Ok)result=freed;
            if(freed!=BigSurfGpu::Result::Ok)retained_=true;
        }
        const auto after=controller_.memorySnapshot();
        setProperty("BigSurfProbeExerciseWrites",after.writes-before.writes,64);
        setProperty("BigSurfProbeExerciseBarriers",after.barriers-before.barriers,64);
        setProperty("BigSurfProbeExerciseResult",uint64_t(result),32);
        setProperty("BigSurfProbeExercise",result==BigSurfGpu::Result::Ok?"completed":"failed-retained");
        IOLog("BigSurfDisplay probe exercise result=%u writes=%llu barriers=%llu\n",unsigned(result),
              after.writes-before.writes,after.barriers-before.barriers);
        if(result!=BigSurfGpu::Result::Ok) {failed="failed-exercise";code=unsigned(result);}
    }
    if(!retained_ && controller_.closeMemory()!=BigSurfGpu::Result::Ok)retained_=true;
    if(!retained_ && controller_.close()!=BigSurfGpu::Result::Ok)retained_=true;
    if(retained_ && !failed) {failed="retained-memory";code=unsigned(BigSurfGpu::Result::Fault);}
    finish(failed?failed:"completed",code);
}
#endif
