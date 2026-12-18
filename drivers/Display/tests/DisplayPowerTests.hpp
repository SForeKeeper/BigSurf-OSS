// SPDX-License-Identifier: MIT
// #119: display power under xe display. BigSurfIntelFramebuffer against the
// family's power calls (sdk IOFramebuffer.h: familyPower is checkPowerWork's
// 'pwrs', the base re-dispatches it as 'powr') and the KMS bridge double.
// One journal (mockPowerJournal) holds every PM call, framebuffer event, base
// power attribute and bridge power op in order.
// Included by FramebufferTests.cpp after KmsHeadTests.hpp (Slot0, KmsDouble).
namespace {
using Journal = std::vector<std::string>;
Journal takeJournal() { Journal j; j.swap(mockPowerJournal()); return j; }
const Journal offEvents{"event 7", "event 5"}, onEvents{"event 6", "event 8"};
// Slot 0 started before the KMS bridge binds.
struct Unbound {
    Surface s; KmsDouble d; BigSurfIntelFramebuffer fb;
    Unbound() {
        withLargeRamBlock(s); withPanel(s); panelSink(d);
        d.current = 0; d.width = 2880; d.height = 1920;
        CHECK(fb.start(&s.gfx));
    }
    IOReturn bind() { return fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr); }
    IOReturn unbind() { return fb.callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr); }
    void end() { fb.stop(&s.gfx); fb.free(); }
};
// #479, #485: slot 0 with the panel's backlight (300 of 937) and its handler serving an AppleBacklightDisplay.
// dsyp() is AppleBacklightDisplay::updatePowerParam's write (IOBacklightDisplay.cpp:829-874): 0 at display power
// 0 and 1 and while the lid is closed, 1 at the dim state, 2 otherwise. The journal holds bridge backlight sets
// ("backlight <level>") and power ops in order.
struct Lit : Slot0 {
    BacklightDisplay display; BigSurfBacklight *handler = nullptr;
    Lit() : Slot0(0) {
        handler = backlightChild(fb); CHECK(handler != nullptr);
        handler->retain();
        CHECK(handler->setDisplay(&display) && fb.enableController() == kIOReturnSuccess);
        takeJournal();
    }
    bool dsyp(uint32_t value) {
        return handler->doIntegerSet(dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey)),
                                     gIODisplayPowerStateKey, value);
    }
    bool brightness(uint32_t value) {
        return handler->doIntegerSet(dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey)),
                                     gIODisplayBrightnessKey, value);
    }
    long long shown() { return brightnessOf(display).value; }
    std::string power() { return handler->string("BigSurfBacklightPower"); }
    void finish() { end(); handler->release(); }
};
}
static void displayPowerTests() {
    test("power.states_registered_once_under_xe_display", [] {
        Slot0 a; takeJournal();
        CHECK(a.fb.enableController() == kIOReturnSuccess);
        CHECK(takeJournal() == (Journal{"register 3", "clamp", "request 1"}));
        const auto &st = a.fb.pm().states;
        CHECK(st.size() == 3);
        CHECK(st[0].capabilityFlags == kIOPMPreventSystemSleep && !st[0].outputPowerCharacter && !st[0].inputPowerRequirement);
        CHECK(st[1].capabilityFlags == kIOPMPreventSystemSleep && !st[1].outputPowerCharacter &&
              st[1].inputPowerRequirement == IOPMPowerOn);
        CHECK(st[2].capabilityFlags == (IOPMDeviceUsable | kIOPMPreventSystemSleep) &&
              st[2].outputPowerCharacter == IOPMPowerOn && st[2].inputPowerRequirement == IOPMPowerOn);
        // A WindowServer restart opens again: no second registration.
        CHECK(a.fb.enableController() == kIOReturnSuccess && takeJournal().empty());
        a.end();
        // A refused enableController registers nothing.
        Slot0 b; takeJournal();
        IOFramebuffer other; const auto saved = mockRegistry(); mockRegistry() = {&b.fb, &other};
        CHECK(b.fb.enableController() == kIOReturnNotReady && takeJournal().empty() && b.fb.pm().states.empty());
        mockRegistry() = saved;
        b.end();
    });
    test("power.domain_state_answers", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess);
        CHECK(a.fb.maxCapabilityForDomainState(IOPMPowerOn) == 2 && a.fb.maxCapabilityForDomainState(0) == 0);
        CHECK(a.fb.initialPowerStateForDomainState(IOPMPowerOn) == 2 && a.fb.initialPowerStateForDomainState(0) == 0);
        a.fb.pm().current = 1;
        CHECK(a.fb.powerStateForDomainState(IOPMPowerOn) == 1 && a.fb.powerStateForDomainState(0) == 0);
        a.end();
    });
    test("power.floor_follows_the_bind", [] {
        Unbound u; takeJournal();
        CHECK(u.fb.enableController() == kIOReturnSuccess && takeJournal() == (Journal{"register 3", "clamp", "request 2"}));
        CHECK(u.bind() == kIOReturnSuccess && u.d.bound && takeJournal() == Journal{"request 1"});
        CHECK(u.unbind() == kIOReturnSuccess && !u.d.bound && takeJournal() == (Journal{"unbind", "request 2"}));
        u.d.supported = false; // a refused KMS bind leaves the floor at 2
        CHECK(u.bind() == kIOReturnUnsupported && !u.d.bound && takeJournal().empty());
        u.d.supported = true;
        CHECK(u.bind() == kIOReturnSuccess && takeJournal() == Journal{"request 1"});
        u.end();
        CHECK(takeJournal() == (Journal{"unbind", "request 2"})); // stop unbinds
        // Without the registration a bind makes no PM call.
        Unbound v; takeJournal();
        CHECK(v.bind() == kIOReturnSuccess && v.d.bound && takeJournal().empty());
        v.end();
    });
    test("power.unbound_changes_nothing", [] {
        Unbound u; CHECK(u.fb.enableController() == kIOReturnSuccess); takeJournal();
        u.fb.familyPower(1); u.fb.familyPower(0); u.fb.familyPower(2);
        Journal want{"will 1"}; want.insert(want.end(), offEvents.begin(), offEvents.end());
        want.insert(want.end(), {"did 1", "will 0", "did 0", "will 2"});
        want.insert(want.end(), onEvents.begin(), onEvents.end()); want.push_back("did 2");
        CHECK(takeJournal() == want && u.d.powers == 0);
        u.end();
    });
    test("power.off_and_on_reach_the_bridge_once", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess); takeJournal();
        a.fb.familyPower(1);
        CHECK(takeJournal() == (Journal{"will 1", "event 7", "power 0", "event 5", "did 1"}) && !a.d.active);
        CHECK(a.fb.string("BigSurfKmsPower") == "off");
        a.fb.familyPower(0); // doze -> sleep: the panel is already off
        CHECK(takeJournal() == (Journal{"will 0", "did 0"}));
        a.fb.familyPower(2);
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "power 1", "event 8", "did 2"}) && a.d.active);
        CHECK(a.fb.string("BigSurfKmsPower") == "on");
        a.fb.familyPower(2); a.fb.familyPower(5); // already on; above 2 acts as 2
        CHECK(takeJournal() == (Journal{"will 2", "did 2", "will 5", "did 5"}) && a.d.powers == 2);
        a.end();
    });
    test("power.failed_off_stays_wanted_on", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess); takeJournal();
        a.d.powerError = -EIO;
        a.fb.familyPower(1);
        CHECK(takeJournal() == (Journal{"will 1", "event 7", "power 0", "event 5", "did 1"}) && a.d.active);
        CHECK(a.fb.string("BigSurfKmsPower") == "off-failed");
        a.d.powerError = 0;
        a.fb.familyPower(2); // the panel stayed lit: no op
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "event 8", "did 2"}) && a.d.powers == 1);
        a.end();
    });
    test("power.failed_wake_is_retried_by_the_next_cycle", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess);
        a.fb.familyPower(1); takeJournal();
        a.d.powerError = -EIO;
        a.fb.familyPower(2); // no retry in place (decision 5)
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "power 1", "event 8", "did 2"}) && !a.d.active);
        CHECK(a.fb.string("BigSurfKmsPower") == "wake-failed");
        a.d.powerError = 0;
        a.fb.familyPower(1); a.fb.familyPower(2);
        CHECK(takeJournal() == (Journal{"will 1", "event 7", "power 0", "event 5", "did 1",
                                        "will 2", "event 6", "power 1", "event 8", "did 2"}) && a.d.active);
        a.end();
    });
    test("power.bind_starts_lit_and_unbind_lights_first", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess);
        a.fb.familyPower(1); takeJournal();
        CHECK(a.fb.callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        CHECK(takeJournal() == (Journal{"power 1", "unbind", "request 2"}) && a.d.active);
        // A new bind lights the head: the wake that follows has nothing to do.
        CHECK(a.fb.callPlatformFunction(&bindSymbol(), false, &a.d, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        a.fb.familyPower(2);
        CHECK(takeJournal() == (Journal{"request 1", "will 2", "event 6", "event 8", "did 2"}));
        a.end();
    });
    test("power.mode_set_and_flip_while_off", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess);
        FlipDone armed; auto first = flipTo(0x8000000, armed);
        CHECK(a.flip(first) == kIOReturnSuccess && armed.calls == 0);
        a.fb.familyPower(1); // the off is a blocking commit: the armed flip completes, once
        CHECK(armed.calls == 1 && !a.d.active); takeJournal();
        const unsigned flips = a.d.flips, modes = a.d.setModes;
        FlipDone refused; auto r = flipTo(0x8000000, refused);
        CHECK(a.flip(r) != kIOReturnSuccess && a.d.flips == flips + 1 && refused.calls == 0);
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == kIOReturnSuccess && a.d.setModes == modes + 1);
        CHECK(takeJournal().empty() && !a.d.active); // neither lit the panel
        a.fb.familyPower(2);
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "power 1", "event 8", "did 2"}) && a.d.active);
        a.end();
    });
    test("power.waits_for_a_mode_set_in_flight", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess); takeJournal();
        std::mutex m; std::condition_variable cv; bool entered = false, go = false, queued = false;
        unsigned powersInSetMode = 99;
        a.d.duringSetMode = [&] {
            std::unique_lock<std::mutex> lock(m); entered = true; cv.notify_all();
            cv.wait(lock, [&] { return go; });
            powersInSetMode = a.d.powers;
        };
        std::thread mode([&] { a.fb.setDisplayMode(idOf(a.d, 1), 0); });
        { std::unique_lock<std::mutex> lock(m); cv.wait(lock, [&] { return entered; }); }
        mockBeforeWorkloopAction() = [&](void *op) {
            if (op == reinterpret_cast<void *>(uintptr_t(3))) { std::lock_guard<std::mutex> lock(m); queued = true; cv.notify_all(); }
        };
        std::thread power([&] { a.fb.familyPower(1); });
        { std::unique_lock<std::mutex> lock(m); cv.wait(lock, [&] { return queued; }); }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        { std::lock_guard<std::mutex> lock(m); go = true; } cv.notify_all();
        mode.join(); power.join(); mockBeforeWorkloopAction() = {}; a.d.duringSetMode = {};
        CHECK(powersInSetMode == 0 && a.d.powers == 1 && !a.d.active);
        a.end();
    });
    test("power.one_transition_one_op", [] {
        Slot0 a; CHECK(a.fb.enableController() == kIOReturnSuccess); takeJournal();
        const unsigned snaps = a.d.snapshots, modes = a.d.setModes, flips = a.d.flips, unbinds = a.d.unbinds;
        for (int i = 0; i < 10; ++i) { a.fb.familyPower(1); a.fb.familyPower(2); }
        unsigned ops = 0, events = 0;
        for (const auto &e : takeJournal()) { ops += e.rfind("power ", 0) == 0; events += e.rfind("event ", 0) == 0; }
        CHECK(ops == 20 && a.d.powers == 20 && events == 40);
        CHECK(a.d.snapshots == snaps && a.d.setModes == modes && a.d.flips == flips && a.d.unbinds == unbinds);
        a.end();
    });
    // #107 ext2: an external head (slot 1) under slot 0's rules, without the dark timer or the boot hold.
    test("power.head_states_registered_once", [] {
        Slot1 h; takeJournal();
        CHECK(h.head->enableController() == kIOReturnSuccess);
        CHECK(takeJournal() == (Journal{"register 3", "clamp", "request 1"}) && h.head->pm().states.size() == 3);
        CHECK(h.head->pm().states[2].capabilityFlags == (IOPMDeviceUsable | kIOPMPreventSystemSleep));
        CHECK(h.head->enableController() == kIOReturnSuccess && takeJournal().empty());
        CHECK(h.head->maxCapabilityForDomainState(IOPMPowerOn) == 2 && h.head->powerStateForDomainState(0) == 0);
        CHECK(h.head->setAttributeForConnection(0, kConnectionPower, 0) == kIOReturnUnsupported && h.d.powers == 0);
        h.end();
    });
    test("power.head_off_and_on_keep_the_mode", [] {
        Slot1 h; CHECK(h.head->enableController() == kIOReturnSuccess); takeJournal();
        const unsigned modes = h.d.setModes;
        IODisplayModeID before = 0, after = 0; IOIndex depth = 0;
        CHECK(h.head->getCurrentDisplayMode(&before, &depth) == 0 && before == idOf(h.d, 1));
        h.head->familyPower(1);
        CHECK(takeJournal() == (Journal{"will 1", "event 7", "power 0", "event 5", "did 1"}) && !h.d.active);
        CHECK(h.head->string("BigSurfKmsPower") == "off");
        FlipDone refused; auto r = flipTo(0x8000000, refused);
        CHECK(h.flip(r) != kIOReturnSuccess && refused.calls == 0); // dark: BigSurfAccel copies
        h.head->familyPower(0); // doze -> sleep: already off
        CHECK(takeJournal() == (Journal{"will 0", "did 0"}));
        h.head->familyPower(2);
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "power 1", "event 8", "did 2"}) && h.d.active);
        CHECK(h.head->getCurrentDisplayMode(&after, &depth) == 0 && after == before);
        CHECK(h.d.setModes == modes && h.d.current == 1 && h.d.powers == 2);
        h.end();
    });
    // Both system-sleep opt-ins take 2 -> 0 and wake 0 -> 2 with one bridge power op each way.
    const auto checkSystemSleep = [](const char *argument) {
        Slot0 a; mockBootArgs()[argument] = 1; takeJournal();
        CHECK(a.fb.enableController() == kIOReturnSuccess);
        CHECK(takeJournal() == (Journal{"register 3", "clamp", "request 1"}));
        const auto &st = a.fb.pm().states;
        CHECK(st.size() == 3 && !st[0].capabilityFlags && !st[1].capabilityFlags && st[2].capabilityFlags == IOPMDeviceUsable);
        CHECK(st[1].inputPowerRequirement == IOPMPowerOn && st[2].outputPowerCharacter == IOPMPowerOn);
        a.fb.familyPower(0);
        CHECK(takeJournal() == (Journal{"will 0", "event 7", "power 0", "event 5", "did 0"}) && !a.d.active);
        CHECK(a.fb.string("BigSurfKmsPower") == "off" && a.fb.number("BigSurfPowerState") == 0);
        a.fb.familyPower(2);
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "power 1", "event 8", "did 2"}) && a.d.active);
        CHECK(a.fb.string("BigSurfKmsPower") == "on" && a.fb.number("BigSurfPowerState") == 2 && a.d.powers == 2);
        a.end();
        Slot1 h; mockBootArgs()[argument] = 1; CHECK(h.head->enableController() == kIOReturnSuccess);
        const auto &hs = h.head->pm().states;
        CHECK(hs.size() == 3 && !hs[0].capabilityFlags && !hs[1].capabilityFlags && hs[2].capabilityFlags == IOPMDeviceUsable);
        takeJournal();
        h.head->familyPower(0);
        CHECK(takeJournal() == (Journal{"will 0", "event 7", "power 0", "event 5", "did 0"}) && !h.d.active);
        h.head->familyPower(2);
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "power 1", "event 8", "did 2"}) && h.d.active && h.d.powers == 2);
        h.end();
    };
    test("power.s4_allows_system_sleep_and_cycles_through_state_0", [&] { checkSystemSleep("bigsurf-s4"); });
    test("power.s0ix_allows_system_sleep_and_cycles_through_state_0", [&] { checkSystemSleep("bigsurf-s0ix"); });
    test("power.only_exact_system_sleep_opt_ins_drop_the_hold", [] {
        Slot0 b; mockBootArgs()["bigsurf-s4"] = 2; mockBootArgs()["bigsurf-s0ix"] = 2;
        CHECK(b.fb.enableController() == kIOReturnSuccess);
        for (const auto &s : b.fb.pm().states) CHECK(s.capabilityFlags & kIOPMPreventSystemSleep);
        b.end();
        Slot1 h; mockBootArgs()["bigsurf-s4"] = 2; mockBootArgs()["bigsurf-s0ix"] = 2;
        CHECK(h.head->enableController() == kIOReturnSuccess);
        for (const auto &s : h.head->pm().states) CHECK(s.capabilityFlags & kIOPMPreventSystemSleep);
        h.end();
    });
    test("power.head_unbind_while_off_lights_first", [] {
        Slot1 h; CHECK(h.head->enableController() == kIOReturnSuccess);
        h.head->familyPower(1); takeJournal();
        CHECK(h.head->callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        CHECK(takeJournal() == (Journal{"power 1", "unbind", "request 2"}) && h.d.active && !h.d.bound);
        CHECK(h.head->callPlatformFunction(&bindSymbol(), false, &h.d, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        h.head->familyPower(2); // the new bind starts wanted on: the wake has nothing to do
        CHECK(takeJournal() == (Journal{"request 1", "will 2", "event 6", "event 8", "did 2"}));
        h.end();
    });
    // #479: the lid closes with the display awake (wrangler 4, no external): AppleBacklightDisplay's clamshell
    // change writes dsyp 0, opening it dsyp 2 (IOBacklightDisplay.cpp:914-929). Backlight only: pipe, flips and
    // WindowServer go on (owner decision 3).
    test("power.479_lid_darkens_the_backlight_and_opening_restores_it", [] {
        Lit a;
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        CHECK(a.dsyp(0) && takeJournal() == Journal{"backlight 0"} && a.d.panelBacklight.level == 0);
        CHECK(a.power() == "dark" && a.shown() == 300 && a.d.active && a.d.powers == 0);
        CHECK(a.fb.string("BigSurfKmsLid") == "closed externals 0" && a.connect.calls == 1); // no connect change
        FlipDone done; auto r = flipTo(0x8000000, done);
        CHECK(a.flip(r) == kIOReturnSuccess); // the pipe still scans out
        // A brightness write while dark (CoreDisplay's write-back) changes the kept level only.
        CHECK(a.brightness(500) && takeJournal().empty() && a.d.panelBacklight.level == 0 && a.shown() == 500);
        CHECK(a.dsyp(0) && takeJournal().empty()); // the same state: no op
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.dsyp(2) && takeJournal() == Journal{"backlight 500"} && a.d.panelBacklight.level == 500 && a.power() == "lit");
        CHECK(a.dsyp(2) && a.dsyp(1) && takeJournal().empty()); // lit, and the dim state keeps it lit
        a.finish();
    });
    // #485: the idle timer steps the wrangler down; the display reaches 1 (dsyp 0) before the framebuffer leaves 2,
    // and comes back to 3 (dsyp 2) only after the framebuffer's wake. The wake lights at the kept level.
    test("power.485_idle_off_and_wake_keep_the_level", [] {
        Lit a;
        CHECK(a.dsyp(1) && a.dsyp(0)); // dim, then off
        a.fb.familyPower(1); a.fb.familyPower(0);
        CHECK(takeJournal() == (Journal{"backlight 0", "will 1", "event 7", "power 0", "event 5", "did 1", "will 0", "did 0"}));
        CHECK(!a.d.active && a.power() == "dark" && a.shown() == 300);
        a.fb.familyPower(2);
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "backlight 300", "power 1", "event 8", "did 2"}));
        CHECK(a.d.active && a.d.panelBacklight.level == 300);
        CHECK(a.dsyp(2) && takeJournal().empty()); // AppleBacklightDisplay at 3: already lit
        a.finish();
    });
    // #474/#485: a wake (activity tickle) during the off transition, after WindowServer's acknowledgement: PM
    // finishes the off, then raises the framebuffer before AppleBacklightDisplay comes back.
    test("power.485_a_wake_during_the_off_transition_follows_it", [] {
        Lit a;
        CHECK(a.dsyp(0));
        a.fb.familyPower(1); a.fb.familyPower(2); CHECK(a.dsyp(2));
        CHECK(takeJournal() == (Journal{"backlight 0", "will 1", "event 7", "power 0", "event 5", "did 1",
                                        "will 2", "event 6", "backlight 300", "power 1", "event 8", "did 2"}));
        CHECK(a.d.active && a.d.panelBacklight.level == 300 && a.power() == "lit" && a.d.powers == 2);
        a.finish();
    });
    // #474/#485: activity while the display steps down raises it back before the framebuffer leaves 2.
    test("power.485_activity_during_the_drop_takes_no_power_op", [] {
        Lit a;
        CHECK(a.dsyp(0) && a.dsyp(2));
        CHECK(takeJournal() == (Journal{"backlight 0", "backlight 300"}) && a.d.powers == 0 && a.d.active);
        a.finish();
    });
    // #479 during display-off: the lid closes while the off commit holds copyLoop_ (the clamshell's deferred dsyp 0
    // on its own thread waits for it), the wake comes with the lid still closed, then it opens.
    test("power.479_lid_closes_during_the_off_commit_and_opens_after_the_wake", [] {
        Lit a;
        std::mutex m; std::condition_variable cv; bool inOff = false, queued = false;
        a.d.duringPower = [&](uint32_t on) {
            if (on) return;
            std::unique_lock<std::mutex> lock(m); inOff = true; cv.notify_all();
            cv.wait(lock, [&] { return queued; });
        };
        a.d.journalBacklight = false; // the two threads' journal lines would race; the double records the CRTC state
        std::thread pm([&] { a.fb.familyPower(1); });
        { std::unique_lock<std::mutex> lock(m); cv.wait(lock, [&] { return inOff; }); }
        // The family's clamshell notification while the commit runs (it needs no copyLoop_), then the deferred dsyp 0.
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanTrue);
        mockBeforeWorkloopAction() = [&](void *) { std::lock_guard<std::mutex> lock(m); queued = true; cv.notify_all(); };
        std::thread lid([&] { a.dsyp(0); });
        pm.join(); lid.join(); mockBeforeWorkloopAction() = {}; a.d.duringPower = {}; a.d.journalBacklight = true;
        CHECK(takeJournal() == (Journal{"will 1", "event 7", "power 0", "event 5", "did 1"}));
        CHECK(!a.d.active && !a.d.activeAtLastSet && a.d.panelBacklight.level == 0 && a.d.powers == 1 && a.power() == "dark");
        // Wake, lid still closed: lit at the kept level for the commit, then AppleBacklightDisplay's dsyp 0.
        a.fb.familyPower(2); CHECK(a.dsyp(0));
        CHECK(takeJournal() == (Journal{"will 2", "event 6", "backlight 300", "power 1", "event 8", "did 2", "backlight 0"}));
        a.fb.deliverFramebufferNotification(kIOFBNotifyClamshellChange, kOSBooleanFalse);
        CHECK(a.dsyp(2) && takeJournal() == Journal{"backlight 300"} && a.d.active && a.d.powers == 2);
        a.finish();
    });
    // #479: an unbind while dark gives Linux its level back first; nothing lights the panel after it.
    test("power.479_unbind_while_dark_restores_the_level", [] {
        Lit a;
        CHECK(a.dsyp(0) && takeJournal() == Journal{"backlight 0"});
        CHECK(a.fb.callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        CHECK(takeJournal() == (Journal{"backlight 300", "unbind", "request 2"}) && a.d.panelBacklight.level == 300);
        a.finish();
    });
    // Operation budgets: a lid cycle is two backlight sets; a display-off cycle after dsyp 0 is one set and one
    // power op each way; no snapshot, mode set or info op on either path.
    test("power.budget_lid_and_display_off_cycles", [] {
        Lit a;
        const unsigned infos = a.d.infos, snaps = a.d.snapshots, modes = a.d.setModes, base = a.d.backlights;
        for (int i = 0; i < 5; ++i) { a.dsyp(0); a.dsyp(2); }
        CHECK(a.d.backlights - base == 10 && a.d.powers == 0);
        for (int i = 0; i < 5; ++i) { a.dsyp(0); a.fb.familyPower(1); a.fb.familyPower(2); a.dsyp(2); }
        CHECK(a.d.backlights - base == 20 && a.d.powers == 10);
        CHECK(a.d.infos == infos && a.d.snapshots == snaps && a.d.setModes == modes && a.d.panelBacklight.level == 300);
        a.finish();
    });
}
