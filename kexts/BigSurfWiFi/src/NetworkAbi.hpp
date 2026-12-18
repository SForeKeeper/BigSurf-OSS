// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
// Exact x86_64 25G241 KDK DWARF sizes. These checks do not claim that private
// expansion data is accessible; BigSurf does not read or write that storage.
static_assert(sizeof(IOService)==0x88,"25G241 IOService ABI");
static_assert(sizeof(IONetworkController)==0x110,"25G241 IONetworkController ABI");
static_assert(sizeof(IOEthernetController)==0x118,"25G241 IOEthernetController ABI");
static_assert(sizeof(IONetworkInterface)==0x110,"25G241 IONetworkInterface ABI");
static_assert(sizeof(IOEthernetInterface)==0x148,"25G241 IOEthernetInterface ABI");
