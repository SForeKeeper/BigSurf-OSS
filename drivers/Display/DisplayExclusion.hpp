// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCoreOwner.hpp"
namespace BigSurfDisplay {
// Read-only parts of the native owner's single entry check; the caller makes
// the live core check (DisplayCoreOwner::displayReady) in the same pass.
// Main/pipe DMC handlers must never have been enabled; no running/armed DSB or
// flip queue may mutate display state. Reads only powered banks under the core.
// Does not infer firmware retirement from stable counters or false event IDs.
Status checkUnusedDisplayFirmware(DisplayCoreOwner &);
// No PSR/replay, FBC, DSC/joiner, VRR, CMTG, scaler or foreign use of this port.
// Unlike inherited-route qualification this permits our target DDI/pipe to be
// disabled/reconfigured. It does not authorize a pipe/plane write by itself.
Status checkNativeDisplayIsolation(DisplayCoreOwner &,uint8_t pipe,C10Port);
Status checkPipeInactive(DisplayCoreOwner &,uint8_t pipe);
Status checkPlanesInactive(DisplayCoreOwner &,uint8_t pipe);
}
