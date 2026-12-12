// SPDX-License-Identifier: GPL-2.0-or-later
#include "../SnapshotCore.hpp"
#include <cassert>
#include <cstring>
#include <map>
#include <vector>
#include <iostream>

using namespace pmd;

struct Fake {
    std::map<uint64_t, unsigned char> bytes;
    std::map<uint64_t, uint64_t> pages;
    bool failReads = false;
    unsigned readCalls = 0;
    static uint64_t pageBase(uint64_t a) { return a & ~(PageSize - 1); }
    void put(uint64_t a, uint64_t v, size_t n) {
        for (size_t i=0; i<n; ++i) bytes[a+i] = (unsigned char)(v >> (i*8));
    }
    void mapPage(uint64_t va, uint64_t ppn) { pages[pageBase(va)] = ppn; }
    static bool read(void *ctx, uint64_t a, void *out, size_t n) {
        Fake &f = *static_cast<Fake*>(ctx); ++f.readCalls;
        if (f.failReads) return false;
        unsigned char *dst = static_cast<unsigned char*>(out);
        for (size_t i=0; i<n; ++i) {
            std::map<uint64_t,unsigned char>::const_iterator it=f.bytes.find(a+i);
            if (it==f.bytes.end()) return false;
            dst[i]=it->second;
        }
        return true;
    }
    static uint64_t physicalPage(void *ctx, uint64_t a) {
        Fake &f = *static_cast<Fake*>(ctx);
        std::map<uint64_t,uint64_t>::const_iterator it=f.pages.find(pageBase(a));
        return it==f.pages.end() ? 0 : it->second;
    }
    Reader reader() { Reader r={this,&read,&physicalPage}; return r; }
};

static const uint64_t ARRAY=UINT64_C(0xffff800000100000);
static const uint64_t DATA0=UINT64_C(0xffff800000200000);
static const uint64_t DATA2=UINT64_C(0xffff800000202000);
static const uint64_t PKG=UINT64_C(0xffff800000300000);
static const uint64_t PKG2=UINT64_C(0xffff800000304000);
static const uint32_t POFF=0x20, IOFF=0x50;
static Layout layout(uint32_t n=3) { Layout l={ARRAY,n,POFF,IOFF}; return l; }
static void setup(Fake &f, uint64_t pkg=PKG) {
    f.mapPage(ARRAY,10); f.mapPage(DATA0,20); f.mapPage(DATA2,21);
    f.mapPage(PKG,30); f.mapPage(PKG2,31);
    f.put(ARRAY,DATA0,8); f.put(ARRAY+8,0,8); f.put(ARRAY+16,DATA2,8);
    f.put(DATA0+POFF,pkg,8); f.put(DATA2+POFF,pkg,8);
    f.put(pkg+IOFF,3,4);
}

