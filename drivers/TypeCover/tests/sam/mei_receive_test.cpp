#include "../../BigSurface/BigSurface/BigSurface/SurfaceManagementEngine/MEIReceive.hpp"
#include <cassert>
using BigSurfMEI::receiveFits;
int main(){
    assert(receiveFits(65535,0,65535));
    assert(receiveFits(65535,65534,1));
    assert(receiveFits(65535,65535,0));
    assert(!receiveFits(65535,65534,2));
    assert(!receiveFits(65535,65535,1));
    assert(!receiveFits(65535,65535,65535)); // old UInt16 addition wrapped
    assert(!receiveFits(65535,65536,0));
    assert(!receiveFits(0,0,0));
    assert(!receiveFits(65536,0,1));
    assert(!receiveFits(~0u,0,1));
    assert(!receiveFits(16,1,~0u));
    assert(receiveFits(64,15,2)&&!receiveFits(16,15,2)); // reconnect capacity grows
}
