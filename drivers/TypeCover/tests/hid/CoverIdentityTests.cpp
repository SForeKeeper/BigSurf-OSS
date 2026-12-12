// #628: a different cover attached on a running boot gets devices built from
// its own descriptors; the same cover keeps its devices (#281); no started
// device is ever stopped or terminated (#288).
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/CoverIdentity.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/ChildLifecycle.hpp"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace TypeCover;

static HIDIdentity id(uint16_t product, uint8_t seed) {
    uint8_t descriptor[16];
    for (unsigned i = 0; i < sizeof(descriptor); ++i) descriptor[i] = static_cast<uint8_t>(seed + i);
    return makeIdentity(0x045e, product, 0x0100, descriptor, sizeof(descriptor));
}
// USB product IDs distinguish Type Cover from Flex.
struct Cover { HIDIdentity keyboard, touchpad; bool touchpadAnswers; };
static const Cover typeCover {id(0x09AE, 1), id(0x09AF, 2), true};
static const Cover flex {id(0x0C8B, 3), id(0x0C8D, 4), true};
static const Cover flexNoTouchpad {id(0x0C8B, 3), id(0x0C8D, 4), false}; // #635 empty slice
static const Cover third {id(0x0D00, 5), id(0x0D01, 6), true};

// The SAM side: which cover answers, and a detach after a number of reads.
struct Sam {
    const Cover *attached {nullptr};
    int readsUntilDetach {-1};
    unsigned reads {0};
    HIDIdentity read(bool touchpad) {
        ++reads;
        if (readsUntilDetach == 0) attached = nullptr;
        if (readsUntilDetach > 0) --readsUntilDetach;
        if (!attached || (touchpad && !attached->touchpadAnswers)) return HIDIdentity();
        return touchpad ? attached->touchpad : attached->keyboard;
    }
};

struct Device { HIDIdentity identity; bool attached, started, parked; unsigned stops, detaches; };

// Mirrors SurfaceHIDDriver: active fields, parked sets, reconcileCoverIdentity
// and the touchpad attach that follows it in message().
struct Driver {
    struct Set { int keyboard {-1}; bool keyboard_started {false}; int touchpad {-1}; bool touchpad_started {false}; };
    Sam &sam;
    std::vector<Device> devices;
    Set active;
    ParkedCovers<Set, 2> parked;
    unsigned rebuilds {0}, reuses {0}, unknown {0}, failures {0}, refusals {0};
    explicit Driver(Sam &s) : sam(s) {}

    CoverIdentity identityOf(const Set &set) const {
        CoverIdentity identity;
        if (set.keyboard >= 0 && set.keyboard_started) identity.keyboard = devices[set.keyboard].identity;
        if (set.touchpad >= 0 && set.touchpad_started) identity.touchpad = devices[set.touchpad].identity;
        return identity;
    }
    // SurfaceHIDDevice::attach reads its descriptors; a failed read still leaves it attached.
    bool build(bool touchpad, const HIDIdentity *expected, int &index) {
        devices.push_back(Device {HIDIdentity(), false, false, false, 0, 0});
        index = static_cast<int>(devices.size() - 1);
        int i = index;
        auto attach = [&]() { devices[i].attached = true; devices[i].identity = sam.read(touchpad); return devices[i].identity.known; };
        auto start = [&]() { devices[i].started = true; return true; };
        auto detach = [&]() { if (devices[i].attached) { devices[i].attached = false; ++devices[i].detaches; } };
        if (expected) return createDevice(*expected, attach, [&]() { return devices[i].identity; }, start, detach);
        bool ok = attach() && start();
        if (!ok) detach();
        return ok;
    }
    void start() {
        int k; assert(build(false, nullptr, k));
        active.keyboard = k; active.keyboard_started = true;
        attachTouchpad();
    }
    void attachTouchpad() {
        int t;
        if (build(true, nullptr, t)) { active.touchpad = t; active.touchpad_started = true; }
    }
    void setParked(const Set &set, bool value) {
        if (set.keyboard >= 0) devices[set.keyboard].parked = value;
        if (set.touchpad >= 0) devices[set.touchpad].parked = value;
    }
    bool swap(const unsigned *index, const Set *fresh) {
        Set current = active;
        CoverIdentity currentId = identityOf(current);
        setParked(current, true);
        if (index) parked.exchange(*index, current, currentId);
        else if (!parked.park(current, currentId, *fresh, identityOf(*fresh))) return false;
        setParked(current, false);
        active = current;
        return true;
    }
    IdentityResult reopen() {
        CoverIdentity read;
        read.keyboard = sam.read(false);
        if (read.keyboard.known) read.touchpad = sam.read(true);
        Set fresh;
        IdentityResult result = reconcileCover(identityOf(active), read, parked.identities(), parked.count(),
            parked.kCapacity,
            [&](const HIDIdentity &expected) {
                int k;
                if (!build(false, &expected, k)) return false;
                fresh.keyboard = k; fresh.keyboard_started = true;
                return true;
            },
            [&](unsigned index) { swap(&index, nullptr); },
            [&]() { return swap(nullptr, &fresh); });
        switch (result) {
            case IdentityResult::Rebuilt: ++rebuilds; break;
            case IdentityResult::Reused:  ++reuses; break;
            case IdentityResult::Unknown: ++unknown; break;
            case IdentityResult::Failed:  ++failures; break;
            case IdentityResult::Refused: ++refusals; break;
            case IdentityResult::Same:    break;
        }
        if (!active.touchpad_started) attachTouchpad();
        return result;
    }
    uint16_t keyboardProduct() const { return identityOf(active).keyboard.product; }
    uint16_t touchpadProduct() const { return identityOf(active).touchpad.product; }
    unsigned stops() const { unsigned n = 0; for (const Device &d : devices) n += d.stops; return n; }
    unsigned startedDetaches() const {
        unsigned n = 0;
        for (const Device &d : devices) if (d.started) n += d.detaches;
        return n;
    }
};

