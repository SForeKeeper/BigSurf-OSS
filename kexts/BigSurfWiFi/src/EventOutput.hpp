// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>

namespace bigsurf {
enum class EventOutputResult {Copied,NoSpace,PrepareFailed,WriteFailed,CompleteFailed};
// IOConnectCallStructMethod uses an out-of-line IOMemoryDescriptor when the
// requested capacity exceeds 4096 bytes, even for a small returned event.
// XNU creates it with kIODirectionIn but does not prepare it for the driver.
// Defaults on prepare/complete preserve the descriptor's direction.
template<class Descriptor>
EventOutputResult copyEventToDescriptor(Descriptor &descriptor,const void *event,
                                       size_t length,size_t capacity) {
    if(!event || !length || length>capacity || length>descriptor.getLength())
        return EventOutputResult::NoSpace;
    if(descriptor.prepare()!=0)return EventOutputResult::PrepareFailed;
    const auto copied=descriptor.writeBytes(0,event,length);
    const auto completed=descriptor.complete();
    if(copied!=length)return EventOutputResult::WriteFailed;
    if(completed!=0)return EventOutputResult::CompleteFailed;
    return EventOutputResult::Copied;
}
}
