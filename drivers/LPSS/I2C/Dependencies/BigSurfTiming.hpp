#ifndef BIGSURF_TIMING_HPP
#define BIGSURF_TIMING_HPP
#include <stdint.h>
// DesignWare input clock in kHz; round to the nearest cycle before offsets.
inline uint32_t vi2c_scl_hcnt(uint32_t clk, uint32_t high, uint32_t fall) {
    return ((uint64_t)clk * (high + fall) + 500000) / 1000000 - 3;
}
inline uint32_t vi2c_scl_lcnt(uint32_t clk, uint32_t low, uint32_t fall) {
    return ((uint64_t)clk * (low + fall) + 500000) / 1000000 - 1;
}
inline uint32_t bigSurfSdaHold(uint32_t clk, uint32_t ns) {
    return ((uint64_t)clk * ns + 500000) / 1000000;
}
#endif
