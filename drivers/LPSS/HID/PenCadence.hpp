// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace BigSurfPen {
// Contact gaps exclude time spent between strokes. A zero gap is meaningful:
// timestamps can repeat even when a report was delivered.
struct Cadence {
    uint64_t count=0,total=0,maximum=0,zeros=0;
    void add(uint64_t value) {
        ++count;total+=value;
        if(value>maximum)maximum=value;
        if(!value)++zeros;
    }
};
}
