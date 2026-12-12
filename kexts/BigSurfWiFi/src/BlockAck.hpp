// SPDX-License-Identifier: BSD-3-Clause
// RX block-ack sessions for the single AP station: ADDBA/DELBA action frames,
// RX_BAID_ALLOCATION_CONFIG_CMD payloads, the host reorder buffer driven by the
// firmware reorder data in each RX MPDU descriptor, the ingress duplicate
// filter and the compressed BA TX reclaim notification. Pure and host-testable.
//
// Linux c03c1a14507dfaf8b856c2608f9ac216021fc222 (iwlwifi, BSD alternative):
// mld/agg.c:9-40 iwl_mld_reorder_release_frames, :83-151 frame and BAR release
// handlers, :153-189 iwl_mld_del_ba, :194-333 iwl_mld_reorder, :336-385 session
// timer, :387-465 BAID add/remove commands, :515-650 iwl_mld_ampdu_rx_start/
// stop; mld/rx.c:1635-1699 iwl_mld_is_dup; mld/tx.c:1383-1434 compressed BA;
// fw/api/datapath.h:493-570 (iwl_rx_baid_cfg_cmd v2), fw/api/rx.h:150-261 and
// 854-890, fw/api/tx.h:657-744. Frame formats: IEEE 802.11-2020 9.6.5. TX
// A-MPDU is set up by firmware (mld/mac80211.c:2059-2066: the
// TX_AMPDU_SETUP_IN_HW offload), so only the recipient side lives here. The
// session policy (window, A-MSDU, decline rules, DELBA reasons) is mac80211
// net/mac80211/agg-rx.c, which is not in the pinned references; it is
// reproduced from knowledge of upstream mac80211 and marked "mac80211".
#pragma once
#include "Protocol.hpp"
namespace bigsurf { namespace ba {

// RX_BAID_ALLOCATION_CONFIG_CMD (DATA_PATH_GROUP 0x16) v2: action + union of
// alloc {sta_id_mask, tid, reserved[3], ssn, win_size} / remove {sta_id_mask,
// tid}; the union is as large as its largest member (12 bytes).
constexpr CommandId BaidConfiguration={5,0x16},BarFrameRelease={0,0xc2},FrameRelease={0,0xc3},CompressedBa={0,0xc5};
constexpr unsigned BaidPayload=16,MaxBaid=32,Invalid=0x7f;
inline void baidAdd(uint8_t (&out)[BaidPayload],uint32_t stations,uint8_t tid,uint16_t ssn,uint16_t window) {
    for(auto &b:out)b=0;
    put32(out,0);put32(out+4,stations);out[8]=tid;put16(out+12,ssn);put16(out+14,window);
}
inline void baidRemove(uint8_t (&out)[BaidPayload],uint32_t stations,uint8_t tid) {
    for(auto &b:out)b=0;
    put32(out,2);put32(out+4,stations);put32(out+8,tid);
}
// iwl_rx_baid_cfg_resp: exactly one __le32 BAID below IWL_MAX_BAID (agg.c:442-459).
inline bool baidResponse(Bytes b,uint8_t &baid) {
    if(!b.data || b.size!=4 || u32(b.data)>=MaxBaid)return false;
    baid=static_cast<uint8_t>(u32(b.data));return true;
}
// FRAME_RELEASE (0xc3) iwl_frame_release {baid, reserved, nssn} and
// BAR_FRAME_RELEASE (0xc2) iwl_bar_frame_release {sta_tid, ba_info}. Short
// payloads are dropped (IWL_FW_CHECK, agg.c:90-93 and :110-113).
struct Release {uint8_t baid=Invalid,tid=0,station=0;uint16_t nssn=0;};
inline bool frameRelease(Bytes b,Release &r) {
    if(!b.data || b.size<4)return false;
    r=Release();r.baid=b.data[0];r.nssn=u16(b.data+2)&0xfff;return true;
}
inline bool barRelease(Bytes b,Release &r) {
    if(!b.data || b.size<8)return false;
    r=Release();
    const uint32_t staTid=u32(b.data),info=u32(b.data+4);
    r.tid=staTid&15;r.station=(staTid>>4)&31;r.nssn=info&0xfff;r.baid=(info>>24)&0x3f;return true;
}
// COMPRESSED_BA_RES v7 (fw/api/tx.h:722-744): 32-byte header, tfd_cnt at 28,
// then tfd_cnt iwl_compressed_ba_tfd {q_num, tfd_index, scd_queue, tid, rsvd}.
// The visitor gets each (queue, index) pair; reclaim frees up to the index,
// exclusive, as iwl_mld_tx_reclaim_txq does. A short notification is dropped.
template<class Visit> bool compressedBa(Bytes b,Visit &&visit) {
    if(!b.data || b.size<32)return false;
    const unsigned count=u16(b.data+28);
    if(!count)return true;
    if(b.size<32+size_t(count)*8)return false;
    for(unsigned i=0;i<count;++i){const auto *t=b.data+32+i*8;visit(u16(t),u16(t+2));}
    return true;
}

// Block Ack action frames (category 3).
struct AddbaRequest {
    uint8_t token=0,tid=0;bool amsdu=false,immediate=false;uint16_t window=0,timeout=0,ssn=0;
    // body = action frame body starting at the category byte.
    bool parse(Bytes body) {
        if(!body.data || body.size<9 || body.data[0]!=3 || body.data[1]!=0)return false;
        token=body.data[2];const uint16_t parameters=u16(body.data+3);
        amsdu=parameters&1;immediate=(parameters>>1)&1;tid=(parameters>>2)&15;window=parameters>>6;
        timeout=u16(body.data+5);ssn=static_cast<uint16_t>(u16(body.data+7)>>4);return true;
    }
};
struct Delba {
    uint8_t tid=0;bool initiator=false;uint16_t reason=0;
    bool parse(Bytes body) {
        if(!body.data || body.size<6 || body.data[0]!=3 || body.data[1]!=2)return false;
        const uint16_t parameters=u16(body.data+2);initiator=(parameters>>11)&1;tid=parameters>>12;
        reason=u16(body.data+4);return true;
    }
};
constexpr uint16_t StatusSuccess=0,StatusDeclined=37,StatusInvalidParameters=38;
constexpr uint16_t ReasonUnspecifiedQos=32,ReasonLeave=36,ReasonEndBa=37,ReasonTimeout=39;
inline void actionHeader(uint8_t *f,const uint8_t *own,const uint8_t *peer,uint16_t sequence,bool protect) {
    for(unsigned i=0;i<24;++i)f[i]=0;
    f[0]=0xd0;f[1]=protect?0x40:0;
    for(unsigned i=0;i<6;++i){f[4+i]=peer[i];f[10+i]=own[i];f[16+i]=peer[i];}
    put16(f+22,static_cast<uint16_t>((sequence&0xfff)<<4));
}
// mac80211 agg-rx.c ieee80211_send_addba_resp: A-MSDU supported when the
// hardware supports A-MSDU in A-MPDU (Linux mld sets it), the policy, TID,
// window and timeout of the session.
inline size_t addbaResponse(uint8_t (&f)[33],const uint8_t *own,const uint8_t *peer,uint16_t sequence,bool protect,
                            uint8_t token,uint16_t status,uint8_t tid,bool amsdu,bool immediate,uint16_t window,uint16_t timeout) {
    actionHeader(f,own,peer,sequence,protect);f[24]=3;f[25]=1;f[26]=token;put16(f+27,status);
    put16(f+29,static_cast<uint16_t>((amsdu?1:0)|(immediate?2:0)|((tid&15)<<2)|(window<<6)));put16(f+31,timeout);return 33;
}
// ieee80211_send_delba: initiator bit and TID in the DELBA parameter set.
inline size_t delba(uint8_t (&f)[30],const uint8_t *own,const uint8_t *peer,uint16_t sequence,bool protect,
                    uint8_t tid,bool initiator,uint16_t reason) {
    actionHeader(f,own,peer,sequence,protect);f[24]=3;f[25]=2;
    put16(f+26,static_cast<uint16_t>(((initiator?1:0)<<11)|((tid&15)<<12)));put16(f+28,reason);return 30;
}

// 12-bit sequence arithmetic (mac80211 ieee80211_sn_less/inc/add).
inline uint16_t snInc(uint16_t sn) {return (sn+1)&0xfff;}
inline uint16_t snAdd(uint16_t a,uint16_t b) {return (a+b)&0xfff;}
inline bool snLess(uint16_t a,uint16_t b) {return ((a-b)&0xfff)>2048;}

// Fixed storage shared by all sessions. Each slot holds one MPDU (one A-MSDU
// subframe after hardware de-aggregation) after descriptor stripping;
// subframes of one SN chain. Linux keeps sk_buffs per entry; when this pool is
// exhausted the frame is dropped and counted (a loss the peer recovers).
struct Stored {uint16_t length=0,next=0xffff;uint32_t status=0;bool samePn=false;uint8_t data[4032];};
constexpr uint16_t None=0xffff;
template<unsigned Slots> struct Pool {
    static_assert(Slots>0 && Slots<0xffff,"pool size");
    Stored slots[Slots];uint16_t free=None;unsigned available=0;
    void reset() {free=None;available=0;for(unsigned i=Slots;i-->0;){slots[i].length=0;slots[i].next=free;free=static_cast<uint16_t>(i);++available;}}
    uint16_t take() {if(free==None)return None;const auto i=free;free=slots[i].next;slots[i].next=None;--available;return i;}
    void give(uint16_t i) {slots[i].length=0;slots[i].next=free;free=i;++available;}
};

// mac80211 agg-rx.c: IEEE80211_MAX_AMPDU_BUF_HT (64) for an HT/VHT peer,
// IEEE80211_MAX_AMPDU_BUF_HE (256) for an HE peer (#670); EHT is not
// negotiated. iwlmld's max_rx_aggregation_subframes (512) is above both.
constexpr unsigned HtWindow=64,HeWindow=256,MaxWindow=HeWindow;
struct Session {
    bool active=false,valid=false,amsdu=false,immediate=true;uint8_t tid=0,baid=Invalid,token=0;
    uint16_t head=0,size=0,stored=0,timeout=0;
    uint64_t lastRx=0,lastProgress=0;
    uint16_t first[MaxWindow],last[MaxWindow];
    void clear() {
        active=valid=amsdu=false;immediate=true;tid=0;baid=Invalid;token=0;head=size=stored=timeout=0;lastRx=lastProgress=0;
        for(unsigned i=0;i<MaxWindow;++i)first[i]=last[i]=None;
    }
    Session(){clear();}
};

enum class Result {Pass,Buffered,Drop};
// RX MPDU descriptor fields (fw/api/rx.h): status bit 22 DUPLICATE,
// reorder_data NSSN 0-11, SN 12-23, BAID 24-30, OLD_SN 31; mac_flags2 0x40
// A-MSDU; amsdu_info 0x80 last subframe, 0x7f subframe index.
constexpr uint32_t StatusDuplicate=1U<<22;
constexpr uint8_t MacFlags2Amsdu=0x40,AmsduLast=0x80,AmsduIndex=0x7f;
inline uint8_t reorderBaid(uint32_t reorder) {return (reorder>>24)&0x7f;}

// Delivery callback: void(Bytes frame,uint32_t status,bool samePn).
// A delivery may tear the whole runtime down (a fault stops firmware and
// resets this object); every release loop stops when the epoch moves.
template<unsigned Slots> class Reorder {
public:
    Pool<Slots> pool;Session sessions[8];uint8_t byBaid[MaxBaid];
    uint64_t dropped=0,overflow=0,flushed=0;uint32_t epoch=0;
    Reorder(){reset();}
    void reset() {
        pool.reset();for(auto &s:sessions)s.clear();
        for(auto &b:byBaid)b=0xff;
        dropped=overflow=flushed=0;++epoch;
    }
    Session *session(uint8_t baid) {return baid<MaxBaid && byBaid[baid]<8?&sessions[byBaid[baid]]:nullptr;}
    Session *forTid(uint8_t tid) {return tid<8 && sessions[tid].active?&sessions[tid]:nullptr;}
    unsigned active() const {unsigned n=0;for(const auto &s:sessions)n+=s.active;return n;}
    unsigned stored() const {unsigned n=0;for(const auto &s:sessions)n+=s.stored;return n;}
    uint8_t tids() const {uint8_t m=0;for(const auto &s:sessions)if(s.active)m=static_cast<uint8_t>(m|(1U<<s.tid));return m;}
    // agg.c:568-603: the session takes the BAID firmware returned; head = SSN.
    bool start(uint8_t tid,uint8_t baid,uint16_t ssn,uint16_t window,uint16_t timeout,uint64_t now) {
        if(tid>=8 || baid>=MaxBaid || !window || window>MaxWindow || sessions[tid].active || byBaid[baid]!=0xff)return false;
        auto &s=sessions[tid];s.clear();s.active=true;s.tid=tid;s.baid=baid;s.head=ssn&0xfff;s.size=window;
        s.timeout=timeout;s.lastRx=s.lastProgress=now;byBaid[baid]=tid;return true;
    }
    // iwl_mld_reorder_release_frames: deliver every SN before nssn, in order.
    template<class Deliver> void release(Session &s,uint16_t nssn,Deliver &&deliver,uint64_t now=0) {
        const uint32_t current=epoch;
        uint16_t sn=s.head;const bool moved=snLess(sn,nssn);
        while(snLess(sn,nssn)) {
            const unsigned index=sn%s.size;sn=snInc(sn);
            uint16_t i=s.first[index];s.first[index]=s.last[index]=None;
            while(i!=None) {
                auto &slot=pool.slots[i];const auto next=slot.next;
                --s.stored;
                deliver(Bytes{slot.data,slot.length},slot.status,slot.samePn);
                if(epoch!=current)return; // torn down by the delivery
                pool.give(i);i=next;
            }
        }
        s.head=nssn&0xfff;if(now && moved)s.lastProgress=now;
    }
    // iwl_mld_del_ba: release everything (head + window), then forget.
    template<class Deliver> void stop(uint8_t tid,Deliver &&deliver) {
        if(tid>=8 || !sessions[tid].active)return;
        auto &s=sessions[tid];const uint32_t current=epoch;
        release(s,snAdd(s.head,s.size),deliver);
        if(epoch!=current)return;
        if(s.baid<MaxBaid)byBaid[s.baid]=0xff;
        s.clear();
    }
    // Release every stored frame in order across holes, keeping the sessions.
    template<class Deliver> unsigned flush(Deliver &&deliver,uint64_t now=0) {
        unsigned released=0;const uint32_t current=epoch;
        for(auto &s:sessions) {
            if(!s.active || !s.stored)continue;
            uint16_t end=s.head;
            for(uint16_t k=0;k<s.size;++k){const uint16_t sn=snAdd(s.head,k);if(s.first[sn%s.size]!=None)end=snInc(sn);}
            released+=s.stored;release(s,end,deliver,now);++flushed;
            if(epoch!=current)return released;
        }
        return released;
    }
    // Host safety net: a hole held longer than holdMs is flushed in order.
    // Linux relies on the firmware reorder timer, which sends FRAME_RELEASE;
    // this only covers a release notification lost to a full callback queue.
    template<class Deliver> unsigned expire(uint64_t now,uint64_t holdMs,Deliver &&deliver) {
        unsigned released=0;const uint32_t current=epoch;
        for(auto &s:sessions) {
            if(!s.active || !s.stored || now-s.lastProgress<holdMs)continue;
            uint16_t end=s.head;
            for(uint16_t k=0;k<s.size;++k){const uint16_t sn=snAdd(s.head,k);if(s.first[sn%s.size]!=None)end=snInc(sn);}
            released+=s.stored;release(s,end,deliver,now);++flushed;
            if(epoch!=current)return released;
        }
        return released;
    }
    // A session whose ADDBA timeout (TU) passed twice without traffic, as the
    // mld session timer (agg.c:336-385) before mac80211 tears it down.
    int idle(uint64_t now) const {
        for(const auto &s:sessions)if(s.active && s.timeout && (now-s.lastRx)*1000>uint64_t(s.timeout)*1024*2)return s.tid;
        return -1;
    }
    // iwl_mld_reorder for one QoS data MPDU (unicast, data present) that the
    // caller already matched to the station. frame is copied when buffered.
    template<class Deliver> Result reorder(uint32_t reorderData,uint32_t status,uint8_t tid,uint8_t amsduInfo,uint8_t macFlags2,
                                           Bytes frame,bool samePn,uint64_t now,Deliver &&deliver) {
        const uint8_t baid=reorderBaid(reorderData);
        if(baid==Invalid || baid>=MaxBaid)return Result::Pass;
        auto *s=session(baid);
        if(!s || s->tid!=tid)return Result::Pass;
        s->lastRx=now;
        const bool old=reorderData>>31;
        if(!s->valid && old)return Result::Pass;
        s->valid=true;
        if((status&StatusDuplicate) || old){++dropped;return Result::Drop;}
        const uint16_t sn=(reorderData>>12)&0xfff,nssn=reorderData&0xfff;
        const bool amsdu=macFlags2&MacFlags2Amsdu,lastSubframe=amsduInfo&AmsduLast;
        if(!s->stored && snLess(sn,nssn)) {
            if(!amsdu || lastSubframe){s->head=nssn;s->lastProgress=now;}
            return Result::Pass;
        }
        if(!s->stored && sn==s->head) {
            if(!amsdu || lastSubframe){s->head=snInc(s->head);s->lastProgress=now;}
            return Result::Pass;
        }
        if(!frame.data || frame.size>sizeof(Stored::data)){++dropped;return Result::Drop;}
        const auto i=pool.take();
        if(i==None){++overflow;return Result::Drop;}
        auto &slot=pool.slots[i];
        for(size_t k=0;k<frame.size;++k)slot.data[k]=frame.data[k];
        slot.length=static_cast<uint16_t>(frame.size);slot.status=status;slot.samePn=samePn;
        const unsigned index=sn%s->size;
        if(s->last[index]==None)s->first[index]=i;else pool.slots[s->last[index]].next=i;
        s->last[index]=i;
        if(!s->stored)s->lastProgress=now;
        ++s->stored;
        if(!amsdu || lastSubframe)release(*s,nssn,deliver,now);
        else if(s->stored==1)s->head=nssn;
        return Result::Buffered;
    }
};

// RX duplicate check across A-MSDU subframes (mld/rx.c:1635-1699
// iwl_mld_is_dup): control, null-function and group-addressed frames are not
// checked; a QoS TID above 7 is dropped; a subframe index without the A-MSDU
// flag is dropped; a retried frame with the same sequence control and a
// subframe index not above the last one is a duplicate; same sequence with a
// higher subframe index may reuse the PN (RX_FLAG_ALLOW_SAME_PN).
struct DuplicateFilter {
    uint16_t sequence[9];uint8_t subframe[9];bool seen[9];
    DuplicateFilter(){reset();}
    void reset(){for(unsigned i=0;i<9;++i){sequence[i]=0;subframe[i]=0;seen[i]=false;}}
    // tid: QoS TID, or 8 for non-QoS data. Returns false for a frame to drop.
    bool accept(unsigned tid,uint16_t sequenceControl,bool retry,uint8_t amsduInfo,uint8_t macFlags2,bool &samePn) {
        samePn=false;
        if(tid>8)return false;
        const uint8_t index=amsduInfo&AmsduIndex;
        if(index && !(macFlags2&MacFlags2Amsdu))return false;
        if(retry && seen[tid] && sequence[tid]==sequenceControl && subframe[tid]>=index)return false;
        if(seen[tid] && sequence[tid]==sequenceControl && index>subframe[tid])samePn=true;
        sequence[tid]=sequenceControl;subframe[tid]=index;seen[tid]=true;return true;
    }
};

// RX block-ack agreements: mac80211 agg-rx.c ___ieee80211_start_rx_ba_session
// / __ieee80211_stop_rx_ba_session driving iwl_mld_ampdu_rx_start/stop.
// Firmware callbacks: add(tid, ssn, window, baid&) -> Error (Invalid or
// Unsupported means "HW problem": the request is declined, as mac80211 does
// when drv_ampdu_action fails), remove(tid) -> Error.
struct Decision {bool respond=false;uint16_t status=StatusDeclined,window=0,timeout=0;bool amsdu=true,immediate=true;};
template<unsigned Slots> class Agreements {
public:
    Reorder<Slots> reorder;DuplicateFilter duplicates;
    uint32_t started=0,declined=0,stopped=0,timeouts=0,notifications=0;
    // One ADDBA response or DELBA of ours awaits its management TX report;
    // nothing else owns that report (the queue is idle when it is sent).
    bool txPending=false;
    // The peer's maximum window, set from the association before a request.
    uint16_t limit=HtWindow;
    void reset() {reorder.reset();duplicates.reset();started=declined=stopped=timeouts=notifications=0;txPending=false;limit=HtWindow;}
    // An ADDBA request from the associated peer. htPeer: the association
    // negotiated HT (mac80211 requires ht_supported); delayedBa: the peer's HT
    // Delayed Block Ack capability.
    template<class Add,class Remove,class Deliver>
    Error request(const AddbaRequest &r,bool htPeer,bool delayedBa,uint64_t now,Add &&add,Remove &&remove,
                  Deliver &&deliver,Decision &d) {
        d=Decision();d.respond=true;d.timeout=r.timeout;d.immediate=r.immediate;
        if(!htPeer){++declined;return Error::None;}
        // mac80211: a policy the peer cannot use or a window above the HT
        // (HE) maximum is INVALID_QOS_PARAM; window 0 means the maximum.
        // TIDs 8-15 are TSPEC streams this station never sets up.
        const uint16_t maximum=limit<MaxWindow?limit:static_cast<uint16_t>(MaxWindow);
        if((!r.immediate && !delayedBa) || r.window>maximum || r.tid>=8) {
            d.status=StatusInvalidParameters;++declined;return Error::None;
        }
        uint16_t window=r.window?r.window:maximum;
        if(auto *current=reorder.forTid(r.tid)) {
            if(current->token==r.token) {
                // Same dialog token: an update. There is no driver API to
                // change the timeout, so a changed timeout is declined.
                if(current->timeout!=r.timeout){++declined;return Error::None;}
                d.status=StatusSuccess;d.window=current->size;return Error::None;
            }
            // Another request for an active TID first ends the old session.
            const auto result=stop(r.tid,remove,deliver);
            if(result!=Error::None)return result;
        }
        uint8_t baid=Invalid;
        const auto result=add(r.tid,r.ssn,window,baid);
        if(result==Error::Invalid || result==Error::Unsupported){++declined;return Error::None;}
        if(result!=Error::None)return result;
        if(!reorder.start(r.tid,baid,r.ssn,window,r.timeout,now)) {
            // A BAID firmware already maps elsewhere is a firmware contract
            // violation (agg.c:602 WARN_ON); remove what was just allocated.
            const auto removed=remove(r.tid);
            if(removed!=Error::None)return removed;
            ++declined;return Error::None;
        }
        auto &s=reorder.sessions[r.tid];s.token=r.token;s.amsdu=r.amsdu;s.immediate=r.immediate;
        ++started;d.status=StatusSuccess;d.window=window;return Error::None;
    }
    // __ieee80211_stop_rx_ba_session: driver RX_STOP (BAID REMOVE), then the
    // buffered frames are released in order (iwl_mld_free_reorder_buffer via
    // the internal DEL_BA RX queue sync releases everything to the stack).
    template<class Remove,class Deliver> Error stop(uint8_t tid,Remove &&remove,Deliver &&deliver) {
        if(!reorder.forTid(tid))return Error::None;
        const auto result=remove(tid);
        if(result!=Error::None)return result;
        reorder.stop(tid,deliver);++stopped;return Error::None;
    }
};
} }
