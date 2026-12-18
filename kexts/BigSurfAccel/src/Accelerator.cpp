// BigSurfAccel : IOGraphicsAccelerator2, headless (D3.3).
//
// 25G241 IOGraphicsAccelerator2::start(provider), read from the KDK disassembly: IOAccelerator::start;
// provider = OSDynamicCast(IOService, provider) (no IOPCIDevice cast) -> configureDevice(provider) must
// return true; populateAccelConfig after initializeConfigStructure; createEventMachine (newEventMachine,
// then the family's init) and newDisplayMachine must be non-null; newStatistics; createKernelGPUTask must
// be non-null; only then, and only if the provider is an IOPCIDevice, setMemoryEnable(true) and
// setBusMasterEnable(true). It does not call registerService. On failure it calls stop() itself.
#include "Accel.hpp"
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <pexpert/pexpert.h>

namespace {
constexpr vm_size_t kStampBytes = 16384;   // WTL NVAccel's size; ICL hands out an IGMappedBuffer
}

bool BigSurfAccel::start(IOService *provider)
{
    int presentation = 0;
    fPresentationTrial = PE_parse_boot_argn("bigsurf-present", &presentation, sizeof(presentation)) && presentation == 1;
    int trace = 0;
    fPresentationTrace = fPresentationTrial && PE_parse_boot_argn("bigsurf-present-trace", &trace, sizeof(trace)) && trace == 1;
    if (!bsaccelClaimed(provider)) {
        BSACCEL_LOG("provider is not claimed (%s absent): not starting", BIGSURF_ACCEL_CLAIM_KEY);
        return false;
    }
    if (!fStamps) {
        fStamps = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut | kIOMemoryKernelUserShared,
                                                        kStampBytes, PAGE_SIZE);
        if (!fStamps) {
            return false;
        }
        bzero(fStamps->getBytesNoCopy(), kStampBytes);
    }
    // The heads: every framebuffer under our PCI device, by IOFBDependentIndex (absent = 0, as one head
    // publishes it), dense from 0, at most kMaxHeads. Used by the display machine, pipes, DRM admission
    // and AGDC; released in free. Two at one index (ambiguous) or none at 0 leave none (headless).
    IOService *pci = provider->getProvider();
    while (pci && !OSDynamicCast(IOPCIDevice, pci)) pci = pci->getProvider();
    OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
    OSIterator *it = pci && match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    IOFramebuffer *found[kMaxHeads] = {};
    bool ambiguous = false;
    while (OSObject *entry = it ? it->getNextObject() : nullptr) {
        IOFramebuffer *candidate = OSDynamicCast(IOFramebuffer, entry);
        if (!candidate || candidate->isInactive() || candidate->getProvider() != pci) continue;
        OSNumber *number = OSDynamicCast(OSNumber, candidate->getProperty("IOFBDependentIndex"));
        const uint64_t index = number ? number->unsigned64BitValue() : 0;
        if (index >= kMaxHeads) continue;
        if (found[index]) ambiguous = true;
        found[index] = candidate;
    }
    for (unsigned i = 0; !ambiguous && i < kMaxHeads && found[i]; ++i) {
        found[i]->retain();
        fFramebuffers[fFramebufferCount++] = found[i];
    }
    OSSafeReleaseNULL(it);
    if (!IOGraphicsAccelerator2::start(provider)) {
        BSACCEL_LOG("IOGraphicsAccelerator2::start failed");
        return false;
    }
    // The claimed nub exists only while the UAPI gate is open. Publish the name last,
    // after the family has started and the headless device is ready for discovery.
    // IOGLBundleName (#950): OpenGL.framework loads /System/Library/Extensions/<name>.bundle for
    // each IOAccelerator that names one; without it CGL has only Apple's software renderer.
    // AppleMetalOpenGLRenderer is Apple's GL 4.1 over Metal (the key AGXAccelerator publishes);
    // it takes the MTLCopyAllDevices entry whose registryID is this service, our plugin device.
    if (!setProperty("BigSurfAccelHeadless", kOSBooleanTrue) ||
        !setProperty("MetalPluginClassName", "BigSurfMTLDevice") ||
        !setProperty("MetalPluginName", "../../../Library/GPUBundles/BigSurfMTLDriver") ||
        !setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer")) {
        removeProperty("IOGLBundleName");
        removeProperty("MetalPluginName");
        removeProperty("MetalPluginClassName");
        IOGraphicsAccelerator2::stop(provider);
        return false;
    }
    registerService();
    BSACCEL_LOG("started headless on %s", provider->getName());
    return true;
}

void BigSurfAccel::stop(IOService *provider)
{
    fPresentationReady = false;
    removeProperty("BigSurfPresentationReady");
    removeProperty("IOGLBundleName");
    removeProperty("MetalPluginName");
    removeProperty("MetalPluginClassName");
    IOGraphicsAccelerator2::stop(provider);
}