static void baselineAndSparse() {
    Fake f; setup(f); State s{};
    sample(s,f.reader(),layout(),100);
    assert(s.latest.status==StatusOk && s.baseline.validMask==5);
    assert(s.baseline.snapshot.cpus[0].package==PKG);
    assert(s.baseline.snapshot.cpus[2].package==PKG);
    assert(s.baseline.ticks[0]==100 && s.baseline.seq[0]==1);
    assert(s.baseline.ticks[2]==100 && s.baseline.seq[2]==1);
    assert(s.latest.cpus[1].dataStatus==StatusAbsentSlot);
    assert(s.latest.cpus[0].activeKnown==0);
    const uint32_t transitions=s.transitionCount;
    f.put(PKG+IOFF,99,4);
    sample(s,f.reader(),layout(),101);
    assert(!s.anomalyValid); // Idle-only change is not a mapping/pointer anomaly.
    assert(s.transitionCount==transitions);
    assert(s.baseline.snapshot.cpus[0].idle==3);
    assert(s.latest.cpus[0].idle==99);

    Fake late; setup(late); State later{};
    sample(later,late.reader(),layout(),200);
    late.put(ARRAY+8,DATA2,8); late.put(DATA2+POFF,PKG,8);
    sample(later,late.reader(),layout(),207);
    assert(later.baseline.ticks[0]==200 && later.baseline.seq[0]==1);
    assert(later.baseline.ticks[1]==207 && later.baseline.seq[1]==2);
}
static void invalidBoundsAndReads() {
    Fake f; setup(f); State s{};
    Layout l=layout(9); sample(s,f.reader(),l,1);
    assert(s.latest.status==StatusInvalidLayout && f.readCalls==0);
    l=layout(); l.cpuDataArray=0; sample(s,f.reader(),l,2);
    assert(s.latest.status==StatusInvalidLayout);
    l=layout(); l.cpuDataArray=0x1234; sample(s,f.reader(),l,3);
    assert(s.latest.status==StatusInvalidLayout);
    l=layout(); l.cpuDataArray=UINT64_C(0xffff000000000000); sample(s,f.reader(),l,4);
    assert(s.latest.status==StatusInvalidLayout);

    Fake bad; const uint64_t end=UINT64_C(0xffff800000400ffc);
    bad.mapPage(end,40); bad.put(end,DATA0,8);
    Layout cross={end,1,POFF,IOFF}; State t{};
    sample(t,bad.reader(),cross,1);
    assert(t.latest.cpus[0].dataStatus==StatusCrossPage);

    Fake over; setup(over); over.put(ARRAY,UINT64_C(0xfffffffffffffff0),8);
    State u{}; sample(u,over.reader(),layout(1),1);
    assert(u.latest.cpus[0].packageStatus==StatusBadAddress);

    Fake failed; setup(failed); failed.failReads=true;
    State v{}; sample(v,failed.reader(),layout(),1);
    assert(v.latest.cpus[0].dataStatus==StatusReadFailed);
}
static void mappingAndPointerAnomalies() {
    Fake f; setup(f); State s{}; sample(s,f.reader(),layout(),10);
    f.pages[Fake::pageBase(PKG)]=99; // Same package pointer, changed kernel-pmap mapping.
    sample(s,f.reader(),layout(),11);
    assert(s.anomalyValid && s.firstAnomaly.kind==AnomalyMapping);
    assert(s.firstAnomaly.status==StatusMappingChanged);
    assert(s.firstAnomaly.baselinePackage==PKG && s.firstAnomaly.currentPackage==PKG);
    assert(s.baseline.snapshot.cpus[0].currentPage==30);

    Fake lost; setup(lost); State loss{}; sample(loss,lost.reader(),layout(),20);
    lost.pages.erase(Fake::pageBase(PKG));
    sample(loss,lost.reader(),layout(),21);
    assert(loss.anomalyValid && loss.firstAnomaly.kind==AnomalyMapping);
    assert(loss.firstAnomaly.status==StatusUnmapped);
    assert(loss.firstAnomaly.currentPackage==PKG && loss.firstAnomaly.currentPage==0);

    Fake remapBeforeRead; setup(remapBeforeRead); State remap{};
    sample(remap,remapBeforeRead.reader(),layout(),30);
    remapBeforeRead.pages[Fake::pageBase(PKG)]=55;
    remapBeforeRead.failReads=true;
    Snapshot captured{};
    capture(captured,remapBeforeRead.reader(),layout(),remap,31);
    assert(captured.cpus[0].basePage==55 && captured.cpus[0].dataStatus==StatusReadFailed);
    sample(remap,remapBeforeRead.reader(),layout(),31);
    assert(remap.anomalyValid && remap.firstAnomaly.kind==AnomalyMapping);
    assert(remap.firstAnomaly.status==StatusMappingChanged);

    const uint64_t edgePkg=UINT64_C(0xffff80000030ffc0);
    Fake edge; setup(edge,edgePkg); edge.mapPage(edgePkg+IOFF,40);
    State edgeState{}; sample(edgeState,edge.reader(),layout(),40);
    assert(edgeState.baseline.snapshot.cpus[0].currentPage==40);
    edge.pages[Fake::pageBase(edgePkg)]=77; // Package base is not the observed field mapping.
    sample(edgeState,edge.reader(),layout(),41);
    assert(!edgeState.anomalyValid);
    edge.pages[Fake::pageBase(edgePkg+IOFF)]=41;
    sample(edgeState,edge.reader(),layout(),42);
    assert(edgeState.anomalyValid && edgeState.firstAnomaly.status==StatusMappingChanged);

    Fake g; setup(g); State p{}; sample(p,g.reader(),layout(),1);
    g.put(DATA0+POFF,PKG2,8); g.put(PKG2+IOFF,7,4);
    sample(p,g.reader(),layout(),2);
    assert(p.anomalyValid && p.firstAnomaly.kind==AnomalyPointer);
    assert(p.firstAnomaly.currentPackage==PKG2);
    assert(p.baseline.snapshot.cpus[0].package==PKG);
}
static void unreadabilityFirstAnomalyAndWrap() {
    Fake f; setup(f); State s{}; sample(s,f.reader(),layout(),1);
    f.failReads=true; sample(s,f.reader(),layout(),2);
    assert(s.anomalyValid && s.firstAnomaly.kind==AnomalyUnreadable);
    const uint64_t firstSeq=s.firstAnomaly.seq;
    f.failReads=false;
    for (uint64_t i=3;i<45;++i) {
        f.pages[Fake::pageBase(PKG)]=(i&1) ? 30 : 31;
        sample(s,f.reader(),layout(),i);
    }
    assert(s.historyCount==HistoryCapacity);
    assert(s.firstAnomaly.seq==firstSeq);
    assert(s.transitionCount > HistoryCapacity);
}
static void reportBounds() {
    Fake f; setup(f); State s{}; sample(s,f.reader(),layout(),42);
    char full[ReportCapacity]; size_t n=formatReport(s,0,50,full,sizeof(full));
    assert(n>0 && n<sizeof(full) && full[n]=='\0');
    assert(std::strncmp(full,"PMD1",4)==0);
    assert(std::strstr(full,"kpm/cached age=8")!=0);
    char tiny[8]; size_t m=formatReport(s,0,50,tiny,sizeof(tiny));
    assert(m==1 && tiny[0]=='!' && tiny[m]=='\0');
    char exact[1]={'x'}; assert(formatReport(s,0,50,exact,sizeof(exact))==0 && exact[0]=='\0');
    char cap[ReportCapacity]; n=formatReport(s,0,50,cap,128);
    assert(n==127 && cap[n]=='\0');
    assert(std::strstr(cap,"...[truncated]")!=0);
    char oversized[ReportCapacity+32];
    n=formatReport(s,0,50,oversized,sizeof(oversized));
    assert(n<ReportCapacity && oversized[n]=='\0');
    Snapshot panic{}; panic.registered=0;
    char withPanic[ReportCapacity]; formatReport(s,&panic,52,withPanic,sizeof(withPanic));
    assert(std::strstr(withPanic,"panic=fresh")!=0);

    Fake two; setup(two); two.put(ARRAY+8,DATA2,8); two.put(DATA2+POFF,PKG,8);
    Layout twoLayout=layout(2); State pair{};
    sample(pair,two.reader(),twoLayout,1000);
    Snapshot fresh{}; capture(fresh,two.reader(),twoLayout,pair,1003);
    char budget[850]; n=formatReport(pair,&fresh,1004,budget,sizeof(budget));
    assert(n<sizeof(budget) && budget[n]=='\0');
    assert(std::strstr(budget,"C0 ")!=0 && std::strstr(budget,"C1 ")!=0);
    assert(std::strstr(budget," F")!=0 && std::strstr(budget,"...[truncated]")==0);
    assert(std::strstr(budget,"B") < std::strstr(budget,"C1 ")); // CPU comparisons precede bulk panic rows.
}
int main() {
    baselineAndSparse(); invalidBoundsAndReads(); mappingAndPointerAnomalies();
    unreadabilityFirstAnomalyAndWrap(); reportBounds();
    std::cout << "SnapshotCoreTests: PASS\n";
    return 0;
}
