// SPDX-License-Identifier: MIT
#include "InheritedProbe.hpp"
#include "GlobalDdb.hpp"
#include "InheritedFeatures.hpp"
#include "LunarClocks.hpp"

namespace BigSurfDisplay {
namespace {
bool same(const C10MessageProfile &a,const C10MessageProfile &b) {
    return a.qualified==b.qualified && a.port==b.port && a.laneReversal==b.laneReversal &&
        a.referenceClockKHz==b.referenceClockKHz;
}
bool same(const C10PortState &a,const C10PortState &b) {
    return a.buffer1==b.buffer1 && a.buffer2==b.buffer2 && a.clock==b.clock && a.ddi==b.ddi;
}
}
Status probeInheritedScanout(DisplayCoreOwner &core,const Scanout &geometry,InheritedProbe &out) {
    out.refusal=nullptr;
    auto status=validateScanoutGeometry(geometry);
    if(status!=Status::Ok){out.refusal="geometry";return status;}
    InheritedProbe captured[2]{};
    // On a refusal the caller sees the pass's per-pipe snapshots and check names (#46).
    auto refuse=[&out](const InheritedProbe &current,const char *name,Status result) {
        out.activePipes=current.activePipes;out.refusal=name;
        for(unsigned i=0;i<2;++i) {
            out.candidates[i]=current.candidates[i];out.mismatch[i]=current.mismatch[i];out.read[i]=current.read[i];
        }
        return result;
    };
    C10PortState ports[2][2]{};PlaneSnapshot planes[2][2]{};
    auto &r=core.registers();
    for(unsigned pass=0;pass<2;++pass) {
        status=core.displayReady();
        if(status!=Status::Ok)return refuse(captured[pass],"display-ready",status);
        LunarClocks clocks{};GlobalDdb ddb{};
        if((status=readLunarClocks(r,core.power(),clocks))!=Status::Ok ||
           (status=readGlobalDdb(r,core.power(),ddb))!=Status::Ok)return refuse(captured[pass],"clocks-ddb",status);
        if(clocks.referenceKHz!=38400)return refuse(captured[pass],"reference-clock",Status::Unsupported);
        if(!ddb.activePipes || (ddb.activePipes&~3U))return refuse(captured[pass],"active-pipes",Status::Unsupported);
        auto &current=captured[pass];current.activePipes=ddb.activePipes;
        unsigned matches=0;uint8_t usedPorts=0;
        for(uint8_t pipe=0;pipe<2;++pipe)if(ddb.activePipes&(1U<<pipe)) {
            InheritedLinkRoute route{};
            status=checkInheritedFeatures(r,core.power(),pipe,route);
            if(status!=Status::Ok)return refuse(current,"features",status);
            current.routes[pipe]=route;
            if(usedPorts&(1U<<route.port))return refuse(current,"shared-port",Status::Ownership);
            usedPorts|=uint8_t(1U<<route.port);
            C10Registers map{};
            status=c10RegisterMap(C10Port(route.port),map);
            if(status!=Status::Ok)return refuse(current,"c10-map",status);
            uint32_t buffer=0;
            status=r.read32(map.buffer1,buffer);
            if(status!=Status::Ok)return refuse(current,"c10-buffer",status);
            if(buffer==0xffffffffU)return refuse(current,"c10-buffer",Status::IO);
            auto &profile=current.profiles[pipe];
            profile={true,C10Port(route.port),bool(buffer&0x10000),clocks.referenceKHz};
            status=readActiveC10Port(r,profile,ports[pass][pipe]);
            if(status!=Status::Ok)return refuse(current,"c10-port",status);
            if(ports[pass][pipe].buffer1!=buffer ||
               ((ports[pass][pipe].ddi>>1)&7)+1!=route.lanes)return refuse(current,"c10-lanes",Status::Ownership);
            status=readInheritedPlaneSnapshot(r,pipe,planes[pass][pipe]);
            if(status!=Status::Ok)return refuse(current,"plane-read",status);
            current.candidates[pipe]=planes[pass][pipe];current.read[pipe]=true;
            // A pending latch is handled by InheritedScanout's two-frame
            // retirement. Discovery only matches the programmed GOP surface;
            // the address check here is range/alignment of PLANE_SURF itself.
            const auto &plane=planes[pass][pipe];
            // The snapshot's scaler is the word the feature check accepted.
            if(plane.scaled()!=route.scaled() || (route.scaled() && plane.scaler!=route.pipeScaler))
                return refuse(current,"scaler-changed",Status::Busy);
            if(validateInheritedPlaneSnapshot(plane,geometry,plane.surface,false,&current.mismatch[pipe])==Status::Ok) {
                ++matches;current.pipe=pipe;current.surface=plane.surface;current.plane=plane;
            }
        }
        if(matches!=1)return refuse(current,matches?"plane-match-many":"plane-match-none",Status::Ownership);
    }
    if(captured[0].activePipes!=captured[1].activePipes || captured[0].pipe!=captured[1].pipe ||
       captured[0].surface!=captured[1].surface)
        return refuse(captured[1],"unstable-match",Status::Busy);
    for(unsigned pipe=0;pipe<2;++pipe)if(captured[0].activePipes&(1U<<pipe)) {
        if(!sameInheritedState(captured[0].routes[pipe],captured[1].routes[pipe]) ||
           !same(captured[0].profiles[pipe],captured[1].profiles[pipe]) ||
           !same(ports[0][pipe],ports[1][pipe]) ||
           !samePlaneConfiguration(planes[0][pipe],planes[1][pipe]) ||
           planes[0][pipe].surface!=planes[1][pipe].surface)return refuse(captured[1],"unstable-state",Status::Busy);
    }
    status=core.displayReady();
    if(status==Status::Ok)out=captured[1];
    else refuse(captured[1],"display-ready",status);
    return status;
}
}
