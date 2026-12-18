// Memory map, resource and memory classes of the headless accelerator (D3.3). There is no GPU page
// table and no VRAM: system memory is wired by the family, there are no PTEs to write.
#include "Accel.hpp"

// 25G241 IOAccelResource2::prepare (0x26ffd) prepares every mapping: IOAccelMemoryMap::prepare
// (0x52754, cold 0x57a33) wires the IOAccelSysMemory (IOAccelMemory::prepare) and then commit_pte
// (0x527d0) asks this slot (0x527fc). false unwires it again and prepare fails with "failed to wire
// down system mapping" (0x27266), which fails every surface_flush. ICL writes its GTT here
// (IGMemoryManager::commitIntoPageTableForTask) and returns true; with no GPU page table there is
// nothing to write, so the commit succeeds.
bool BigSurfMemoryMap::commitIntoGPUPageTable() { return true; }
bool BigSurfMemoryMap::releaseFromGPUPageTable() { return true; }   // nothing was committed
bool BigSurfMemoryMap::updateGPUPageTable() { return false; }

void BigSurfResource::rebuildPagingBuffer() {}

// ICL IGAccelResource::getLevelOffset (0x6b614) stores the pitch initSurfaceBuffer recorded (+0xb8,
// else +0xc0) and returns pitch * y + x of the level. IOAccelResource2::lockForCPUAccess (0x26783)
// passes this pitch to the locking task as its row bytes. Our resources are one linear level, offset 0.
uint64_t BigSurfResource::getLevelOffset(unsigned char, unsigned char, int *pitch)
{
    if (pitch) {
        auto *fields = reinterpret_cast<const uint8_t *>(this);
        uint64_t bytes = *reinterpret_cast<const uint64_t *>(fields + 0xb8);
        *pitch = static_cast<int>(bytes ? bytes : *reinterpret_cast<const uint64_t *>(fields + 0xc0));
    }
    return 0;
}

uint64_t BigSurfResource::getBackingLevelOffset(unsigned char, unsigned char, int *pitch)
{
    if (pitch) {
        *pitch = 0;
    }
    return 0;
}

// IOAccelResource2::newResourceWithIOSurfaceDeviceCache (0x22893) asks this for an IOSurface resource
// (type 0xc0) after storing its system memory's length at +0xd0, and passes +0xc8 and +0xb8. ICL
// (IGAccelResource 0x6a8ca) writes the page-rounded byte size of all planes to the first and its
// layout value to the second; WTLIntelGfx NVResource writes the memory's size and 1. A zero size
// leaves the resource with nothing to map, so every display-pipe transaction's prepare fails with
// kIOReturnNoResources (IOAccelDisplayPipeTransaction2::prepare 0x4afd9). Our memory is the
// IOSurface's own pages: report their size, and 1 as WTL does.
void BigSurfResource::calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *first, unsigned long long *second)
{
    const uint64_t length = *reinterpret_cast<const uint64_t *>(reinterpret_cast<const uint8_t *>(this) + 0xd0);
    if (first) {
        *first = (length + PAGE_MASK) & ~uint64_t(PAGE_MASK);
    }
    if (second) {
        *second = 1;
    }
}

bool BigSurfResource::addToAperture() { return false; }   // ICL's refusal is false too
void BigSurfResource::removeFromAperture() {}

void *BigSurfResource::getApertureMemoryDescriptor(unsigned long long *length)
{
    if (length) {
        *length = 0;
    }
    return nullptr;
}

// 25G241 IOAccelResource2::pageoff(event, b, out, unsigned long long) is `jmp *0x1c0(vtable)`: the
// 3-argument pageoff of the object, the 4th argument dropped. Same here (a virtual call, so it reaches
// our trampoline into the private base implementation).
void BigSurfResource::pageoff(IOAccelEvent *event, bool force, bool *out, unsigned long long)
{
    pageoff(event, force, out);
}

// Unused while newVidMemory returns null (as ICL's does); kept refusing for completeness.
uint64_t BigSurfVidMemory::getPhysicalSegment(unsigned long long, unsigned long long *length)
{
    if (length) {
        *length = 0;
    }
    return 0;
}

bool BigSurfVidMemory::allocPhysical() { return false; }
void BigSurfVidMemory::deallocPhysical() {}
