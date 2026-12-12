#include "../../BigSurface/BigSurface/BigSurface/SurfaceBattery/LegacyBatteryState.hpp"
#include <cassert>
using namespace BigSurfLegacyBattery;
int main(){
    Connection c;
    assert(!c.observe(false,false)&&c.state==Presence::Unknown&&c.informationRequired);
    assert(c.observe(true,false)&&c.state==Presence::Absent);
    assert(!c.observe(true,false));
    assert(!c.observe(true,true)&&c.informationRequired&&c.state==Presence::Present);
    c.informationComplete();assert(!c.informationRequired);
    assert(!c.observe(false,false)&&c.state==Presence::Unknown&&c.informationRequired);
    assert(!c.observe(true,true)&&c.state==Presence::Present&&c.informationRequired);
    c.informationComplete();assert(c.observe(true,false));
    bool present=true;assert(!decodePresence(unknown,present)&&present);
    for(unsigned sta=0;sta<32;sta++) {assert(decodePresence(sta,present));assert(present==bool(sta&16));}
    for(unsigned bits=0;bits<16;bits++) {
        auto expected=bits&1?Direction::Discharging:bits&2?Direction::Charging:Direction::Idle;
        auto atFull=status(bits,100,100);assert(atFull.direction==expected&&atFull.full==(bits==0));
        assert(!status(bits,99,100).full);
        assert(!status(bits,unknown,100).full);
        assert(!status(bits,100,unknown).full);
        assert(!status(bits,100,0).full);
    }
    assert(status(unknown,100,100).direction==Direction::Unknown);
    for(unsigned bit=4;bit<32;bit++) {
        uint32_t flag=uint32_t(1)<<bit;
        assert(status(flag,100,100).direction==Direction::Idle&&!status(flag,100,100).full);
        assert(status(flag|1,100,100).direction==Direction::Discharging&&!status(flag|1,100,100).full);
        assert(status(flag|2,100,100).direction==Direction::Charging&&!status(flag|2,100,100).full);
        assert(status(flag|3,100,100).direction==Direction::Discharging&&!status(flag|3,100,100).full);
    }
    assert(status(0,101,100).full);
    uint32_t rate=77,remaining=88;
    assert(!convertible(1,2,0,true,rate,remaining)&&rate==77&&remaining==88);
    assert(!convertible(1,2,unknown,true,rate,remaining));
    assert(!convertible(1,2,5000001,false,rate,remaining));
    assert(!convertible(unknown,2,10000,true,rate,remaining));
    assert(!convertible(1,unknown,10000,true,rate,remaining));
    assert(!convertible(0xfffffffeU,2,1,true,rate,remaining));
    assert(convertible(0xfffffffeU,20000,10000,true,rate,remaining)&&rate==429496729&&remaining==2000);
}