// The family passes OSDynamicCast(IOService, provider) here; nothing PCI-specific may be assumed.
// ICL keeps the device and reads its GPU info; headless, there is nothing to configure.
bool BigSurfAccel::configureDevice(IOPCIDevice *device)
{
    return device != nullptr;
}

void BigSurfAccel::teardownDevice(IOPCIDevice *)
{
}

// initializeConfigStructure has filled the family defaults. ICL's IntelAccelerator::populateAccelConfig
// ORs 0x4f240140 into the flags word at +8 (0x23f8d). Bit 21 is unified memory:
// IOAccelResource2::allocMemory (0x2393f) backs a resource with IOAccelSysMemory only when it is set
// and otherwise asks createVidMemory, which has nothing to give (newVidMemory is null, as in ICL).
// Headless has no VRAM and no GPU page tables, so this is the only flag we declare.
// ICL also sets the byte at +0x47 (0x240a6). IOGraphicsAccelerator2::newUserClient opens a type-4
// IOAccelDisplayPipeUserClient2 only when it is set (accelerator+0xccf, 0x3e254); without it
// IOAccelDisplayPipeCreate fails and IOPresentment reports "Unable to create IOAccelDisplayPipe".
// +0xc is published as the accelerator's AccelCaps (IOGraphicsAccelerator2::start, 0x3bdc2); ICL writes 0xb
// (0x23fd2). CoreDisplay's get_acceleration_flags turns AccelCaps bit 0 into the display device's
// accelerated flag (update_gl_acceleration); without it each display is "unsuitable for gl" and SkyLight
// renders display-sleep screenshots with its software compositor, whose parallel CA renders assert in
// CA::OGL::Context::push_surface on the lock screen's flattened layers (#107).
void BigSurfAccel::populateAccelConfig(IOAccelConfig *config)
{
    auto *bytes = reinterpret_cast<uint8_t *>(config);
    *reinterpret_cast<uint32_t *>(bytes + 8) |= 0x200000;
    *reinterpret_cast<uint32_t *>(bytes + 0xc) = 0xb;
    bytes[0x47] = 1;
    // found_framebuffer refuses a framebuffer once the machine holds config+0x28 of them (accelerator+0xcb0,
    // 0xe03a-0xe047); initializeConfigStructure sets 1 (0x3a39f), ICL writes 4 (0x24059). One head keeps 1.
    if (fFramebufferCount > 1) *reinterpret_cast<uint32_t *>(bytes + 0x28) = fFramebufferCount;
}

IOMemoryDescriptor *BigSurfAccel::getStampMemory(unsigned int *out)
{
    if (out) {
        *out = 0;   // ICL stores 0 here as well
    }
    return fStamps;
}

// Factories return allocated, uninitialised objects (ICL: Class::metaClass->alloc()); the family inits
// them. ICL returns null for video contexts and video memory; so do we.
OSObject *BigSurfAccel::newEventMachine() { return OSTypeAlloc(BigSurfEventMachine); }
OSObject *BigSurfAccel::newDisplayMachine() {
    fMachine = OSTypeAlloc(BigSurfDisplayMachine);
    if (fMachine) fMachine->fAccel = this;
    return fMachine;
}
OSObject *BigSurfAccel::newDisplayPipe() { return OSTypeAlloc(BigSurfDisplayPipe); }
OSObject *BigSurfAccel::createDisplayPipe(IOFramebuffer *fb, unsigned int index) {
    if (index >= fFramebufferCount || fb != fFramebuffers[index]) return nullptr;
    OSObject *pipe = fPreparedPipes[index];
    fPreparedPipes[index] = nullptr;
    return pipe;
}
OSObject *BigSurfAccel::newGLContext() { return OSTypeAlloc(BigSurfGLContext); }
OSObject *BigSurfAccel::newCLContext() { return OSTypeAlloc(BigSurfCLContext); }
OSObject *BigSurfAccel::new2DContext() { return OSTypeAlloc(BigSurf2DContext); }
OSObject *BigSurfAccel::newVideoContext() { return nullptr; }
OSObject *BigSurfAccel::newSurface() { return OSTypeAlloc(BigSurfSurface); }
OSObject *BigSurfAccel::newSysMemory() { return OSTypeAlloc(BigSurfSysMemory); }
OSObject *BigSurfAccel::newVidMemory() { return nullptr; }
OSObject *BigSurfAccel::newResource() { return OSTypeAlloc(BigSurfResource); }
OSObject *BigSurfAccel::newMemoryMap() { return OSTypeAlloc(BigSurfMemoryMap); }

// GPU tasks are initialised objects (ICL: IGAccelTask::withOptions).
OSObject *BigSurfAccel::createKernelGPUTask() { return BigSurfTask::withAccelerator(this); }
OSObject *BigSurfAccel::createUserGPUTask() { return BigSurfTask::withAccelerator(this); }
