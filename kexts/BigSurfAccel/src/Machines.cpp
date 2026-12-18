// Display machine, event machine and GPU task of the headless accelerator (D3.3).
#include "Accel.hpp"
#include <IOKit/graphics/IOFramebuffer.h>

// Family found_framebuffer stores a null factory result unchecked and creates pipe i as
// createDisplayPipe(fb, count). Prepare each head's pipe first, then transfer it through
// createDisplayPipe only for that framebuffer and index. Head 0 must bind; a later head that
// fails or is refused ends the loop, so pipe indices stay dense.
bool BigSurfDisplayMachine::start(IOPCIDevice *)
{
    if (!fAccel || !fAccel->fPresentationTrial) return true;
    if (fFamilyStopped) return false;
    if (getFramebufferCount()) return fAccel->fPresentationReady;
    if (!fAccel->fFramebufferCount) return false;
    for (unsigned i = 0; i < fAccel->fFramebufferCount; ++i) {
        IOFramebuffer *fb = fAccel->fFramebuffers[i];
        OSObject *object = fAccel->IOGraphicsAccelerator2::createDisplayPipe(fb, i);
        BigSurfDisplayPipe *pipe = OSDynamicCast(BigSurfDisplayPipe, object);
        if (!pipe || !pipe->bindFramebuffer(fb, fAccel->getProvider(), fAccel->fPresentationTrace, i)) {
            OSSafeReleaseNULL(object);
            if (!i) return false;
            break;
        }
        fAccel->fPreparedPipes[i] = object;
        IOAccelLegacyDisplayMachine::found_framebuffer(fb);
        bool consumed = !fAccel->fPreparedPipes[i];
        bool bound = getFramebufferCount() == i + 1 && consumed;
        OSSafeReleaseNULL(fAccel->fPreparedPipes[i]);
        if (bound) continue;
        if (i && getFramebufferCount() == i && !consumed) break;   // refused: heads 0..i-1 stay
        // family stop releases entries but does not reset its count
        if (getFramebufferCount()) { IOAccelLegacyDisplayMachine::stop(); fFamilyStopped = true; }
        return false;
    }
    fAccel->fPresentationReady = true;
    // Exported diagnostics only; nothing in the kext reads them back.
    fAccel->setProperty("BigSurfPresentationFramebufferID", fAccel->fFramebuffers[0]->getRegistryEntryID(), 64);
    fAccel->setProperty("BigSurfPresentationReady", kOSBooleanTrue);
    return true;
}

void BigSurfDisplayMachine::stop()
{
    if (fAccel) {
        fAccel->removeProperty("BigSurfPresentationReady");
        fAccel->removeProperty("BigSurfPresentationFramebufferID");
    }
    if (!fFamilyStopped) { IOAccelLegacyDisplayMachine::stop(); fFamilyStopped = true; }
}

void BigSurfDisplayMachine::free()
{
    if (fAccel) {
        fAccel->removeProperty("BigSurfPresentationReady");
        fAccel->removeProperty("BigSurfPresentationFramebufferID");
    }
    IOAccelLegacyDisplayMachine::free();
}

// ICL: stop/start the graphics engine around a mode change, bool result. Nothing to stop headless.
bool BigSurfDisplayMachine::displayModeWillChange() { return true; }
bool BigSurfDisplayMachine::displayModeDidChange() { return true; }

// IOAccelDisplayPipe::init_framebuffer_resource (0x4a59e) backs the framebuffer resource with this
// result and sets isActive only if it is non-null; the family default (IOAccelDisplayMachine, 0xed6c)
// returns null. ICL's IGAccelDisplayPipe::initFramebufferResource (0x77086) wraps the framebuffer's
// system aperture with IOAccelSysMemory::withMemoryDescriptor(accelerator, null, aperture) (0x7732c)
// and returns it retained. The pipe's framebuffer is at +0x98 and the accelerator at +0x88
// (init_framebuffer_resource 0x4a3ee, 0x4a5b4). withMemoryDescriptor retains the descriptor.
IOAccelMemory *BigSurfDisplayPipe::initFramebufferResource(unsigned int, IOAccelResource2 *)
{
    auto *fields = reinterpret_cast<uint8_t *>(this);
    IODeviceMemory *aperture = (*reinterpret_cast<IOFramebuffer **>(fields + 0x98))->getApertureRange(kIOFBSystemAperture);
    if (!aperture) return nullptr;
    IOAccelMemory *memory = IOAccelSysMemory::withMemoryDescriptor(*reinterpret_cast<IOGraphicsAccelerator2 **>(fields + 0x88),
                                                                   nullptr, aperture);
    aperture->release();
    return memory;
}

// Barrier and stamp writes go into GPU command buffers; there is no GPU ring yet, so nothing is written.
void BigSurfEventMachine::writeStamp(int, vendevtCommandRec *, unsigned int) {}
void BigSurfEventMachine::prepareBarrier(vendevtBarrierRec *) {}
bool BigSurfEventMachine::completeBarrier(vendevtBarrierRec *) { return true; }   // ICL returns true
void BigSurfEventMachine::writeBarrierElement(vendevtBarrierRec *, int, unsigned int) {}

// One GPU virtual-address range per task, as WTL NVTask (ICL keeps two). IOAccelTask::init retains it,
// so our reference is dropped after init. The range is bookkeeping only: nothing maps GPU memory yet.
BigSurfTask *BigSurfTask::withAccelerator(IOGraphicsAccelerator2 *accelerator)
{
    BigSurfTask *task = OSTypeAlloc(BigSurfTask);
    IORangeAllocator *range = IORangeAllocator::withRange(1ULL << 40, PAGE_SIZE);
    bool ok = task && range && range->allocateRange(0, 0x100000) && task->init(accelerator, 1, &range);
    OSSafeReleaseNULL(range);
    if (!ok) {
        OSSafeReleaseNULL(task);
    }
    return task;
}
