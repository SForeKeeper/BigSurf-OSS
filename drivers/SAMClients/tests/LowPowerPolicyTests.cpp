#include "../LowPowerPolicy.hpp"
#include <assert.h>
#include <stdio.h>
using BigSurfSAM::LowPowerPolicy;
int main() {
    LowPowerPolicy p;
    assert(p.step(false, true, 4, false) == 0 && !p.owns);
    assert(p.step(true, false, 4, false) == 0 && !p.owns);
    assert(p.step(true, true, 4, false) == 2); p.complete(false);
    assert(!p.owns);
    assert(p.step(true, true, 4, false) == 2); p.complete(true);
    assert(p.owns && p.previous == 4);
    assert(p.step(true, true, 2, false) == 0 && p.owns);
    assert(p.step(false, false, 2, false) == 0 && p.owns);
    assert(p.step(false, true, 2, false) == 4); p.complete(true);
    assert(!p.owns);
    assert(p.step(true, true, 3, false) == 2); p.complete(true);
    assert(p.step(true, true, 1, false) == 0 && !p.owns && p.relinquished);
    assert(p.step(true, true, 1, false) == 0);
    assert(p.step(false, true, 1, false) == 0);
    assert(p.step(true, true, 1, false) == 2); p.complete(true);
    assert(p.step(true, true, 2, true) == 1); p.complete(false);
    assert(p.owns);
    assert(p.step(true, true, 2, true) == 1); p.complete(true);
    assert(!p.owns);
    LowPowerPolicy already;
    assert(already.step(true, true, 2, false) == 0 && !already.owns);
    assert(already.step(false, true, 2, true) == 0);
    puts("PASS: opt-in low-power ownership, unavailable/retry, foreign override, conditional restoration and exit");
}
