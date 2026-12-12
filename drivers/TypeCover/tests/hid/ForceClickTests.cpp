#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/ForceClick.hpp"
#include <cassert>
int main() {
    TypeCover::ForceClick f;
    auto step = [&](bool b, unsigned n, int v) { return f.update(b,n,7,true,v,100,1100,65,true); };
    assert(!step(false,1,100));
    assert(!step(true,1,400));
    assert(!step(true,1,500));
    assert(!step(true,1,749));
    assert(step(true,1,750));
    assert(step(true,1,500));
    assert(!step(true,2,900));
    assert(!step(true,1,500));
    assert(!step(true,1,900));
    assert(!step(false,0,100));
    assert(!step(true,1,900));
    assert(!step(true,1,900));
    assert(!step(true,1,500));
    assert(step(true,1,900));
    assert(!f.update(true,1,7,false,0,0,0,65,true));
    assert(!step(false,0,100));
    assert(!step(true,2,400));
    assert(!step(true,1,900));
    assert(!step(false,0,100));
    assert(!step(true,1,400));
    assert(!f.update(true,1,8,true,900,100,1100,65,true));
}
