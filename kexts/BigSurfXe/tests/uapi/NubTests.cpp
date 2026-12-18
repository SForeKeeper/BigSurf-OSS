// SPDX-License-Identifier: MIT
// Exercise the production nub adapter with observable IOKit and transport fakes.
#include "../core/Check.hpp"
#include "../../glue/xnu/uapi/BigSurfXeDrmNub.hpp"
#include "../../glue/include/bsxe_busy.h"
#include "../../glue/include/bsxe_scanout.h"
#include "../../glue/include/bsxe_surface_fence.h"
#include <libkern/c++/OSSymbol.h>
#include <cstring>
#include <string>
#include <vector>
using bsxe::UapiGateMode;
namespace {
IOPCIDevice gfx;
BigSurfXeDrmNub *live = nullptr;
int refs, destroyed, registrations, terminations, detachments;
bool noPci, failAlloc, failInit, failProperty, failAttach, failStart, claimed, attached;
bool retainOnMatch, closeOnTerminate;
int opens, ioctls, closes, lastMinor, openResult, ioctlResult;
unsigned long lastCommand;
void *lastData;
std::string lastPath;
std::vector<std::string> events;
void reset() {
    CHECK(live == nullptr); refs = destroyed = registrations = terminations = detachments = 0;
    noPci = failAlloc = failInit = failProperty = failAttach = failStart = claimed = attached = false;
    retainOnMatch = closeOnTerminate = false; opens = ioctls = closes = 0;
    openResult = ioctlResult = 0; lastMinor = -1; lastCommand = 0; lastData = nullptr; events.clear();
}
IOReturn invoke(BigSurfXeDrmNub *nub, const char *name, void *a = nullptr, void *b = nullptr,
                void *c = nullptr, void *d = nullptr) {
    OSSymbol symbol(name); return nub->callPlatformFunction(&symbol, false, a, b, c, d);
}
void dropClient() { live->release(); }
}
IOService *testAlloc() { if (failAlloc) return nullptr; live = new BigSurfXeDrmNub; refs = 1; return live; }
bool IOService::init() { return !failInit; }
bool IOService::setProperty(const char *key, bool value) {
    CHECK(std::strcmp(key, "bigsurfxe-claimed") == 0); if (failProperty) return false;
    claimed = value; return true;
}
bool IOService::attach(IOService *provider) { CHECK(provider == &gfx); if (failAttach) return false; attached = true; return true; }
bool IOService::start(IOService *provider) { CHECK(provider == &gfx); return !failStart; }
void IOService::detach(IOService *provider) { CHECK(provider == &gfx); attached = false; ++detachments; }
void IOService::registerService() { CHECK(claimed && attached); ++registrations; events.push_back("register"); if (retainOnMatch) ++refs; }
void IOService::removeProperty(const char *key) { CHECK(std::strcmp(key, "bigsurfxe-claimed") == 0); claimed = false; events.push_back("remove"); }
void IOService::terminate() {
    CHECK(!claimed); ++terminations; events.push_back("terminate");
    if (closeOnTerminate) { int minor = 319; CHECK_EQ(invoke(live, "bsxeDrmClose", &minor), kIOReturnSuccess); dropClient(); }
}
void IOService::release() { CHECK(refs > 0); if (--refs == 0) { ++destroyed; delete live; live = nullptr; } }
namespace bsxe { IOPCIDevice *pciBound() { return noPci ? nullptr : &gfx; } }
int nmx_xnu_uc_open(const char *path, int *minor) { ++opens; lastPath = path; *minor = 319; return openResult; }
int nmx_xnu_uc_ioctl(int minor, unsigned long command, void *data) {
    ++ioctls; lastMinor = minor; lastCommand = command; lastData = data; return ioctlResult;
}
void nmx_xnu_uc_close(int minor) { ++closes; lastMinor = minor; }
int waitArms, waitEnds, fenceResets;
extern "C" int bsxe_surface_wait_arm(BsxeSurfaceWait *w) { ++waitArms; w->state = 0; return 0; }
extern "C" void bsxe_surface_wait_end(void *) { ++waitEnds; }
extern "C" void bsxe_surface_fence_reset(void) { ++fenceResets; }
int lastBoostGate = -1;  // #109 O6: the waitboost enable flag follows the gate
extern "C" void bsxe_boost_gate(int open) { lastBoostGate = open; }
int freqCalls, freqResult, lastLimits = -1;
extern "C" int bsxe_sx_gt_freq(unsigned int gt, int limits, unsigned int *freq) {
    CHECK_EQ(gt, 0u); ++freqCalls; lastLimits = limits;
    for (unsigned i = 0; i < (limits ? 5u : 1u); ++i) freq[i] = 100 * (i + 1);
    return freqResult;
}
int busyCalls, busyResult, lastBusyMinor;   // #1050: the busy-time gate entry
extern "C" int bsxe_uapi_client_busy(int minor, bsxe_busy_reading *reading) {
    ++busyCalls; lastBusyMinor = minor;
    if (!busyResult) { reading->ns[0] = 4200; reading->ns[BSXE_BUSY_CLASSES - 1] = 17; reading->engines[1] = 2; }
    return busyResult;
}
int main() {
    reset(); noPci = true; bsxe::uapiDrmNubApply(UapiGateMode::Open); CHECK(live == nullptr);
    for (int fault = 0; fault < 5; ++fault) {
        reset(); failAlloc = fault == 0; failInit = fault == 1; failProperty = fault == 2;
        failAttach = fault == 3; failStart = fault == 4;
        bsxe::uapiDrmNubApply(UapiGateMode::Open);
        CHECK(live == nullptr); CHECK_EQ(registrations, 0); CHECK_EQ(destroyed, fault == 0 ? 0 : 1);
        CHECK_EQ(detachments, fault == 4 ? 1 : 0);
        bsxe::uapiDrmNubApply(UapiGateMode::Closed); CHECK_EQ(terminations, 0);
    }
    for (auto mode : {UapiGateMode::Closed, UapiGateMode::Revoked, UapiGateMode::Frozen}) {
        reset(); retainOnMatch = true; bsxe::uapiDrmNubApply(UapiGateMode::Open);
        CHECK_EQ(registrations, 1); CHECK(claimed && live); auto *matched = live;
        int minor = 0, err = -1, data = 42; unsigned long cmd = 0x87654321UL;
        openResult = 13; ioctlResult = 25;
        CHECK_EQ(invoke(matched, "bsxeDrmOpen", (void *)"dri/renderD128", &minor, &err), 0);
        CHECK_EQ(opens, 1); CHECK(lastPath == "dri/renderD128"); CHECK_EQ(minor, 319); CHECK_EQ(err, 13);
        CHECK_EQ(invoke(matched, "bsxeDrmIoctl", &minor, &cmd, &data, &err), 0);
        CHECK_EQ(ioctls, 1); CHECK_EQ(lastMinor, 319); CHECK_EQ(lastCommand, cmd); CHECK(lastData == &data); CHECK_EQ(err, 25);
        CHECK_EQ(invoke(matched, "bsxeDrmOpen", nullptr, &minor, &err), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "bsxeDrmIoctl", &minor, &cmd, &data, nullptr), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "bsxeDrmClose"), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "unknown"), kIOReturnUnsupported);
        BsxeSurfaceWait w{}; w.version = BSXE_SURFACE_WAIT_VERSION + 1; waitArms = waitEnds = 0;
        CHECK_EQ(invoke(matched, "bsxeSurfaceWaitArm"), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "bsxeSurfaceWaitArm", &w), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "bsxeSurfaceWaitEnd"), kIOReturnBadArgument);
        CHECK_EQ(waitArms, 0); CHECK_EQ(waitEnds, 0);
        w.version = BSXE_SURFACE_WAIT_VERSION; CHECK_EQ(invoke(matched, "bsxeSurfaceWaitArm", &w), 0); CHECK_EQ(waitArms, 1);
        CHECK_EQ(invoke(matched, "bsxeSurfaceWaitEnd", &w), 0); CHECK_EQ(waitEnds, 1);
        // #100 D4 drag stage 1b: the GT frequency of the primary GT; act only unless limits
        BsxeGtFreq f{}; f.version = 2; freqCalls = 0;
        CHECK_EQ(invoke(matched, "bsxeGtFreq"), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "bsxeGtFreq", &f), kIOReturnBadArgument); CHECK_EQ(freqCalls, 0);
        f.version = BSXE_GT_FREQ_VERSION;
        CHECK_EQ(invoke(matched, "bsxeGtFreq", &f), 0); CHECK_EQ(lastLimits, 0);
        CHECK_EQ(f.act, 100u); CHECK_EQ(f.max, 0u); CHECK_EQ(f.err, 0);
        f.limits = 1; freqResult = -11;
        CHECK_EQ(invoke(matched, "bsxeGtFreq", &f), 0); CHECK_EQ(lastLimits, 1);
        CHECK_EQ(f.min, 200u); CHECK_EQ(f.max, 300u); CHECK_EQ(f.rpe, 400u); CHECK_EQ(f.rp0, 500u); CHECK_EQ(f.err, -11);
        freqResult = -ENODEV; CHECK_EQ(invoke(matched, "bsxeGtFreq", &f), kIOReturnNotReady);
        freqResult = 0; CHECK_EQ(freqCalls, 3);
        // #1050: one open's busy time or the device's; the reading's errno travels in the record
        BsxeClientBusy q{}; q.version = BSXE_CLIENT_BUSY_VERSION + 1; busyCalls = 0;
        CHECK_EQ(invoke(matched, "bsxeClientBusy"), kIOReturnBadArgument);
        CHECK_EQ(invoke(matched, "bsxeClientBusy", &q), kIOReturnBadArgument); CHECK_EQ(busyCalls, 0);
        q.version = BSXE_CLIENT_BUSY_VERSION; q.minor = 319;
        CHECK_EQ(invoke(matched, "bsxeClientBusy", &q), 0); CHECK_EQ(lastBusyMinor, 319);
        CHECK_EQ(q.err, 0); CHECK_EQ(q.reading.ns[0], 4200u); CHECK_EQ(q.reading.ns[BSXE_BUSY_CLASSES - 1], 17u);
        CHECK_EQ(q.reading.engines[1], 2u);
        q.minor = BSXE_CLIENT_BUSY_DEVICE; q.reading.ns[0] = 7; busyResult = ENXIO;
        CHECK_EQ(invoke(matched, "bsxeClientBusy", &q), 0); CHECK_EQ(lastBusyMinor, -1);
        CHECK_EQ(q.err, ENXIO); CHECK_EQ(q.reading.ns[0], 7u);
        busyResult = 0; CHECK_EQ(busyCalls, 2);
        fenceResets = 0;
        bsxe::uapiDrmNubApply(mode); CHECK_EQ(terminations, 1); CHECK(!claimed); CHECK(live == matched);
        CHECK_EQ(fenceResets, 1); CHECK_EQ(lastBoostGate, 0);
        CHECK(events == std::vector<std::string>({"register", "remove", "terminate"}));
        CHECK_EQ(invoke(matched, "bsxeDrmClose", &minor), 0); CHECK_EQ(closes, 1); CHECK_EQ(lastMinor, 319);
        bsxe::uapiDrmNubApply(mode); CHECK_EQ(terminations, 1); dropClient(); CHECK(live == nullptr);
    }
    reset(); retainOnMatch = closeOnTerminate = true; bsxe::uapiDrmNubApply(UapiGateMode::Open);
    bsxe::uapiDrmNubApply(UapiGateMode::Frozen); CHECK_EQ(closes, 1); CHECK_EQ(destroyed, 1); CHECK(live == nullptr);
    bsxe::uapiDrmNubApply(UapiGateMode::Open); CHECK_EQ(registrations, 2); CHECK_EQ(lastBoostGate, 1);
    bsxe::uapiDrmNubApply(UapiGateMode::Closed); CHECK(live == nullptr);
    return finishSuite("uapi-drm-nub");
}
