// SPDX-License-Identifier: BSD-3-Clause
// RX block-ack frames, firmware payloads, compressed BA reclaim parsing, the
// reorder buffer and the session lifecycle against independent literals from
// IEEE 802.11-2020 9.6.5 and the pinned Linux fw/api/{datapath,rx,tx}.h,
// mld/agg.c and mld/rx.c (iwl_mld_is_dup).
#include "BlockAck.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
using namespace bigsurf;
using namespace bigsurf::ba;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static std::vector<uint8_t> bytes(const void *p,size_t n){auto *b=static_cast<const uint8_t *>(p);return {b,b+n};}
static const uint8_t own[6]={2,3,4,5,6,7},ap[6]={0x10,0x11,0x12,0x13,0x14,0x15};

static void frames() {
    // ADDBA request body: category 3, action 0, token 7, params (A-MSDU,
    // immediate, TID 5, window 64), timeout 0, SSC SN 100.
    const uint8_t request[9]={3,0,7,static_cast<uint8_t>(1|2|(5<<2)|(64<<6)),static_cast<uint8_t>((64<<6)>>8),0,0,0x40,0x06};
    AddbaRequest r;check(r.parse({request,9}),"ADDBA request parsed");
    check(r.token==7 && r.amsdu && r.immediate && r.tid==5 && r.window==64 && !r.timeout && r.ssn==100,"ADDBA request fields");
    check(!r.parse({request,8}),"short ADDBA request");
    uint8_t wrong[9];std::memcpy(wrong,request,9);wrong[1]=1;check(!r.parse({wrong,9}),"ADDBA response is not a request");
    uint8_t response[33];
    check(addbaResponse(response,own,ap,0x123,false,7,StatusSuccess,5,true,true,64,0)==33,"ADDBA response length");
    // Header: Action, DA/BSSID = AP, SA = us, sequence 0x123; body category 3,
    // action 1, token, status 0, params, timeout.
    const uint8_t expected[33]={0xd0,0,0,0,0x10,0x11,0x12,0x13,0x14,0x15,2,3,4,5,6,7,0x10,0x11,0x12,0x13,0x14,0x15,0x30,0x12,
        3,1,7,0,0,static_cast<uint8_t>(1|2|(5<<2)|(64<<6)),static_cast<uint8_t>((64<<6)>>8),0,0};
    check(bytes(response,33)==bytes(expected,33),"ADDBA response bytes (802.11-2020 9.6.5.3)");
    addbaResponse(response,own,ap,0x123,true,7,StatusDeclined,5,false,true,64,1000);
    check(response[1]==0x40 && u16(response+27)==37 && (u16(response+29)&1)==0 && u16(response+31)==1000,
          "protected declined response, A-MSDU bit and timeout as given");
    uint8_t d[30];check(delba(d,own,ap,5,false,6,false,ReasonTimeout)==30,"DELBA length");
    check(d[0]==0xd0 && d[24]==3 && d[25]==2 && u16(d+26)==(6<<12) && u16(d+28)==39 && u16(d+22)==0x50,"recipient DELBA TID 6 reason 39");
    Delba parsed;check(parsed.parse({d+24,6}) && parsed.tid==6 && !parsed.initiator && parsed.reason==39,"DELBA parse");
    const uint8_t initiator[6]={3,2,0x00,static_cast<uint8_t>((1<<3)|(2<<4)),37,0};
    check(parsed.parse({initiator,6}) && parsed.initiator && parsed.tid==2 && parsed.reason==37,"originator DELBA");
    check(!parsed.parse({initiator,5}),"short DELBA");
}

