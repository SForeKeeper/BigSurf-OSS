// D3.3 (#99): members and own overrides of the headless BigSurfAccel kext, spliced into the classes of
// BigSurfAccelClasses.hpp by BIGSURF_MEMBERS(Class). Only overrides of exported base methods (same
// method key; the audit checks it) and non-virtual helpers: no new virtual.
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include "DrmClientMembers.hpp"
#include "GpuBusy.hpp"

class BigSurfDisplayMachine;
class BigSurfAccel;

#define BIGSURF_MEMBERS(Class) BIGSURF_MEMBERS_##Class

// The accelerator: IOGraphicsAccelerator2::start needs configureDevice, the event machine, the display
// machine and the kernel GPU task; IOAccelDevice2::deviceStart needs the stamp memory.
#define BIGSURF_MEMBERS_BigSurfAccel                                                              \
    using IOGraphicsAccelerator2::newUserClient;                                                  \
    IOReturn newUserClient(task_t task, void *securityID, UInt32 type, IOUserClient **handler) override; \
    bool start(IOService *provider) override;                                                     \
    void stop(IOService *provider) override;                                                      \
    void free() override;                                                                         \
    OSObject *newStatistics() override;   /* #1050: BigSurfStatistics */                           \
    IOBufferMemoryDescriptor *fStamps;                                                            \
    OSObject *newDisplayPipe() override;                                                         \
    OSObject *createDisplayPipe(IOFramebuffer *, unsigned int) override;                         \
    BigSurfDisplayMachine *fMachine = nullptr;                                                   \
    /* heads: IOFBDependentIndex 0..fFramebufferCount-1, dense; pipe i is fFramebuffers[i] */  \
    static constexpr unsigned kMaxHeads = 4;                                                     \
    OSObject *fPreparedPipes[kMaxHeads] = {};                                                    \
    IOFramebuffer *fFramebuffers[kMaxHeads] = {};                                                \
    unsigned fFramebufferCount = 0;                                                              \
    bool fPresentationReady = false;                                                             \
    bool fPresentationTrial = false;                                                             \
    bool fPresentationTrace = false;

#define BIGSURF_MEMBERS_BigSurfDisplayMachine                                                     \
    bool start(IOPCIDevice *provider) override;                                                     \
    void stop() override;                                                                        \
    void free() override;                                                                        \
    bool fFamilyStopped = false;                                                                 \
    BigSurfAccel *fAccel = nullptr;

// #1050 (src/Statistics.cpp). fBusyLock guards fWindow and serializes the readings; fNub is the
// accelerator's provider, retained from init to free.
#define BIGSURF_MEMBERS_BigSurfStatistics                                                         \
    bool init(IOGraphicsAccelerator2 *accelerator) override;                                      \
    void free() override;                                                                         \
    void writePerformanceStats(OSDictionary *stats, bool reset) override;                         \
    IOService *fNub = nullptr;                                                                    \
    IOLock *fBusyLock = nullptr;                                                                  \
    bsxe_busy_window fWindow = {};

#define BIGSURF_MEMBERS_BigSurfTask                                                               \
    static BigSurfTask *withAccelerator(IOGraphicsAccelerator2 *accelerator);

#define BIGSURF_MEMBERS_BigSurfAGDC                                                               \
    bool start(IOService *provider) override;                                                      \
    IOService *fDisplayPCI = nullptr;                                                             \
    IOFramebuffer *fDisplayFramebuffers[4] = {};                                                 \
    unsigned fDisplayCount = 0;                                                                   \
    volatile int fAssociationReported = 0;                                                        \
    void free() override;                                                                         \
    struct AGDCProbe *fProbe = nullptr;   /* #128: unanswered commands; bigsurf-edr-sdp */           \
    IOReturn setEdrSdp(const unsigned long *in, unsigned long inSize);                            \
    IOReturn postGammaCapability(struct BigSurfAGDCExtendedCapability &cap);   /* #604 */

#define BIGSURF_MEMBERS_BigSurfDisplayPipe                                                      \
    IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *transaction) override;             \
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *transaction) override;             \
    void free() override;                                                                         \
    bool bindFramebuffer(IOService *framebuffer, IOService *nub, bool trace, unsigned slot = 0);                                 \
    IOAccelMemory *initFramebufferResource(unsigned int index, IOAccelResource2 *resource) override; \
    void copySwap(IOAccelResource2 *source, IOAccelResource2 *destination);                      \
    struct State;                                                                                \
    State *fState = nullptr;                                                                     \
    IOAccelDisplayPipeTransaction2 *fCompletedCopy = nullptr;
#define BIGSURF_MEMBERS_BigSurfSurface
#define BIGSURF_MEMBERS_BigSurfEventMachine                                                       \
    bool init(IOGraphicsAccelerator2 *accelerator, unsigned int timeout, int stampCount) override;
#define BIGSURF_MEMBERS_BigSurfMemoryMap
#define BIGSURF_MEMBERS_BigSurfResource
#define BIGSURF_MEMBERS_BigSurfSysMemory
#define BIGSURF_MEMBERS_BigSurfVidMemory
#define BIGSURF_MEMBERS_BigSurfGLContext
#define BIGSURF_MEMBERS_BigSurf2DContext
#define BIGSURF_MEMBERS_BigSurfCLContext
#define BIGSURF_MEMBERS_BigSurfVideoContext

// The only gate: D3.4's handshake sets this on the GFX0 nub; the personalities match on it too.
#define BIGSURF_ACCEL_CLAIM_KEY "bigsurfxe-claimed"
