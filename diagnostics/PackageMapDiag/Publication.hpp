// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

namespace pmd {

// The writer owns only the back buffer. A panic freezes admission and reads a
// committed front buffer; it never waits for a writer stopped on another CPU.
struct Publication {
    // Keep the frozen bit and front index in ONE atomic word. Separate atomics
    // can let a freezer observe an older index while the writer reuses that buffer.
    uint32_t word;
    uint32_t writing;
    uint32_t panicEntered;

    bool beginWrite(unsigned &current, unsigned &next) {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&writing, &expected, 1, false,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return false;
        const uint32_t state = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
        if (state & 2U) {
            __atomic_store_n(&writing, 0, __ATOMIC_SEQ_CST);
            return false;
        }
        current = state & 1U;
        next = current ^ 1U;
        return true;
    }

    void commit(unsigned next) {
        uint32_t expected = next ^ 1U;
        // The CAS fails if freeze set bit 1; it cannot publish past that freeze.
        __atomic_compare_exchange_n(&word, &expected, next, false,
                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        __atomic_store_n(&writing, 0, __ATOMIC_SEQ_CST);
    }

    unsigned freeze() {
        return __atomic_fetch_or(&word, 2U, __ATOMIC_ACQ_REL) & 1U;
    }

    bool isFrozen() const {
        return (__atomic_load_n(&word, __ATOMIC_ACQUIRE) & 2U) != 0;
    }

    bool enterPanic() {
        return __atomic_exchange_n(&panicEntered, 1, __ATOMIC_SEQ_CST) == 0;
    }
};

}
