#include "../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamFraming.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>
int main() {
    // Captured touchpad feature shapes are 2 and 34 bytes. IOHID can offer
    // maximum feature capacity for either report, while fixed SAM users cannot.
    for (size_t actual : {size_t(2), size_t(34)}) {
        assert(BigSurfSAM::responseFits(34, actual, false));
        assert(BigSurfSAM::responseFits(actual, actual, true));
    }
    assert(!BigSurfSAM::responseFits(34, 35, false));
    assert(!BigSurfSAM::responseFits(34, 2, true));
    assert(BigSurfSAM::responseStatus(-42, 0, -7, 34, 2, false) == -42);
    assert(BigSurfSAM::responseStatus(0, 0, -7, 34, 2, false) == 0);
    assert(BigSurfSAM::responseStatus(0, 0, -7, 34, 2, true) == -7);
    assert(BigSurfSAM::responseStatus(0, 0, -7, 2, 34, false) == -7);
    BigSurfSAM::RetryBudget budget;
    assert(budget.take() && budget.take() && budget.take());
    assert(!budget.take() && budget.attempts == 3);
    BigSurfSAM::Decoder decoder;
    const uint8_t invalidCRC[] = {0xaa,0x55,0x40,0,0,0,0,0,0xff,0xff};
    BigSurfSAM::Decoder::Outcome outcome;
    assert(decoder.append(invalidCRC, sizeof(invalidCRC)) == sizeof(invalidCRC));
    assert(decoder.evaluate(outcome) == BigSurfSAM::Decoder::Invalid);
    assert(decoder.crcErrors == 1 && decoder.malformedFrames == 0);
    decoder.reset();
    assert(decoder.crcErrors == 1); // resync/reset preserves lifetime counters
    puts("PASS: feature capacities, exact shapes, original errors, retry/CRC accounting");
}
