#pragma once
#include <IOKit/IOService.h>
namespace bsxe { IOPCIDevice *pciBound(); void clflushRange(const volatile void *va, size_t len); }
