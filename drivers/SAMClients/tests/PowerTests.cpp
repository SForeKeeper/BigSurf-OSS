#include "../PowerCore.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfSAM;
int main() {
    Sample s {}; s.presenceValid=s.informationValid=s.statusValid=s.acValid=true;
    s.presence=0x10; s.info.fields[0]=0; s.info.fields[2]=42210; s.info.fields[4]=7600;
    s.info.fields[5]=4000; s.info.fields[7]=90; s.bst={1,10000,21105,8622};
    Power p=power(s); assert(p.valid && p.current==2776 && p.maximum==5553 && p.amperage==-1159 && p.minutes==126 && p.cycles==90);
    s.ac=1; s.bst.state=2; p=power(s); assert(p.charging && p.minutes==126 && p.amperage==1159);
    // Online full/charge-limited batteries need not actively charge. Adapter
    // capability cannot be inferred from this zero charging state.
    s.bst.state=0; s.bst.remaining=s.info.fields[2];
    p=power(s); assert(p.valid && p.external && !p.charging && p.current==p.maximum && p.minutes==-1 && p.amperage==0);
    s.bst.remaining=21105; p=power(s); assert(p.valid && p.external && !p.charging);
    s.bst.state=2;
    s.bst.remaining=50000; p=power(s); assert(p.current==p.maximum && p.minutes==0);
    s.bst.rate=0; assert(power(s).minutes==-1); s.bst.rate=Unknown; assert(power(s).minutes==-1 && power(s).amperage==0);
    // surface_battery: discharging wins when both direction bits are set.
    s.bst.rate=1000; s.bst.state=3; p=power(s); assert(p.valid && !p.charging && p.amperage<0); s.bst.rate=Unknown; s.bst.state=Unknown; assert(!power(s).valid);
    s.bst.state=0x10; assert(!power(s).valid); s.bst.state=8; assert(power(s).valid && !power(s).charging);
    s.bst.state=9; assert(power(s).valid && !power(s).charging);
    s.bst.state=1; s.bst.remaining=1000; assert(power(s).warning); s.bst.state=5; assert(power(s).critical);
    // mWh capacity conversion falls back to present voltage when design_voltage is 0/unknown;
    // only fails when both design_voltage and present_voltage are 0/unknown.
    s.info.fields[4]=0; assert(power(s).valid);
    s.info.fields[4]=Unknown; assert(power(s).valid);
    s.bst.voltage=0; assert(!power(s).valid);
    s.bst.voltage=Unknown; assert(!power(s).valid);
    s.bst.voltage=8622; s.info.fields[0]=1;
    s.info.fields[2]=6000; s.bst.remaining=3000; s.bst.rate=1000; p=power(s); assert(p.valid && p.minutes==180 && p.amperage==-1000 && p.current==3000);
    // One power source: a failed AC read invalidates it; charging requires AC.
    s.acValid=false; s.bst.state=2; assert(!power(s).valid);
    s.acValid=true; s.ac=0; p=power(s); assert(p.valid && !p.external && !p.charging);
    s.ac=1; p=power(s); assert(p.valid && p.charging && !p.full);
    s.bst.state=0; s.bst.remaining=s.info.fields[2]; p=power(s); assert(p.valid && p.full);
    s.bst.remaining=3000; assert(!power(s).full); s.bst.state=1;
    // surface_battery falls back to the design capacity for a 0/unknown last-full.
    s.info.fields[1]=8000; s.info.fields[2]=0; p=power(s); assert(p.valid && p.maximum==8000);
    s.info.fields[2]=Unknown; p=power(s); assert(p.valid && p.maximum==8000); s.info.fields[2]=6000;
    s.statusValid=false; p=power(s); assert(!p.valid && p.current==0 && p.minutes==-1);
    s.presence=0; p=power(s); assert(p.valid && !p.installed && p.maximum==0 && !p.charging);
    s.presenceValid=false; assert(!power(s).valid); s.acValid=false; assert(!power(s).external);
    uint32_t value=0; assert(!capacity(Unknown,1,1,value)); assert(!capacity(1,2,1,value)); assert(!capacity(0xfffffffe,0,1,value));
    assert(fanProfile(1)==2 && fanProfile(2)==1 && fanProfile(3)==3 && fanProfile(4)==4 && fanProfile(5)==0);
    puts("PASS: native mWh/mAh, current direction, time, overflow, unknown, absent, stale, state and profile mapping");
    // Run B: one poll lost BST and PSR while STA and BIX were read.
    Sample good {}; good.presenceValid=good.informationValid=good.statusValid=good.acValid=true;
    good.presence=0x1f; good.ac=1; good.info.fields[0]=1; good.info.fields[2]=5708; good.info.fields[4]=7580;
    good.bst={0,0,4335,8131};
    const uint64_t S=1000000000ULL; uint64_t now=5*S;
    BatteryHold h {}; Sample t=good;
    assert(hold(h,t,now)==0 && h.heldPolls==0); p=power(t); assert(p.valid && p.external && p.current==4335 && p.voltage==8131);
    t=good; t.statusValid=false; t.acValid=false; t.bst={}; t.ac=0; now+=30*S;
    assert(hold(h,t,now)==(HeldStatus|HeldAC) && h.heldPolls==1 && t.statusValid && t.acValid);
    p=power(t); assert(p.valid && p.external && p.current==4335 && p.maximum==5708 && p.voltage==8131);
    // A failed PSR alone keeps ExternalConnected and takes the new BST.
    t=good; t.bst.remaining=4300; t.acValid=false; t.ac=0; now+=30*S;
    assert(hold(h,t,now)==HeldAC && h.heldPolls==2); p=power(t); assert(p.valid && p.external && p.current==4300);
    // #713/#863: the bound is the age of the last good read, not a count. Ten
    // failed refreshes 3 s apart (battery events) all hold; STA keeps the
    // battery installed, so the menu shows no X.
    t=good; now+=30*S; assert(hold(h,t,now)==0); const uint64_t lastGood=now;
    uint64_t since=0;
    for (int i=0; i<10; ++i) {
        t=good; t.presenceValid=t.informationValid=t.statusValid=t.acValid=false; now+=3*S;
        assert(hold(h,t,now,ReadAll,&since)==(HeldPresence|HeldInformation|HeldStatus|HeldAC) && since==lastGood);
        p=power(t); assert(p.valid && p.installed && p.external && p.current==4335);
    }
    // Still held at exactly HoldLimitNs after the last good read, unavailable after it.
    t=good; t.presenceValid=t.statusValid=t.acValid=false; now=lastGood+HoldLimitNs;
    assert(hold(h,t,now)==(HeldPresence|HeldStatus|HeldAC) && power(t).valid);
    t=good; t.presenceValid=t.statusValid=t.acValid=false; now+=1;
    assert(hold(h,t,now,ReadAll,&since)==0 && since==0); p=power(t); assert(!p.valid && !p.installed && !p.external);
    // A field past the bound stays unavailable through refreshes that do not read it.
    t=good; t.presenceValid=t.statusValid=false; now+=S; assert(hold(h,t,now,ReadAC)==0 && !t.statusValid && !power(t).valid);
    // A good poll recovers and a later single failure is held again.
    t=good; now+=S; assert(hold(h,t,now)==0); assert(power(t).valid);
    t=good; t.presenceValid=t.informationValid=t.statusValid=t.acValid=false; now+=S;
    assert(hold(h,t,now)==(HeldPresence|HeldInformation|HeldStatus|HeldAC) && power(t).valid && power(t).current==4335);
    // A field read long ago that never failed is kept by refreshes that do not read it.
    t=good; now+=S; assert(hold(h,t,now)==0);
    t=good; t.informationValid=false; now+=10*HoldLimitNs; assert(hold(h,t,now,ReadBatteryStatus)==0 && t.informationValid && power(t).valid);
    // Never good: unavailable at once.
    BatteryHold fresh0 {}; t=good; t.statusValid=false; assert(hold(fresh0,t,now)==0 && !power(t).valid);
    t=good; t.acValid=false; BatteryHold fresh2 {}; assert(hold(fresh2,t,now)==0 && !power(t).valid);
    // Battery absent publishes absent immediately and drops held battery data.
    t=good; t.presence=0x0f; t.informationValid=t.statusValid=false;
    assert(hold(h,t,now)==0); p=power(t); assert(p.valid && !p.installed && p.current==0);
    t=good; t.informationValid=t.statusValid=false; assert(hold(h,t,now)==0 && !power(t).valid);
    // Transport loss: nothing is held across a reset; the counter survives.
    t=good; hold(h,t,now); const uint32_t polls=h.heldPolls; h.reset(7);
    t=good; t.statusValid=false; assert(hold(h,t,now)==0 && !power(t).valid && h.heldPolls==polls && h.epoch==7);
    // The availability readout counts valid-to-unavailable publishes only.
    Availability shown {}; shown.note(false,1); assert(shown.drops==0);
    shown.note(true,2); shown.note(true,3); shown.note(false,4); shown.note(false,5); shown.note(true,6); shown.note(false,7);
    assert(shown.drops==2 && shown.lastDropNs==7);
    puts("PASS: transient BST/PSR/STA/BIX failures publish held values for HoldLimitNs, recovery, never-good, absent, reset, availability");
}
