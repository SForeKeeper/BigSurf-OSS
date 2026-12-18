// SPDX-License-Identifier: MIT
// Host stand-in for IOKit/IODeviceTreeSupport.h: the plane BacklightParameters.cpp
// names for /options (IORegistryEntry::fromPath, IOFramebuffer.h).
#pragma once
#include <IOKit/graphics/IOFramebuffer.h>
static const IORegistryPlane *const gIODTPlane = nullptr;
