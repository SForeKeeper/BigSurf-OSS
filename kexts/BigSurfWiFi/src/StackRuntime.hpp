// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
namespace StackRuntime {
// The pinned stack's mbuf/timeout ABI contains process-wide globals. Until it is
// refactored per instance, a second controller must fail before stack attach.
bool bind(IOService *,IOWorkLoop *,IOCommandGate *);
void drain(IOService *); // caller holds the bound command gate
void unbind(IOService *); // after all net80211/transport callbacks are detached
bool idle();
}
