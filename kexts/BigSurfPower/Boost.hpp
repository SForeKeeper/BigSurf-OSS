// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include "Engine.hpp"
// Frame boost uses atomic accesses because marking a frame can race with the
// close timer, policy tick and per-CPU update.
// Trigger: Link::mark from BigSurfAccel's display transaction and GPU submission. One mark never
// opens the window; a second within 34 ms (two frames at 60 Hz) does. Bound in time: the window
// closes `hold` (default 50 ms, 10..1000) after the last mark, and is treated as closed by everyone
// once the last mark is older than 2 x hold, so a lost close timer leaves at most that long plus one
// tick of boost. Action: while open, in mode balanced, not capped and outside runtime standby, the
// target CPUs get the performance row (the epp0 request); performance mode is unchanged, saver, the
// thermal cap and runtime standby never boost.
namespace bsp { namespace boost {
constexpr uint64_t OpenGapNS = 34000000ULL, DefaultHoldNS = 50000000ULL;
constexpr unsigned MinHoldMs = 10, MaxHoldMs = 1000;
inline bool validHoldMs(unsigned ms) {return ms>=MinHoldMs && ms<=MaxHoldMs;}
enum Kind : uint32_t { Frame = 1, Submit = 2 };

struct Window {
    uint64_t holdNS {DefaultHoldNS};
    uint64_t lastMark {};                 // atomic
    uint32_t open {};                     // atomic, 0 or 1
    uint32_t marks {}, opens {}, closes {}; // atomic counters for the status OID
    int32_t faultCPU {-1};                // atomic: first CPU whose handler write faulted
    uint64_t openTargets {};              // atomic: the CPUs the opening IPIs went to; the close goes there
};
inline uint64_t gap(uint64_t a,uint64_t b) {return a>=b?a-b:b-a;}  // marks from two CPUs may cross

// True = this call opened the window: the caller stores nothing else, sends the PM IPI to every
// target (the current CPU included) and arms the close timer at now + hold.
inline bool mark(Window &w,uint64_t now) {
    __atomic_add_fetch(&w.marks,1,__ATOMIC_RELAXED);
    const uint64_t prev=__atomic_exchange_n(&w.lastMark,now,__ATOMIC_ACQ_REL);
    if (!prev || gap(now,prev)>OpenGapNS || __atomic_load_n(&w.open,__ATOMIC_ACQUIRE)) return false;
    uint32_t closed=0;
    if (!__atomic_compare_exchange_n(&w.open,&closed,1U,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
    __atomic_add_fetch(&w.opens,1,__ATOMIC_RELAXED);
    return true;
}
// Whether the boost is in force now (2.6: not a latch).
inline bool active(const Window &w,uint64_t now) {
    if (!__atomic_load_n(&w.open,__ATOMIC_ACQUIRE)) return false;
    const uint64_t last=__atomic_load_n(&w.lastMark,__ATOMIC_ACQUIRE);
    return now<=last || now-last<=2*w.holdNS;
}
// The close timer and the tick both call this. closed: this call closed the window, the caller
// sends the PM IPIs to the targets. rearmAt != 0: still open, the timer re-arms there. A mark that
// lands between the check and the swap is lost; the next frame (within 34 ms of it) reopens.
struct Expiry { bool closed; uint64_t rearmAt; };
inline Expiry expire(Window &w,uint64_t now) {
    if (!__atomic_load_n(&w.open,__ATOMIC_ACQUIRE)) return {false,0};
    const uint64_t last=__atomic_load_n(&w.lastMark,__ATOMIC_ACQUIRE);
    if (now<last || now-last<w.holdNS) return {false,last+w.holdNS};
    uint32_t one=1;
    if (!__atomic_compare_exchange_n(&w.open,&one,0U,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return {false,0};
    __atomic_add_fetch(&w.closes,1,__ATOMIC_RELAXED);
    return {true,0};
}
// Runtime standby entry closes any open boost window once standbyActive is set so the single-writer
// commit writes engine::StandbyRow (Lowest..Guaranteed, EPP 192) across every CPU.
// Returns true when an open window was closed, forcing a commit even when e.standbyApplied already matches.
inline bool cancel(Window &w) {
    uint32_t one=1;
    if (!__atomic_compare_exchange_n(&w.open,&one,0U,false,__ATOMIC_SEQ_CST,__ATOMIC_ACQUIRE)) return false;
    __atomic_add_fetch(&w.closes,1,__ATOMIC_RELAXED);
    return true;
}

// Targets follow placement: BigSurfSched's Link::interactiveCpus (0 = unknown = all).
inline uint64_t targets(uint8_t interactive,uint64_t present) {
    const uint64_t m=uint64_t(interactive)&present;
    return m?m:present;
}
template<class Send> unsigned sendAll(uint64_t mask,Send send) {
    unsigned n=0;
    for (unsigned i=0;i<MaxCPUs;++i) if (mask>>i&1) {send(i);++n;}
    return n;
}

// What a commit or a handler sees, loaded once: the engine's state and requested mode (e.target:
// a handler that runs before the mode commit applies the requested row early, the commit then finds
// it in place), the cap, the window, and whether runtime standby holds engine::StandbyRow unboosted.
struct Inputs { engine::State state; engine::Mode mode; bool capped, open; uint64_t targets; bool standby {}; };
// The inputs loaded from fields other contexts write (the tick writes state, target and the cap;
// BigSurfSched writes the interactive mask; standbyHoldPower writes standbyActive and standbyTarget),
// each with one atomic load.
inline Inputs inputs(const engine::Engine &e,const Window &w,uint8_t interactive,uint64_t present,uint64_t now,
                     bool standby=false) {
    Inputs in;
    in.state=engine::State(__atomic_load_n(reinterpret_cast<const uint8_t*>(&e.state),__ATOMIC_ACQUIRE));
    in.mode=engine::Mode(__atomic_load_n(reinterpret_cast<const uint8_t*>(&e.target),__ATOMIC_ACQUIRE));
    in.capped=__atomic_load_n(&e.cap.capped,__ATOMIC_ACQUIRE);
    in.open=active(w,now);
    in.targets=targets(interactive,present);
    in.standby=standby || __atomic_load_n(&e.standbyTarget,__ATOMIC_ACQUIRE);
    return in;
}
// Whether opening or closing the window changes any CPU's request: only in balanced, uncapped,
// outside runtime standby, with the engine dynamic. Otherwise no IPI is sent (performance mode,
// saver mode and runtime standby: no IPIs at all); a later mode or cap commit composes with the window's state itself (row() below).
inline bool affects(const Inputs &in) {
    return in.state==engine::State::Dynamic && in.mode==engine::Mode::Balanced && !in.capped && !in.standby;
}
inline bool boosts(const Inputs &in,unsigned i) {
    return in.open && !in.capped && !in.standby && in.mode==engine::Mode::Balanced && (in.targets>>i&1);
}
inline const engine::Row &row(const engine::Engine &e,const Inputs &in,unsigned i,const CPU &c) {
    if (in.standby) return engine::StandbyRow;
    const engine::Mode m=boosts(in,i)?engine::Mode::Performance:in.mode;
    return e.rows.rows[unsigned(m)][engine::cluster(c)];
}
// PM IPI handler on CPU i: recompute from the current inputs, write if it differs from what the
// engine last wrote here. Capabilities as the last commit read them, else the startup read. Budget:
// at most one write, exactly one diagnostic post-read after a successful write, no other MSR reads.
// A write fault is left for the tick (takeFault); observation failure never changes policy.
template<class IO> void handle(engine::PerCPU &p,const CPU &c,IO &io,const engine::Engine &e,const Inputs &in,
                               unsigned i,Window &w) {
    if (in.state!=engine::State::Dynamic) return;
    const uint64_t caps=p.caps?p.caps:c.caps;
    const uint64_t value=engine::compose(row(e,in,i,c),in.capped,c,caps);
    if (!value || value==p.written) return;
    ++p.writes;
    if (!writeRequest(io,value)) {
        int32_t none=-1;
        __atomic_compare_exchange_n(&w.faultCPU,&none,int32_t(i),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        return;
    }
    p.written=value;
    engine::observeAfterWrite(p,c,io);
}
// First thing in the tick: a handler fault stops the engine as a commit fault does (2.6). True =
// the caller runs the static rendezvous.
inline bool takeFault(engine::Engine &e,const Window &w) {
    const int32_t f=__atomic_load_n(&w.faultCPU,__ATOMIC_ACQUIRE);
    if (f<0 || e.state!=engine::State::Dynamic) return false;
    e.faultCPU=f;e.state=engine::State::Static;++e.statics;
    return true;
}
}}
