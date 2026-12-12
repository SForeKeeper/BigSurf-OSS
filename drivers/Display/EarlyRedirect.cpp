// SPDX-License-Identifier: MIT
#include "EarlyRedirect.hpp"

namespace BigSurfDisplay {
int bootNdrvRange(uint64_t consoleBase,uint64_t rowBytes,uint64_t height,const NdrvRange *ranges,unsigned count) {
    const uint64_t base=consoleBase&~uint64_t(3);
    if(!ranges || !count || (rowBytes && height>UINT64_MAX/rowBytes))return -1;
    const uint64_t length=rowBytes*height;
    for(unsigned i=0;i<count;++i) {
        const auto &r=ranges[i];
        if(base<r.physical || r.length>UINT64_MAX-r.physical || base>=r.physical+r.length)continue;
        const uint64_t offset=base-r.physical; // IOSubMemoryDescriptor::initSubRange
        if(length<=r.length && offset<=r.length-length)return int(i);
    }
    return -1;
}
const char *earlyRedirectRefusal(const EarlyArgs &a) {
    if(a.ram!=3)return "refused-not-armed";
    if(a.verbose)return "refused-verbose";
    // #44: bigsurf-display=2 is the adopt token (our AuxKC IOFramebuffer takes
    // this redirect over from IONDRV, BigSurfFramebuffer.cpp); 1, the retired
    // BAR2 takeover, and every other nonzero value keep refusing.
    if(a.display && a.display!=2)return "refused-display-armed";
    // #102: bigsurf-ram-xe=1 admits BigSurfXe; it then opens GFX0 after the
    // redirect has yielded the PCI open (EarlyService.cpp).
    const bool xeContract=a.xeContract==1;
    if(a.xe && !xeContract)return "refused-bigsurfxe-armed";
    if(a.gpuTest || a.probe)return "refused-conflicting-mode";
    if(a.xeLoaded && !xeContract)return "refused-bigsurfxe-loaded";
    if(!a.windowGiven || !a.windowBytes || (a.windowBase&4095) || (a.windowBytes&4095) ||
       a.windowBytes>256ULL*1024*1024 || a.windowBase<0x800000 || a.windowBase>0xfee00000 ||
       a.windowBytes>0xfee00000-a.windowBase)
        return "refused-window";
    return nullptr;
}
uint64_t earlyScanoutBytes(const ConsoleVideo &video) {
    Scanout s{};
    if(normalizeConsoleVideo(video,s)!=Status::Ok || validateScanoutGeometry(s)!=Status::Ok)return 0;
    const uint64_t frame=s.rowBytes*s.height; // validateScanoutGeometry checked the product
    if(frame>UINT64_MAX-earlyTailBytes-4095)return 0;
    return (frame+earlyTailBytes+4095)&~uint64_t(4095);
}
const char *earlyWindowRefusal(const ConsoleVideo &video,uint64_t windowBytes) {
    const auto need=earlyScanoutBytes(video);
    return need && need>windowBytes?"refused-window-small":nullptr;
}
const char *redirectStepName(RedirectStep s) {
    switch(s) {
    case RedirectStep::None:return "none";
    case RedirectStep::Prepare:return "prepare";
    case RedirectStep::Flip:return "flip";
    case RedirectStep::DeviceMemory:return "device-memory";
    case RedirectStep::Console:return "console";
    case RedirectStep::Verify:return "verify";
    case RedirectStep::Done:return "done";
    }
    return "unknown";
}
const char *redirectStateName(RedirectState s) {
    switch(s) {
    case RedirectState::Idle:return "idle";
    case RedirectState::Refused:return "refused";
    case RedirectState::Redirected:return "redirected";
    case RedirectState::RolledBack:return "rolled-back";
    case RedirectState::Retained:return "failed-retained";
    }
    return "unknown";
}
namespace {
RedirectOutcome fail(RedirectState state,RedirectStep step,Status status,Status rollback=Status::Ok) {
    RedirectOutcome out;out.state=state;out.failed=step;out.status=status;out.rollback=rollback;
    return out;
}
// After the flip: undo in reverse order. The console goes back to the
// inherited surface first, so no CPU writer is left on RAM when the plane
// returns. A failing undo stops here: keep whatever is still in use.
RedirectOutcome rollBack(RedirectPorts &ports,RedirectStep step,Status status,bool console,bool range) {
    Status undo=Status::Ok;
    if(console)undo=ports.restoreConsole();
    if(undo==Status::Ok && range)undo=ports.removeDeviceRange();
    if(undo==Status::Ok)undo=ports.flipBack();
    if(undo==Status::Ok)undo=ports.release();
    return fail(undo==Status::Ok?RedirectState::RolledBack:RedirectState::Retained,step,status,undo);
}
}
RedirectOutcome runEarlyRedirect(RedirectPorts &ports) {
    auto status=ports.prepare();
    if(status!=Status::Ok) {
        const auto released=ports.release();
        return fail(released==Status::Ok?RedirectState::Refused:RedirectState::Retained,
                    RedirectStep::Prepare,status,released);
    }
    status=ports.flip();
    if(status!=Status::Ok) {
        // #44: a write that may have landed: flip back to the inherited surface
        // (InitialRamScanout::revertFlip proves its retirement) and release.
        // The console and device ranges never moved. A failed flip-back keeps
        // everything: RAM, leases and the RAM-addressed plane (Retained).
        if(ports.flipAttempted())return rollBack(ports,RedirectStep::Flip,status,false,false);
        const auto released=ports.release();
        return fail(released==Status::Ok?RedirectState::Refused:RedirectState::Retained,
                    RedirectStep::Flip,status,released);
    }
    status=ports.addDeviceRange();
    if(status!=Status::Ok)return rollBack(ports,RedirectStep::DeviceMemory,status,false,true);
    status=ports.redirectConsole();
    // setConsoleInfo may have applied even when it reports an error: restore.
    if(status!=Status::Ok)return rollBack(ports,RedirectStep::Console,status,true,true);
    status=ports.verify();
    if(status!=Status::Ok)return rollBack(ports,RedirectStep::Verify,status,true,true);
    RedirectOutcome out;out.state=RedirectState::Redirected;
    return out;
}
}