int main() {
    // Identity basics.
    assert(!makeIdentity(1, 2, 3, nullptr, 0).known);
    assert(sameIdentity(typeCover.keyboard, id(0x09AE, 1)));
    assert(!sameIdentity(typeCover.keyboard, id(0x09AE, 9))); // same product, other descriptor
    assert(!sameIdentity(HIDIdentity(), HIDIdentity()));
    CoverIdentity a {typeCover.keyboard, typeCover.touchpad}, noPad {typeCover.keyboard, HIDIdentity()};
    assert(sameCover(a, noPad) && sameCover(noPad, a));
    assert(!sameCover(a, CoverIdentity {typeCover.keyboard, flex.touchpad}));
    assert(planIdentity(CoverIdentity(), a, nullptr, 0, 2).action == IdentityAction::Unknown);

    {
        // #281: the same cover detached and reattached keeps its devices.
        Sam sam; sam.attached = &typeCover;
        Driver driver(sam);
        driver.start();
        assert(driver.devices.size() == 2 && driver.keyboardProduct() == 0x09AE && driver.touchpadProduct() == 0x09AF);
        for (int cycle = 0; cycle < 10; ++cycle) assert(driver.reopen() == IdentityResult::Same);
        assert(driver.devices.size() == 2 && driver.parked.count() == 0 && driver.stops() == 0);

        // A detach before the reopen's reads: unknown, nothing changes.
        sam.attached = nullptr;
        assert(driver.reopen() == IdentityResult::Unknown && driver.unknown == 1);
        assert(driver.keyboardProduct() == 0x09AE && driver.devices.size() == 2);

        // Type Cover out, Flex in: devices from the Flex's own descriptors.
        sam.attached = &flex;
        assert(driver.reopen() == IdentityResult::Rebuilt && driver.rebuilds == 1);
        assert(driver.keyboardProduct() == 0x0C8B && driver.touchpadProduct() == 0x0C8D);
        assert(driver.parked.count() == 1);
        assert(driver.devices[0].parked && driver.devices[1].parked && driver.devices[0].started);
        assert(!driver.devices[driver.active.keyboard].parked && !driver.devices[driver.active.touchpad].parked);
        // No started device stopped or detached: nothing was terminated.
        assert(driver.stops() == 0 && driver.startedDetaches() == 0);
        assert(driver.reopen() == IdentityResult::Same);

        // Back to the Type Cover: its parked set returns, nothing is built.
        size_t built = driver.devices.size();
        int flexKeyboard = driver.active.keyboard;
        sam.attached = &typeCover;
        assert(driver.reopen() == IdentityResult::Reused && driver.reuses == 1);
        assert(driver.devices.size() == built && driver.active.keyboard == 0 && driver.active.touchpad == 1);
        assert(driver.keyboardProduct() == 0x09AE && driver.touchpadProduct() == 0x09AF);
        assert(driver.devices[flexKeyboard].parked && !driver.devices[0].parked);

        // The Flex again, with its touchpad answering empty (#635): the keyboard names it.
        sam.attached = &flexNoTouchpad;
        assert(driver.reopen() == IdentityResult::Reused && driver.keyboardProduct() == 0x0C8B);
        assert(driver.devices.size() == built);

        // A third cover with two sets parked: keep the subtree.
        sam.attached = &typeCover;
        assert(driver.reopen() == IdentityResult::Reused);
        sam.attached = &third;
        assert(driver.parked.count() == 1);
        assert(driver.reopen() == IdentityResult::Rebuilt && driver.parked.count() == 2);
        static const Cover fourth {id(0x0E00, 7), id(0x0E01, 8), true};
        sam.attached = &fourth;
        built = driver.devices.size();
        assert(driver.reopen() == IdentityResult::Refused && driver.refusals == 1);
        assert(driver.devices.size() == built && driver.keyboardProduct() == 0x0D00);
        assert(driver.stops() == 0 && driver.startedDetaches() == 0);

        // Stop after IOKit's recursive termination stopped and detached every
        // child: the driver's cleanup releases the parked sets without stopping.
        for (Device &d : driver.devices) d.attached = false;
        unsigned released = 0;
        driver.parked.drain([&](Driver::Set &set) {
            for (int index : {set.keyboard, set.touchpad}) {
                if (index < 0) continue;
                bool started = driver.devices[index].started;
                cleanupChild(started, driver.devices[index].attached,
                    [&]() { ++driver.devices[index].stops; }, [&]() { ++driver.devices[index].detaches; });
                ++released;
            }
        });
        assert(released == 4 && driver.parked.count() == 0 && driver.stops() == 0);
    }
    {
        // A detach during the rebuild, after the identity reads: the new
        // keyboard's own descriptor read fails; it is detached, never started,
        // and the Type Cover's set stays active and unparked.
        Sam sam; sam.attached = &typeCover;
        Driver driver(sam);
        driver.start();
        sam.attached = &flex;
        sam.readsUntilDetach = 2; // keyboard and touchpad identity reads succeed
        assert(driver.reopen() == IdentityResult::Failed && driver.failures == 1);
        const Device &fresh = driver.devices[2];
        assert(!fresh.attached && !fresh.started && fresh.detaches == 1 && fresh.stops == 0);
        assert(driver.active.keyboard == 0 && driver.parked.count() == 0 && !driver.devices[0].parked);
        assert(driver.stops() == 0 && driver.startedDetaches() == 0);

        // A detach between the keyboard and touchpad identity reads.
        sam.attached = &flex;
        sam.readsUntilDetach = 1;
        assert(driver.reopen() == IdentityResult::Failed && driver.active.keyboard == 0);

        // The reattach then rebuilds normally.
        sam.attached = &flex;
        sam.readsUntilDetach = -1;
        assert(driver.reopen() == IdentityResult::Rebuilt);
        assert(driver.keyboardProduct() == 0x0C8B && driver.touchpadProduct() == 0x0C8D);
    }
    {
        // The cover changed between the identity read and the new keyboard's
        // attach: the attach's descriptors are not the ones read; detach it.
        Sam sam; sam.attached = &typeCover;
        Driver driver(sam);
        driver.start();
        sam.attached = &flex;
        CoverIdentity read {sam.read(false), sam.read(true)};
        sam.attached = &third;
        int k;
        assert(!driver.build(false, &read.keyboard, k));
        assert(!driver.devices[k].attached && !driver.devices[k].started && driver.devices[k].detaches == 1);
    }
    {
        // Booted with the Flex, its touchpad absent (#635): the reattach of the
        // same Flex is Same and the touchpad attach is tried again.
        Sam sam; sam.attached = &flexNoTouchpad;
        Driver driver(sam);
        driver.start();
        assert(!driver.active.touchpad_started);
        sam.attached = &flex;
        assert(driver.reopen() == IdentityResult::Same && driver.touchpadProduct() == 0x0C8D);
    }
    std::puts("CoverIdentityTests: pass");
    return 0;
}