static void firmware() {
    uint8_t add[BaidPayload];baidAdd(add,1,5,100,64);
    // datapath.h:562-570 action ADD 0; alloc {sta_id_mask 1, tid 5,
    // reserved[3], ssn 100, win_size 64}; union of 12 bytes.
    const uint8_t a[16]={0,0,0,0,1,0,0,0,5,0,0,0,100,0,64,0};check(bytes(add,16)==bytes(a,16),"BAID ADD v2 payload");
    uint8_t remove[BaidPayload];baidRemove(remove,1,5);
    const uint8_t rm[16]={2,0,0,0,1,0,0,0,5,0,0,0,0,0,0,0};check(bytes(remove,16)==bytes(rm,16),"BAID REMOVE v2 payload");
    check(BaidConfiguration.group==5 && BaidConfiguration.opcode==0x16,"DATA_PATH_GROUP RX_BAID_ALLOCATION_CONFIG_CMD");
    uint8_t baid=0;const uint8_t reply[4]={3,0,0,0};check(baidResponse({reply,4},baid) && baid==3,"BAID response");
    const uint8_t bad[4]={32,0,0,0},longer[5]={3,0,0,0,0};
    check(!baidResponse({bad,4},baid) && !baidResponse({reply,3},baid) && !baidResponse({longer,5},baid),"BAID response bounds and exact size");
    Release r;const uint8_t frame[4]={4,0,0x34,0x12};check(frameRelease({frame,4},r) && r.baid==4 && r.nssn==0x234,"frame release");
    check(!frameRelease({frame,3},r),"short frame release dropped");
    uint8_t bar[8]={};put32(bar,5|(0<<4));put32(bar+4,0x0aa|(0x111<<12)|(4U<<24));
    check(barRelease({bar,8},r) && r.tid==5 && !r.station && r.nssn==0xaa && r.baid==4,"BAR release fields (rx.h:854-890)");
    put32(bar,5|(3<<4));check(barRelease({bar,8},r) && r.station==3,"BAR station field");
    // COMPRESSED_BA_RES v7: tfd_cnt at 28, entries {q_num, tfd_index, scd, tid, rsvd} from 32.
    std::vector<uint8_t> ba(48);put16(ba.data()+28,2);put16(ba.data()+32,7);put16(ba.data()+34,0x123);ba[37]=0;
    put16(ba.data()+40,9);put16(ba.data()+42,5);
    std::vector<std::pair<unsigned,unsigned>> seen;
    check(compressedBa({ba.data(),ba.size()},[&](unsigned q,uint16_t i){seen.push_back({q,i});}) &&
          seen==std::vector<std::pair<unsigned,unsigned>>({{7,0x123},{9,5}}),"compressed BA TFD entries");
    seen.clear();check(!compressedBa({ba.data(),47},[&](unsigned q,uint16_t i){seen.push_back({q,i});}) && seen.empty(),"short BA notif dropped whole");
    put16(ba.data()+28,0);check(compressedBa({ba.data(),32},[&](unsigned,uint16_t){check(false,"no entries");}),"tfd_cnt 0 reclaims nothing");
    check(!compressedBa({ba.data(),31},[](unsigned,uint16_t){}),"truncated header");
}

