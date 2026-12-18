#pragma once
#include <stdint.h>
inline uint64_t &mockMachTime(){static uint64_t now=100000000;return now;}
inline uint64_t mach_absolute_time(){return mockMachTime();}
