// The family watchdog reads the stamp pointer array even for the synchronous CPU-copy path.
#include "Accel.hpp"
#include <IOKit/graphics/IOFramebuffer.h>

bool BigSurfEventMachine::init(IOGraphicsAccelerator2 *accelerator, unsigned int timeout, int stampCount)
{
    // The 25G241 family defaults to one stamp; our config leaves that unchanged. For one stamp the
    // family uses its inline pointer, avoiding its unchecked multi-stamp pointer-array allocation.
    // BigSurfAccel::start allocates fStamps before family start creates this machine.
    if (stampCount != 1) return false;
    if (!IOAccelEventMachineFast2::init(accelerator, timeout, stampCount)) return false;
    void *storage = static_cast<BigSurfAccel *>(accelerator)->fStamps->getBytesNoCopy();
    setStampBaseAddress(static_cast<volatile unsigned int *>(storage));
    return true;
}

void BigSurfAccel::free()
{
    // The family releases the event machine during free; keep its backing alive until that returns.
    IOBufferMemoryDescriptor *stamps = fStamps;
    IOFramebuffer *framebuffers[kMaxHeads];
    const unsigned count = fFramebufferCount;
    for (unsigned i = 0; i < count; ++i) framebuffers[i] = fFramebuffers[i];
    IOGraphicsAccelerator2::free();
    if (stamps) stamps->release();
    for (unsigned i = 0; i < count; ++i) framebuffers[i]->release();
}