struct Sink {
    std::vector<uint16_t> sequence;std::vector<uint32_t> status;std::vector<bool> same;
    void operator()(Bytes b,uint32_t s,bool p){sequence.push_back(u16(b.data));status.push_back(s);same.push_back(p);}
};
static uint32_t reorderData(uint8_t baid,uint16_t sn,uint16_t nssn,bool old=false) {
    return (uint32_t(baid)<<24)|(uint32_t(sn)<<12)|nssn|(old?0x80000000U:0);
}
template<unsigned N,class S> static Result frame(Reorder<N> &r,S &sink,uint16_t sn,uint16_t nssn,uint64_t now=1,uint32_t status=0,
                                                 bool amsdu=false,bool last=false,uint8_t tid=5,uint8_t baid=3) {
    uint8_t data[2];put16(data,sn);
    return r.reorder(reorderData(baid,sn,nssn),status,tid,static_cast<uint8_t>(last?AmsduLast:0),
                     static_cast<uint8_t>(amsdu?MacFlags2Amsdu:0),{data,2},false,now,sink);
}
static void reordering() {
    Reorder<16> r;Sink sink;
    uint8_t data[2]={};
    check(r.reorder(reorderData(Invalid,0,0),0,5,0,0,{data,2},false,1,sink)==Result::Pass,"invalid BAID passes");
    check(r.reorder(reorderData(3,0,0),0,5,0,0,{data,2},false,1,sink)==Result::Pass,"BAID without session passes");
    check(r.start(5,3,100,8,0,1) && !r.start(5,4,100,8,0,1) && !r.start(6,3,0,8,0,1),"one session per TID and BAID");
    check(!r.start(1,9,0,257,0,1) && !r.start(1,9,0,0,0,1) && !r.start(8,9,0,8,0,1) && !r.start(1,32,0,8,0,1),"window, TID and BAID limits");
    check(frame(r,sink,100,101,1,0,false,false,6)==Result::Pass,"TID mismatch passes (agg.c:257-264)");
    // In order: SN below NSSN with nothing stored passes and moves head.
    check(frame(r,sink,100,101)==Result::Pass && r.sessions[5].head==101,"in-order frame passes");
    check(frame(r,sink,101,101)==Result::Pass && r.sessions[5].head==102,"SN equal to head after release passes (agg.c:301-305)");
    // Out of order: 103 arrives while 102 is missing (firmware NSSN 102).
    check(frame(r,sink,103,102)==Result::Buffered && r.sessions[5].stored==1 && sink.sequence.empty(),"hole buffers later frame");
    check(frame(r,sink,104,102)==Result::Buffered && r.stored()==2,"second frame behind hole");
    // 102 arrives; firmware NSSN now 105: release 102,103,104 in order.
    check(frame(r,sink,102,105)==Result::Buffered,"hole filler stored and released");
    check(sink.sequence==std::vector<uint16_t>({102,103,104}) && !r.sessions[5].stored && r.sessions[5].head==105,"in-order release");
    // Duplicates: firmware DUPLICATE status and BA_OLD_SN drop once valid.
    check(frame(r,sink,104,105,1,StatusDuplicate)==Result::Drop,"duplicate dropped");
    uint8_t d[2];put16(d,90);
    check(r.reorder(reorderData(3,90,105,true),0,5,0,0,{d,2},false,1,sink)==Result::Drop && r.dropped==2,"old SN dropped");
    // Window move by FRAME_RELEASE: 107 buffered, firmware gives up on 105/106.
    sink.sequence.clear();
    check(frame(r,sink,107,105,10)==Result::Buffered,"frame after a hole");
    r.release(r.sessions[5],108,sink,20);
    check(sink.sequence==std::vector<uint16_t>({107}) && r.sessions[5].head==108 && !r.sessions[5].stored,"frame release NSSN moves window");
    r.release(r.sessions[5],100,sink,21);check(r.sessions[5].head==100,"a release behind head only rewinds head, as Linux");
    r.release(r.sessions[5],108,sink,22);
    // Host safety net: a held frame is released after the hold budget.
    sink.sequence.clear();check(frame(r,sink,110,108,30)==Result::Buffered,"held behind 108/109");
    check(!r.expire(100,100,sink) && sink.sequence.empty(),"no flush before the hold budget");
    check(r.expire(131,100,sink)==1 && sink.sequence==std::vector<uint16_t>({110}) && r.sessions[5].head==111 && r.flushed==1,"timeout flush");
    // A-MSDU: subframes share SN; NSSN is trusted only on the last subframe.
    sink.sequence.clear();
    check(frame(r,sink,113,111,140,0,true,false)==Result::Buffered && r.sessions[5].head==111,"first subframe buffered behind hole");
    check(frame(r,sink,113,111,140,0,true,true)==Result::Buffered,"last subframe stored");
    check(r.sessions[5].stored==2,"both subframes in one SN entry");
    r.release(r.sessions[5],114,sink,150);check(sink.sequence==std::vector<uint16_t>({113,113}),"subframes released together");
    sink.sequence.clear();
    check(frame(r,sink,114,114,160,0,true,false)==Result::Pass && r.sessions[5].head==114,"non-last subframe keeps head");
    check(frame(r,sink,114,115,160,0,true,true)==Result::Pass && r.sessions[5].head==115,"last subframe advances head");
    // Flush keeps the session, releases across holes in order.
    check(frame(r,sink,117,115,170)==Result::Buffered && frame(r,sink,119,115,170)==Result::Buffered,"two frames behind holes");
    sink.sequence.clear();
    check(r.flush(sink,171)==2 && sink.sequence==std::vector<uint16_t>({117,119}) && r.sessions[5].head==120 && r.sessions[5].active,
          "flush delivers in order and keeps the session");
    // The samePn flag travels with a buffered subframe.
    Reorder<4> p;Sink ps;p.start(0,1,10,8,0,1);put16(d,12);
    p.reorder(reorderData(1,12,10),0,0,1,MacFlags2Amsdu,{d,2},true,1,ps);
    p.flush(ps);check(ps.same==std::vector<bool>({true}),"same-PN permission kept for a buffered subframe");
    // Sequence wrap.
    Reorder<16> w;Sink ws;check(w.start(0,3,4094,8,0,1),"session near wrap");
    check(frame(w,ws,4095,4094,1,0,false,false,0)==Result::Buffered,"4095 behind 4094");
    check(frame(w,ws,0,4094,1,0,false,false,0)==Result::Buffered,"0 behind 4094");
    check(frame(w,ws,4094,1,1,0,false,false,0)==Result::Buffered && ws.sequence==std::vector<uint16_t>({4094,4095,0}) &&
          w.sessions[0].head==1,"release across wrap");
    check(snLess(4095,0) && !snLess(0,4095) && snAdd(4090,10)==4 && snInc(4095)==0,"12-bit sequence arithmetic");
    // Pool exhaustion drops and counts.
    Reorder<16> small;Sink ss;check(small.start(1,2,0,64,0,1),"wide window, small pool");
    for(uint16_t sn=1;sn<=16;++sn){uint8_t b[2];put16(b,sn);small.reorder(reorderData(2,sn,0),0,1,0,0,{b,2},false,1,ss);}
    uint8_t b[2];put16(b,17);
    check(small.reorder(reorderData(2,17,0),0,1,0,0,{b,2},false,1,ss)==Result::Drop && small.overflow==1 && small.pool.available==0,"pool overflow");
    // DELBA/teardown releases everything held, in order, and frees the BAID.
    small.stop(1,ss);check(ss.sequence.size()==16 && ss.sequence.front()==1 && ss.sequence.back()==16,"stop releases all held frames");
    check(!small.session(2) && small.pool.available==16 && !small.active(),"stop frees session, BAID and slots");
    // Old SN before the first valid frame passes (BAR outside window).
    Reorder<16> fresh;Sink fs;fresh.start(5,3,10,8,0,1);put16(b,5);
    check(fresh.reorder(reorderData(3,5,10,true),0,5,0,0,{b,2},false,1,fs)==Result::Pass && !fresh.sessions[5].valid,"old SN before valid passes");
    // Session idle timeout: twice the ADDBA timeout in TU.
    Reorder<16> idle;idle.start(2,1,0,8,100,1000);
    check(idle.idle(1000+204)<0 && idle.idle(1000+205)==2,"inactivity after 2 x timeout TU");
    frame(idle,fs,0,1,1200,0,false,false,2,1);check(idle.idle(1300)<0,"any frame on the BAID refreshes the session");
    Reorder<16> none;none.start(3,4,0,8,0,1);check(none.idle(1000000)<0,"timeout 0 never expires");
}

