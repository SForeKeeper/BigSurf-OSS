// SPDX-License-Identifier: BSD-3-Clause
// The kext's own log lines, kept so the registry can show them. On the Surface
// the unified log showed no line of this kext while OpenCore injects it (the
// stage 1 to 3 boots), and the kernel message buffer as dmesg returns it (128 KiB)
// had turned over within a minute of the boot: the lines of a stage's start were
// in neither.
#pragma once
#include <stddef.h>

namespace BigSurfAudio {

// The last kLines lines, oldest first. Plain data: it is allocated zeroed.
struct LogRing {
    static constexpr unsigned kLines = 128, kLineBytes = 320;
    char line[kLines][kLineBytes];
    unsigned added;                   // lines ever added

    // Keeps TEXT without its trailing newline, cut to kLineBytes - 1 bytes.
    void add(const char *text) {
        char *to = line[added % kLines];
        size_t n = 0;
        while (n < kLineBytes - 1 && text[n] && text[n] != '\n') { to[n] = text[n]; ++n; }
        to[n] = 0;
        ++added;
    }
    unsigned count() const { return added < kLines ? added : kLines; }
    unsigned dropped() const { return added - count(); }
    const char *at(unsigned i) const { return line[(added - count() + i) % kLines]; }
};

}  // namespace BigSurfAudio
