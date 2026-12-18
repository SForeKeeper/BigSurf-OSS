// SPDX-License-Identifier: MIT
// #683 H2.2: S4 suspend and resume sequences (PmCore.hpp).
#include "PmCore.hpp"

#include "Core.hpp"

namespace bsxe {

int32_t pmSuspend(PmSeams &s) {
    if (s.gateSuspend(kPmDrainMs) != 0) {
        s.gateResume();
        return -kEBUSY;
    }
    bool recovered = false;
    const int rc = s.xeSuspend(recovered);
    if (rc != 0) {
        if (recovered) s.gateResume();
        return rc;
    }
    s.pciSuspend();
    return 0;
}

int32_t pmResume(PmSeams &s) {
    s.pciResume();
    const int rc = s.xeResume();
    s.gateResume();
    return rc;
}

}  // namespace bsxe
