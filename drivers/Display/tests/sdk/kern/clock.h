#pragma once
#include <stdint.h>
inline void clock_interval_to_absolutetime_interval(uint32_t interval,uint32_t scale,uint64_t *out){*out=uint64_t(interval)*scale;}
inline void absolutetime_to_nanoseconds(uint64_t abs,uint64_t *ns){*ns=abs;}
