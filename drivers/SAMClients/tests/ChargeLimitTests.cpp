#include "../ChargeLimit.hpp"
#include <assert.h>
#include <stdio.h>
using namespace BigSurfSAM;
int main() {
    uint8_t p[ChargeModeLength] = {0xff, 0xff, 0xff, 0xff, 0xff};
    chargeModePayload(80, p);
    assert(p[0] == ChargeModeUserLimit && p[1] == 80 && p[2] == 0 && p[3] == 0 && p[4] == 0);
    chargeModePayload(50, p);
    assert(p[0] == ChargeModeUserLimit && p[1] == 50 && p[2] == 0);
    chargeModePayload(99, p);
    assert(p[0] == ChargeModeUserLimit && p[1] == 99);
    chargeModePayload(100, p);
    assert(p[0] == ChargeModeAdaptive && p[1] == 0 && p[2] == 0 && p[3] == 0 && p[4] == 0);
    assert(!chargeLimitInRange(49) && chargeLimitInRange(50) && chargeLimitInRange(100) && !chargeLimitInRange(101));
    assert(!chargeLimitInRange(0) && !chargeLimitInRange(UINT64_MAX));

    ChargeLimitState s;
    assert(!s.policyRead && !s.supported && !s.valid);
    s.policyAnswered(0xef);
    assert(s.policyRead && !s.supported && s.policy == 0xef);
    s.policyAnswered(0x10);
    assert(s.supported);
    s.acknowledged(85);
    assert(s.valid && s.limit == 85);
    s.acknowledged(100);
    assert(s.valid && s.limit == 100);
    s.reset();
    assert(!s.valid && s.supported && s.policyRead);
    puts("PASS: charge mode payload, limit range, protection policy bit, acknowledged readout");
    return 0;
}
