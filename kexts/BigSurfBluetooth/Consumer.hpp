// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "RuntimeCore.hpp"
#include <libkern/c++/OSObject.h>
#include <IOKit/IOReturn.h>
namespace bigsurfbt {
// target is retained while bound and for each invocation. Packet bytes are
// borrowed only until receive returns. Callbacks run outside controller locks.
// Completion means DMA consumption, never a manufactured controller response.
struct Consumer {
    OSObject *target=nullptr;
    bool (*receive)(OSObject *,uint64_t,PacketType,const uint8_t *,size_t)=nullptr;
    void (*complete)(OSObject *,uint64_t,uint64_t,IOReturn)=nullptr;
    void (*stateChanged)(OSObject *,const Status &)=nullptr;
};
}