// A delivery that tears the runtime down (a fault stops firmware) resets the
// buffer; no release loop may touch the pool afterwards.
struct Teardown {
    Reorder<8> *owner=nullptr;unsigned calls=0;
    void operator()(Bytes,uint32_t,bool){++calls;owner->reset();}
};
static void teardownDuringDelivery() {
    Reorder<8> r;Teardown t;t.owner=&r;r.start(4,2,0,8,0,1);
    uint8_t data[2];
    for(uint16_t sn:{2,3,4}){put16(data,sn);r.reorder(reorderData(2,sn,0),0,4,0,0,{data,2},false,1,t);}
    check(r.stored()==3,"three held frames");
    const auto epoch=r.epoch;
    put16(data,0);r.reorder(reorderData(2,0,5),0,4,0,0,{data,2},false,1,t);
    check(t.calls==1 && r.epoch==epoch+1 && !r.active() && r.pool.available==8,"release stops at the reset");
    r.start(4,2,0,8,0,1);for(uint16_t sn:{2,3}){put16(data,sn);r.reorder(reorderData(2,sn,0),0,4,0,0,{data,2},false,1,t);}
    t.calls=0;r.flush(t);check(t.calls==1 && !r.active() && r.pool.available==8,"flush stops at the reset");
    r.start(4,2,0,8,0,1);for(uint16_t sn:{2,3}){put16(data,sn);r.reorder(reorderData(2,sn,0),0,4,0,0,{data,2},false,1,t);}
    t.calls=0;r.stop(4,t);check(t.calls==1 && !r.active() && r.pool.available==8,"stop stops at the reset");
}

