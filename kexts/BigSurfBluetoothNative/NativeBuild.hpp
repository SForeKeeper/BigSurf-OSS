// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>

namespace bigsurfbt {
inline bool hasTargetKernelBuild(const char *version,size_t bound) {
    static constexpr char target[]="root:xnu-12377.161.15.700.19~2/RELEASE_X86_64";
    constexpr size_t targetLength=sizeof(target)-1;
    if (!version) return false;
    for (size_t offset=0;offset<bound;++offset) {
        if (version[offset]=='\0') return false;
        size_t matched=0;
        while (matched<targetLength && offset+matched<bound &&
            version[offset+matched]!='\0' && version[offset+matched]==target[matched]) ++matched;
        if (matched==targetLength) return true;
    }
    return false;
}
}
