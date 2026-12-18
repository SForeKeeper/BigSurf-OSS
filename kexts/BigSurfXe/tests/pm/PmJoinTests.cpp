// SPDX-License-Identifier: MIT
// The actual IOKit matching and PM registration paths, with existing and late PCI nubs.
#include <cassert>
#include <cstdint>
#include <cstring>

using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnNoMemory, kIOReturnNotAttached, kIOPMPowerOn };
constexpr int gIOFirstPublishNotification = 1, gIOPowerPlane = 2, THREAD_CALL_PRIORITY_KERNEL = 0;
enum class Event { Step };
struct IOPMPowerState { int fields[12]; };
struct OSDictionary { void release() {} };
struct IONotifier { bool removed = false; void remove() { removed = true; } };
struct IORegistryEntry {
    IORegistryEntry *parent = nullptr;
    IORegistryEntry *getParentEntry(int plane) { assert(plane == gIOPowerPlane); return parent; }
};
struct IOService : IORegistryEntry { virtual ~IOService() = default; };
struct IOPCIDevice : IOService {
    bool gfx = true, connect = true;
    IORegistryEntry connection;
    IORegistryEntry *powerParent = this;
    int rc = 0;
    IOReturn addPowerChild(IOService *child) {
        if (connect) { child->parent = &connection; connection.parent = powerParent; }
        return rc;
    }
};
#define OSDynamicCast(type, obj) dynamic_cast<type *>(obj)
bool pciIsGfx0(IOPCIDevice *d, void *) { return d && d->gfx; }
static bool s0ix, s4, allocateCall = true;
bool PE_parse_boot_argn(const char *key, int *on, unsigned) {
    *on = std::strcmp(key, "bigsurf-s4") == 0 ? s4 : s0ix;
    return *on != 0;
}
bool thread_call_allocate_with_options(void (*)(), void *, int, int) { return allocateCall; }
void logV1(int *, int, Event, int, const char *, void *) {}
void IOSleep(int) { assert(false); }
struct BigSurfXe : IOService {
    struct Glue { int seq = 0; } glue, *glue_ = &glue;
    bool pmS4_ = false, pmS0ix_ = false, pmCall_ = false, pmGfxSeen_ = false, pmJoined_ = false, pmStopping_ = false;
    int pmInFlight_ = 0, init = 0, stops = 0, regRC = 0, changeRC = 0;
    IONotifier *pmMatch_ = nullptr, notifier;
    IOService *existing = nullptr;
    OSDictionary dict;
    bool install = true;
    uint32_t rc = 0;
    const char *state = "";
    OSDictionary *serviceMatching(const char *) { return &dict; }
    void pmWatchGfx();
    static bool pmMatched(void *, void *, IOService *, IONotifier *);
    void pmJoin(IOPCIDevice *);
    void pmJoinResult(const char *, IOReturn);
    void pmLeave();
    static void pmCallFire() {}
    IONotifier *addMatchingNotification(int, OSDictionary *, bool (*cb)(void *, void *, IOService *, IONotifier *), void *target) {
        if (!install) return nullptr;
        if (existing) cb(target, nullptr, existing, &notifier);
        return &notifier;
    }
    void PMinit() { ++init; }
    void PMstop() { ++stops; }
    IOReturn registerPowerDriver(IOService *, IOPMPowerState *, int) { assert(pmJoined_); return regRC; }
    IOReturn changePowerStateTo(int n) { assert(pmJoined_ && n == 1); return changeRC; }
    void setProperty(const char *, uint32_t v, int) { rc = v; }
    void setProperty(const char *, const char *v) { state = v; }
    void expect(const char *v, uint32_t code) { assert(std::strcmp(state, v) == 0 && rc == code); }
};

// ACTUAL_PM_JOIN

int main() {
    BigSurfXe off;
    off.pmWatchGfx();
    assert(!off.pmMatch_ && !off.pmCall_);
    s0ix = true;
    IOPCIDevice other, gfx;
    other.gfx = false;
    BigSurfXe late;
    late.existing = &other;
    late.pmWatchGfx();
    late.expect("waiting-for-gfx0", 0);
    assert(late.init == 0);
    BigSurfXe::pmMatched(&late, nullptr, &gfx, &late.notifier);
    BigSurfXe::pmMatched(&late, nullptr, &gfx, &late.notifier);
    late.expect("joined", 0);
    assert(late.init == 1 && late.pmJoined_);
    late.pmLeave();
    assert(late.notifier.removed && late.stops == 1 && !late.pmJoined_);

    BigSurfXe failed;
    allocateCall = false;
    failed.pmWatchGfx();
    failed.expect("call-allocation-failed", kIOReturnNoMemory);
    allocateCall = true;
    BigSurfXe noMatch;
    noMatch.install = false;
    noMatch.pmWatchGfx();
    noMatch.expect("match-registration-failed", kIOReturnNoMemory);

    s0ix = false;
    s4 = true;
    for (int path = 0; path < 6; ++path) {
        BigSurfXe xe;
        IOPCIDevice pci;
        xe.existing = &pci;
        if (path == 1) pci.rc = -1;
        if (path == 2) pci.connect = false;
        if (path == 3) pci.powerParent = &other;
        if (path == 4) xe.regRC = -2;
        if (path == 5) xe.changeRC = -3;
        xe.pmWatchGfx();
        if (path == 0) xe.expect("joined", 0);
        if (path == 1) xe.expect("gfx0-connection-failed", static_cast<uint32_t>(-1));
        if (path == 2 || path == 3) xe.expect("gfx0-connection-failed", kIOReturnNotAttached);
        if (path == 4) xe.expect("power-driver-registration-failed", static_cast<uint32_t>(-2));
        if (path == 5) xe.expect("power-on-request-failed", static_cast<uint32_t>(-3));
        assert(xe.pmJoined_ == (path == 0));
        xe.pmLeave();
        assert(xe.notifier.removed && xe.stops == 1);
    }
}