static void duplicates() {
    DuplicateFilter f;bool same=false;
    check(f.accept(0,0x100,false,0,0,same) && !same,"first frame accepted");
    check(!f.accept(0,0x100,true,0,0,same),"retried duplicate dropped (rx.c:1682-1685)");
    check(f.accept(0,0x100,false,0,0,same),"non-retried repeat accepted, as Linux");
    check(f.accept(1,0x200,false,1,MacFlags2Amsdu,same) && !same,"first A-MSDU subframe");
    check(f.accept(1,0x200,true,2,MacFlags2Amsdu,same) && same,"later subframe may reuse the PN (rx.c:1687-1690)");
    check(!f.accept(1,0x200,true,2,MacFlags2Amsdu,same),"retried same subframe dropped");
    check(!f.accept(1,0x210,false,1,0,same),"subframe index without A-MSDU flag dropped (rx.c:1676-1680)");
    check(f.accept(8,0x300,true,0,0,same) && !f.accept(9,0,false,0,0,same),"non-QoS index 8; QoS TID above 7 dropped");
    check(f.accept(2,0,true,0,0,same),"a retry on a fresh TID is not a duplicate");
    f.reset();check(f.accept(0,0x100,true,0,0,same),"reset forgets history");
}

// Firmware boundary for the lifecycle tests.
struct Firmware {
    std::vector<std::string> log;Error addResult=Error::None,removeResult=Error::None;uint8_t nextBaid=7;
    Error add(uint8_t tid,uint16_t ssn,uint16_t window,uint8_t &baid) {
        log.push_back("add "+std::to_string(tid)+" "+std::to_string(ssn)+" "+std::to_string(window));
        if(addResult==Error::None)baid=nextBaid;
        return addResult;
    }
    Error remove(uint8_t tid){log.push_back("remove "+std::to_string(tid));return removeResult;}
};
static void lifecycle() {
    Agreements<16> a;Firmware fw;Sink sink;Decision d;
    auto add=[&](uint8_t t,uint16_t s,uint16_t w,uint8_t &b){return fw.add(t,s,w,b);};
    auto remove=[&](uint8_t t){return fw.remove(t);};
    AddbaRequest r;r.token=1;r.tid=3;r.immediate=true;r.amsdu=true;r.window=0;r.ssn=5;r.timeout=0;
    check(a.request(r,false,false,1,add,remove,sink,d)==Error::None && d.respond && d.status==StatusDeclined && fw.log.empty(),
          "non-HT peer declined without firmware");
    check(a.request(r,true,false,1,add,remove,sink,d)==Error::None && d.status==StatusSuccess && d.window==64 && d.amsdu && d.immediate,
          "window 0 is the HT maximum");
    check(fw.log==std::vector<std::string>({"add 3 5 64"}) && a.reorder.session(7) && a.reorder.sessions[3].head==5 && a.started==1,
          "BAID ADD with SSN and window, session on the returned BAID");
    // Same token: update. Unchanged timeout succeeds with the current window;
    // a changed timeout is declined. No firmware command either way.
    r.window=16;r.ssn=9;
    check(a.request(r,true,false,2,add,remove,sink,d)==Error::None && d.status==StatusSuccess && d.window==64 && fw.log.size()==1,
          "repeated request: success with current window");
    r.timeout=100;check(a.request(r,true,false,2,add,remove,sink,d)==Error::None && d.status==StatusDeclined && fw.log.size()==1,
          "same token with a new timeout declined");
    // New token: stop the old session (REMOVE, release held frames), then ADD.
    uint8_t data[2];put16(data,8);a.reorder.reorder(reorderData(7,8,5),0,3,0,0,{data,2},false,3,sink);
    check(a.reorder.stored()==1,"a frame held behind SN 5-7");
    r.token=2;r.timeout=0;fw.nextBaid=9;
    check(a.request(r,true,false,4,add,remove,sink,d)==Error::None && d.status==StatusSuccess && d.window==16,"new token restarts");
    check(fw.log==std::vector<std::string>({"add 3 5 64","remove 3","add 3 9 16"}) && sink.sequence==std::vector<uint16_t>({8}) &&
          !a.reorder.session(7) && a.reorder.session(9) && a.stopped==1,"old session removed and released before the new ADD");
    // Parameters: window above 64, delayed policy, TSPEC TIDs.
    r.token=3;r.tid=4;r.window=65;
    check(a.request(r,true,false,5,add,remove,sink,d)==Error::None && d.status==StatusInvalidParameters,"window above 64 invalid");
    r.window=64;r.immediate=false;
    check(a.request(r,true,false,5,add,remove,sink,d)==Error::None && d.status==StatusInvalidParameters && !d.immediate,"delayed BA without peer support");
    r.tid=8;r.immediate=true;check(a.request(r,true,false,5,add,remove,sink,d)==Error::None && d.status==StatusInvalidParameters,"TID 8 invalid");
    check(fw.log.size()==3,"invalid requests never reach firmware");
    // Firmware outcomes: a malformed BAID response declines; a transport
    // failure propagates without a response decision.
    r.tid=4;fw.addResult=Error::Invalid;
    check(a.request(r,true,false,6,add,remove,sink,d)==Error::None && d.status==StatusDeclined && !a.reorder.forTid(4),"bad BAID response declined");
    fw.addResult=Error::Timeout;check(a.request(r,true,false,6,add,remove,sink,d)==Error::Timeout,"firmware timeout propagates");
    // A BAID already in use is a firmware contract violation: removed again.
    fw.addResult=Error::None;fw.nextBaid=9;fw.log.clear();
    check(a.request(r,true,false,7,add,remove,sink,d)==Error::None && d.status==StatusDeclined &&
          fw.log==std::vector<std::string>({"add 4 9 64","remove 4"}) && !a.reorder.forTid(4),"duplicate BAID removed and declined");
    // DELBA from the originator / teardown.
    fw.log.clear();check(a.stop(3,remove,sink)==Error::None && fw.log==std::vector<std::string>({"remove 3"}) && !a.reorder.active(),"stop sends REMOVE");
    check(a.stop(3,remove,sink)==Error::None && fw.log.size()==1,"stopping an absent session is a no-op");
    r.tid=1;fw.nextBaid=2;a.request(r,true,false,8,add,remove,sink,d);fw.removeResult=Error::Firmware;
    check(a.stop(1,remove,sink)==Error::Firmware && a.reorder.forTid(1),"failed REMOVE propagates and keeps the session");
    a.txPending=true;a.reset();
    check(!a.reorder.active() && !a.txPending && !a.started && a.reorder.pool.available==16,"reset (stop/restart/generation) releases all");
    // #670 HE peer: IEEE80211_MAX_AMPDU_BUF_HE, 256 for window 0, above 256 invalid.
    check(a.limit==HtWindow,"reset returns to the HT maximum");
    fw.addResult=fw.removeResult=Error::None;fw.log.clear();fw.nextBaid=5;a.limit=HeWindow;r.tid=2;r.token=9;r.window=0;
    check(a.request(r,true,false,9,add,remove,sink,d)==Error::None && d.status==StatusSuccess && d.window==256 &&
          fw.log==std::vector<std::string>({"add 2 9 256"}) && a.reorder.forTid(2) && a.reorder.forTid(2)->size==256,"HE window 0 is 256");
    r.tid=6;r.token=10;r.window=257;
    check(a.request(r,true,false,9,add,remove,sink,d)==Error::None && d.status==StatusInvalidParameters && fw.log.size()==1,"HE window above 256 invalid");
    r.window=65;fw.nextBaid=6;
    check(a.request(r,true,false,9,add,remove,sink,d)==Error::None && d.status==StatusSuccess && d.window==65,"HE window 65 accepted");
}

int main() {
    frames();firmware();reordering();teardownDuringDelivery();duplicates();lifecycle();
    std::printf("PASS BlockAckTests checks=%u\n",checks);
}
