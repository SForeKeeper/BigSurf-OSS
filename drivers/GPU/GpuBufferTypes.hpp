// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
class IOMemoryDescriptor;
namespace BigSurfGpu {
class RegisterIo;
struct DisplayRegisterAccess {
    // Borrowed only while this generation is retained by Controller. Kernel
    // display code must serialize access and retire all hardware leases before
    // release; this never exports a BAR or mapping to userspace.
    RegisterIo *io=nullptr;
    uint64_t generation=0;
};
struct BufferHandle { uint64_t id=0, generation=0; };
// Program: initialization may program PAT index 3 = 0x3c (Stage 3).
// Inspect: the #36 K5 probe reads PAT and reports the decision; no PAT write.
enum class PatPolicy : uint8_t { Program, Inspect };
// Scanout PAT decision: Reuse an existing common 0x3c entry, Program index 3
// (it read 0), or Refuse (index 3 holds another firmware value).
enum class PatDecision : uint8_t { None, Reuse, Program, Refuse };
const char *patDecisionName(PatDecision);
struct BufferView {
    // Retained CPU descriptor, never BAR2/MMIO. The descriptor reference and
    // the GPU usage lease are separate: retire usage only after display DMA.
    IOMemoryDescriptor *memory=nullptr;
    uint64_t gpuAddress=0,bytes=0;
};
}
