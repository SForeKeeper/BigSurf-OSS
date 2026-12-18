// SPDX-License-Identifier: MIT
// #47/#45 I4, framebuffer side: mode flags for both panel rates (G9) and the
// brightness parameter handler (G10). Included by FramebufferTests.cpp after
// KmsHeadTests.hpp (Slot0, Slot1, test, CHECK).
#include "../BacklightParameters.hpp"
namespace {
// The bridge's backlight op as KmsHead forwards it: get returns the panel's
// level and max; set stores level (intel_backlight_set_acpi clamps to the VBT
// minimum) and returns the stored level.
struct BridgeBacklight {
    uint32_t level = 300, max = 937, minimum = 12;
    IOReturn error = kIOReturnSuccess;
    unsigned gets = 0, sets = 0; uint32_t lastSet = 0, lastScale = 0;
    static IOReturn op(void *ctx, bool set, uint32_t &level, uint32_t &max) {
        auto b = static_cast<BridgeBacklight *>(ctx);
        if (set) { ++b->sets; b->lastSet = level; b->lastScale = max; } else ++b->gets;
        if (b->error != kIOReturnSuccess) return b->error;
        if (set) b->level = level < b->minimum ? b->minimum : level;
        level = b->level; max = b->max;
        return kIOReturnSuccess;
    }
    // Contract version 2's backlightInfo: the same level and range plus enabled and kind.
    uint32_t enabled = 1, kind = kBsxeKmsBacklightVesaAux; unsigned infos = 0;
    static IOReturn info(void *ctx, BigSurfDisplay::BacklightInfo &out) {
        auto b = static_cast<BridgeBacklight *>(ctx); ++b->infos;
        if (b->error != kIOReturnSuccess) return b->error;
        out = BigSurfDisplay::BacklightInfo{b->level, b->max, b->enabled, b->kind};
        return kIOReturnSuccess;
    }
    BigSurfDisplay::BacklightPort port() { return BigSurfDisplay::BacklightPort{this, &BridgeBacklight::op, nullptr, nullptr}; }
    // #45 P: what BacklightParameters::commit hands over.
    std::vector<BigSurfDisplay::StoredLevel> saved;
    static void persist(void *ctx, const BigSurfDisplay::StoredLevel &l) { static_cast<BridgeBacklight *>(ctx)->saved.push_back(l); }
    BigSurfDisplay::BacklightPort portP() { return BigSurfDisplay::BacklightPort{this, &BridgeBacklight::op, nullptr, &BridgeBacklight::persist}; }
    BigSurfDisplay::BacklightPort portV2() { return BigSurfDisplay::BacklightPort{this, &BridgeBacklight::op, &BridgeBacklight::info, nullptr}; }
};
// The class IOGraphics matches for a built-in LCD (AppleBacklightDisplay::probe).
struct BacklightDisplay : IODisplay {
    const OSMetaClass *getMetaClass() const override { static OSMetaClass meta("AppleBacklightDisplay"); return &meta; }
};
struct Brightness { long long min = -1, max = -1, value = -1; };
Brightness brightnessOf(IORegistryEntry &display, const char *key = kIODisplayBrightnessKey) {
    Brightness out;
    auto params = dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey));
    auto entry = params ? dynamic_cast<OSDictionary *>(params->getObject(key)) : nullptr;
    if (!entry) return out;
    out.min = dynamic_cast<OSNumber *>(entry->getObject("min"))->value;
    out.max = dynamic_cast<OSNumber *>(entry->getObject("max"))->value;
    out.value = dynamic_cast<OSNumber *>(entry->getObject("value"))->value;
    return out;
}
BigSurfBacklight *backlightChild(IOService &fb) {
    for (auto child : fb.children) if (auto h = dynamic_cast<BigSurfBacklight *>(child)) return h;
    return nullptr;
}
// The connect proc as IOFramebuffer's: records whether the handler was in the
// service plane when the connection change was raised (I5 contract item 2).
struct HandlerAtConnect { IOService *fb = nullptr; std::vector<bool> present; };
void handlerAtConnect(OSObject *, void *ref) {
    auto h = static_cast<HandlerAtConnect *>(ref); h->present.push_back(backlightChild(*h->fb) != nullptr);
}
// IODisplay::setProperties (IOGraphics-600 IODisplay.cpp:1042-1210) on a write
// of one parameter: every handler's setProperties sees the write first; then a
// key IODisplayParameters holds is clamped to its range and reaches
// doIntegerSet with the parameter's own dictionary, and a key it does not hold
// goes no further. Returns whether doIntegerSet was reached.
bool displayWrite(IODisplay &display, BigSurfBacklight &handler, const OSSymbol *key, uint32_t value) {
    auto write = OSDictionary::withCapacity(1), inner = OSDictionary::withCapacity(1);
    auto number = new OSNumber(value, 32); inner->setObject(key->value.c_str(), number); number->release();
    write->setObject(kIODisplayParametersKey, inner); inner->release();
    handler.setProperties(write); write->release();
    auto params = dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey));
    auto entry = params ? dynamic_cast<OSDictionary *>(params->getObject(key)) : nullptr;
    if (!entry) return false;
    const uint32_t lo = uint32_t(dynamic_cast<OSNumber *>(entry->getObject("min"))->value);
    const uint32_t hi = uint32_t(dynamic_cast<OSNumber *>(entry->getObject("max"))->value);
    handler.doIntegerSet(entry, key, value < lo ? lo : value > hi ? hi : value);
    return true;
}
std::vector<std::string> strings(IORegistryEntry &e, const char *key) {
    std::vector<std::string> out;
    if (auto list = dynamic_cast<OSArray *>(e.getProperty(key)))
        for (auto o : list->items) out.push_back(dynamic_cast<OSString *>(o)->value);
    return out;
}
unsigned long long countOf(IORegistryEntry &e, const char *name) {
    auto d = dynamic_cast<OSDictionary *>(e.getProperty("BigSurfBacklightSetCounts"));
    auto n = d ? dynamic_cast<OSNumber *>(d->getObject(name)) : nullptr;
    return n ? n->value : 0;
}
}
static void takeoverFramebufferTests() {
    test("takeover.i8_slot0_bind_attaches_brightness_before_its_connect", [] {
        Surface s; withLargeRamBlock(s); withPanel(s);
        KmsDouble d; panelSink(d); d.current = 0; d.width = 2880; d.height = 1920; d.backlightError = 0;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        HandlerAtConnect seen; seen.fb = &fb; void *h = nullptr;
        CHECK(fb.registerForInterruptType(kIOFBConnectInterruptType, handlerAtConnect, nullptr, &seen, &h) == 0);
        CHECK(fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound);
        // Budget: the bind adds one backlightInfo op and no backlight get or set.
        CHECK(seen.present == std::vector<bool>{true} && d.infos == 1 && d.backlights == 0);
        CHECK(fb.string("BigSurfKmsHead") == "bound");
        auto handler = backlightChild(fb); CHECK(handler != nullptr);
        handler->retain(); // IODisplay::addParameterHandler keeps it in its handler array
        IODisplay display;
        CHECK(handler->setDisplay(&display) && d.infos == 2);
        auto b = brightnessOf(display); CHECK(b.min == 7 && b.max == 937 && b.value == 300);
        auto params = dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey));
        CHECK(handler->doIntegerSet(params, gIODisplayBrightnessKey, 500) && d.backlights == 1 && d.panelBacklight.level == 500);
        // Unbind: the handler leaves before the connect; no op on the way out.
        CHECK(fb.callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == 0 && d.unbinds == 1);
        CHECK((seen.present == std::vector<bool>{true, false}) && !backlightChild(fb) && d.infos == 2 && d.backlights == 1);
        CHECK(fb.getProperty("BigSurfKmsHead") == nullptr && !handler->doUpdate());
        handler->release();
        fb.stop(&s.gfx); fb.free();
    });
    test("takeover.i8_slot0_without_a_backlight_has_no_handler", [] {
        Slot0 a; // the double answers -ENODEV
        CHECK(!backlightChild(a.fb) && a.d.infos == 1 && a.d.backlights == 0 && a.connect.calls == 1);
        a.end();
    });
    test("takeover.i8_dead_reports_the_head_dark_until_a_modeset", [] {
        Slot0 a(0);
        CHECK(a.d.version == 5 && a.d.dead && a.fb.string("BigSurfKmsHead") == "bound");
        const unsigned ops = a.d.snapshots + a.d.setModes + a.d.flips + a.d.powers + a.d.infos + a.d.backlights;
        a.d.die();
        CHECK(a.fb.string("BigSurfKmsHead") == "dark" && backlightChild(a.fb)); // the handler stays; Linux keeps the level
        CHECK(a.d.snapshots + a.d.setModes + a.d.flips + a.d.powers + a.d.infos + a.d.backlights == ops); // no op
        CHECK(a.fb.setDisplayMode(idOf(a.d, 1), 0) == 0 && a.fb.string("BigSurfKmsHead") == "bound");
        a.end();
        CHECK(!backlightChild(a.fb));
    });

    test("takeover.g9_both_panel_rates_are_hidpi_capable", [] {
        Slot0 a; IODisplayModeInformation info{};
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 0), &info) == 0);
        CHECK((info.flags & kDisplayModeValidForHiResFlag) && (info.flags & kDisplayModeDefaultFlag) &&
              (info.flags & kDisplayModeNativeFlag) && (info.flags & kDisplayModeSafeFlag));
        CHECK(a.fb.getInformationForDisplayMode(idOf(a.d, 1), &info) == 0 && info.refreshRate == (60U << 16));
        CHECK((info.flags & kDisplayModeValidForHiResFlag) && (info.flags & kDisplayModeSafeFlag) &&
              (info.flags & kDisplayModeValidFlag) && !(info.flags & kDisplayModeDefaultFlag) &&
              !(info.flags & kDisplayModeNativeFlag));
        a.end();
        // Another size than the preferred mode's stays without HiDPI.
        Slot1 b(false);
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 1), &info) == 0 && info.nominalWidth == 2880);
        CHECK(!(info.flags & kDisplayModeValidForHiResFlag) && (info.flags & kDisplayModeSafeFlag));
        CHECK(b.head->getInformationForDisplayMode(idOf(b.d, 0), &info) == 0 && (info.flags & kDisplayModeValidForHiResFlag));
        b.end();
    });
    test("takeover.backlight_parameters_follow_the_bridge", [] {
        BridgeBacklight bridge; BigSurfDisplay::BacklightParameters p;
        CHECK(!p.present() && p.refresh() == kIOReturnNotReady && p.set(5) == kIOReturnNotReady && !bridge.gets && !bridge.sets);
        p.bind(bridge.port());
        CHECK(!p.present() && p.refresh() == kIOReturnSuccess && bridge.gets == 1);
        CHECK(p.present() && p.level() == 300 && p.maximum() == 937);
        // One set op per request, clamped to max, level from the bridge's reply.
        CHECK(p.set(500) == kIOReturnSuccess && bridge.sets == 1 && bridge.lastSet == 500 && bridge.lastScale == 937 && p.level() == 500);
        CHECK(p.set(5000) == kIOReturnSuccess && bridge.sets == 2 && bridge.lastSet == 937 && p.level() == 937);
        CHECK(p.floor() == 7 && p.set(0) == kIOReturnSuccess && bridge.sets == 3 && bridge.lastSet == 7 &&
              p.level() == 12); // our floor, then the VBT minimum
        CHECK(bridge.gets == 1);
        bridge.error = kIOReturnNotReady; // -ENODEV: no backlight on the connector
        CHECK(p.set(400) == kIOReturnNotReady && bridge.sets == 4 && p.level() == 12);
        CHECK(p.refresh() == kIOReturnNotReady && !p.present());
        p.unbind(); CHECK(!p.present() && p.refresh() == kIOReturnNotReady && bridge.gets == 2);
    });
    test("takeover.backlight_parameters_take_range_and_state_from_backlight_info", [] {
        BridgeBacklight bridge; BigSurfDisplay::BacklightParameters p;
        p.bind(bridge.portV2());
        CHECK(p.refresh() == kIOReturnSuccess && bridge.infos == 1 && !bridge.gets);
        CHECK(p.present() && p.level() == 300 && p.maximum() == 937 && p.enabled() && p.kind() == kBsxeKmsBacklightVesaAux);
        bridge.enabled = 0; bridge.level = 0; // DPMS off: Linux disabled the backlight, the parameter stays
        CHECK(p.refresh() == kIOReturnSuccess && bridge.infos == 2 && p.present() && !p.enabled() && p.level() == 0);
        CHECK(p.set(500) == kIOReturnSuccess && bridge.sets == 1 && bridge.infos == 2 && p.level() == 500);
        bridge.error = kIOReturnNotReady; // -ENODEV: no backlight on the connector
        CHECK(p.refresh() == kIOReturnNotReady && bridge.infos == 3 && !bridge.gets && !p.present() && !p.enabled() && !p.kind());
        // A backend without the version-2 op: the backlight get, once.
        bridge.error = kIOReturnSuccess;
        BigSurfDisplay::BacklightPort unsupported{&bridge, &BridgeBacklight::op,
                                                  [](void *, BigSurfDisplay::BacklightInfo &) { return IOReturn(kIOReturnUnsupported); }, nullptr};
        p.bind(unsupported);
        CHECK(p.refresh() == kIOReturnSuccess && bridge.gets == 1 && p.present() && p.maximum() == 937 && !p.enabled() && !p.kind());
    });
    test("takeover.backlight_handler_publishes_and_routes_brightness", [] {
        BridgeBacklight bridge; BigSurfDisplay::BacklightParameters p; auto loop = IOWorkLoop::workLoop();
        auto handler = BigSurfBacklight::withParameters(&p, loop);
        IODisplay display;
        // Absent while slot 0 is not bound to KMS.
        CHECK(handler && !handler->setDisplay(&display) && !display.getProperty(kIODisplayParametersKey) && !bridge.gets);
        // Existing parameters of other handlers survive.
        OSSymbol contrast("contrast"); auto params = OSDictionary::withCapacity(2); IODisplay::addParameter(params, &contrast, 0, 1);
        display.setProperty(kIODisplayParametersKey, params); params->release();
        p.bind(bridge.port());
        CHECK(handler->setDisplay(&display) && bridge.gets == 1);
        auto b = brightnessOf(display);
        CHECK(b.min == 7 && b.max == 937 && b.value == 300);
        auto commit = brightnessOf(display, kIODisplayParametersCommitKey);
        CHECK(commit.min == 0 && commit.max == 1 && commit.value == 0);
        CHECK(dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey))->getObject("contrast"));
        auto current = dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey));
        CHECK(!handler->doIntegerSet(current, &contrast, 5) && !bridge.sets);
        CHECK(handler->doIntegerSet(current, gIODisplayBrightnessKey, 640) && bridge.sets == 1 && bridge.lastSet == 640);
        CHECK(handler->doIntegerSet(current, gIODisplayParametersCommitKey, 1) && bridge.sets == 1 && bridge.gets == 1);
        CHECK(brightnessOf(display).value == 640 && p.level() == 640);
        // The level changed elsewhere (a modeset kept it; firmware hotkey): doUpdate reads it once.
        bridge.level = 100;
        CHECK(handler->doUpdate() && bridge.gets == 2 && brightnessOf(display).value == 100);
        p.unbind();
        CHECK(!handler->doUpdate() && !handler->setDisplay(&display) && bridge.gets == 2);
        CHECK(!handler->doDataSet(gIODisplayBrightnessKey, nullptr));
        CHECK(!BigSurfBacklight::withParameters(nullptr, loop) && !BigSurfBacklight::withParameters(&p, nullptr));
        handler->release(); loop->release();
    });
    test("takeover.b45_linear_brightness_is_the_level_coredisplay_writes", [] {
        BridgeBacklight bridge; bridge.max = 192000; bridge.level = 28160; bridge.minimum = 0;
        BigSurfDisplay::BacklightParameters p; auto loop = IOWorkLoop::workLoop();
        auto handler = BigSurfBacklight::withParameters(&p, loop);
        IODisplay display; p.bind(bridge.portV2());
        CHECK(handler->setDisplay(&display));
        // The three names CoreDisplay and CoreBrightness read, one range, one level.
        for (auto key : {kIODisplayBrightnessKey, kIODisplayLinearBrightnessKey, kIODisplayUsableLinearBrightnessKey}) {
            auto b = brightnessOf(display, key); CHECK(b.min == 1506 && b.max == 192000 && b.value == 28160);
        }
        // CoreDisplay's write (IODisplaySetFloatParameter("linear-brightness", 0.5)) reaches the bridge as that level.
        CHECK(displayWrite(display, *handler, gIODisplayLinearBrightnessKey, 96753) && bridge.sets == 1 && bridge.lastSet == 96753);
        for (auto key : {kIODisplayBrightnessKey, kIODisplayLinearBrightnessKey, kIODisplayUsableLinearBrightnessKey})
            CHECK(brightnessOf(display, key).value == 96753);
        // The slider's bottom lands on the floor; usable-linear-brightness is the same level.
        CHECK(displayWrite(display, *handler, gIODisplayUsableLinearBrightnessKey, 0) && bridge.lastSet == 1506 && p.level() == 1506);
        CHECK(displayWrite(display, *handler, gIODisplayBrightnessKey, 192000) && bridge.lastSet == 192000 && bridge.sets == 3);
        // A parameter nobody published goes no further than the record; commit is counted.
        OSSymbol fade("brightness-fade");
        CHECK(!displayWrite(display, *handler, &fade, 700) && bridge.sets == 3);
        CHECK(handler->doIntegerSet(nullptr, gIODisplayParametersCommitKey, 0) && bridge.sets == 3);
        // A refused bridge op is recorded with its result and leaves the level.
        bridge.error = kIOReturnNotResponding;
        CHECK(displayWrite(display, *handler, gIODisplayLinearBrightnessKey, 5000) && p.level() == 192000 &&
              brightnessOf(display, kIODisplayBrightnessKey).value == 192000);
        auto sets = strings(*handler, "BigSurfBacklightSets");
        CHECK(sets.size() == 5);
        CHECK(sets.size() == 5 && sets[0] == "#1 linear-brightness 96753 -> level 96753/192000 rc 0x0" &&
              sets[1] == "#2 usable-linear-brightness 1506 -> level 1506/192000 rc 0x0" &&
              sets[2] == "#3 brightness 192000 -> level 192000/192000 rc 0x0" && sets[3] == "#4 brightness-fade 700 unhandled" &&
              sets[4] == "#5 linear-brightness 5000 -> level 192000/192000 rc 0x" +
                         [] { char b[16]; snprintf(b, sizeof b, "%x", unsigned(kIOReturnNotResponding)); return std::string(b); }());
        CHECK(countOf(*handler, "linear-brightness") == 2 && countOf(*handler, "brightness") == 1 &&
              countOf(*handler, "brightness-fade") == 1 && countOf(*handler, "commit") == 1);
        // The ring keeps the newest kRecords, oldest first.
        bridge.error = kIOReturnSuccess;
        for (int i = 0; i < 20; ++i) displayWrite(display, *handler, gIODisplayLinearBrightnessKey, 10000 + i);
        sets = strings(*handler, "BigSurfBacklightSets");
        CHECK(sets.size() == BigSurfBacklight::kRecords && sets.front().rfind("#10 ", 0) == 0 && sets.back().rfind("#25 ", 0) == 0);
        handler->release(); loop->release();
    });
    test("takeover.649_user_brightness_after_a_restore_is_the_restored_level", [] {
        using BigSurfDisplay::Restored; using BigSurfDisplay::StoredLevel;
        // Run 02-566: firmware duty 28160 of 192000, NVRAM holds 42168.
        BridgeBacklight bridge; bridge.max = 192000; bridge.level = 28160; bridge.minimum = 0;
        BigSurfDisplay::BacklightParameters p; auto loop = IOWorkLoop::workLoop();
        auto handler = BigSurfBacklight::withParameters(&p, loop);
        BacklightDisplay display; p.bind(bridge.portV2()); IOReturn rc = kIOReturnError;
        CHECK(p.refresh() == kIOReturnSuccess && p.level() == 28160);
        CHECK(p.restore(true, StoredLevel{42168, 192000}, rc) == Restored::Nvram && rc == kIOReturnSuccess &&
              bridge.sets == 1 && bridge.lastSet == 42168 && bridge.level == 42168);
        CHECK(handler->setDisplay(&display) && handler->string("BigSurfBacklightDisplay") == "AppleBacklightDisplay");
        for (auto key : {kIODisplayBrightnessKey, kIODisplayLinearBrightnessKey, kIODisplayBrightnessProbeKey,
                         kIODisplayLinearBrightnessProbeKey}) {
            auto b = brightnessOf(display, key); CHECK(b.min == 1506 && b.max == 192000 && b.value == 42168);
        }
        // AppleBacklightDisplay::initPowerManagement finds dsyp, so display power does not go through brightness.
        auto power = brightnessOf(display, kIODisplayPowerStateKey); CHECK(power.min == 0 && power.max == 2 && power.value == 2);
        // IOGraphicsLib's float view of a parameter: (value - min) / (max - min), and back.
        auto toFloat = [&](const char *key) { auto b = brightnessOf(display, key); return double(b.value - b.min) / double(b.max - b.min); };
        auto toLevel = [](double f) { return uint32_t(1506 + f * (192000 - 1506) + 0.5); };
        // CoreDisplay::Display::GetUserBrightness: write linear-brightness-probe, read brightness-probe.
        const double linear = toFloat(kIODisplayLinearBrightnessKey);
        CHECK(displayWrite(display, *handler, gIODisplayLinearBrightnessProbeKey, toLevel(linear)) && bridge.sets == 1);
        const double user = toFloat(kIODisplayBrightnessProbeKey);
        CHECK(std::fabs(user - linear) < 1e-5);
        // RefreshUserBrightness on a key step (1/16 of the user range): write brightness-probe, read
        // linear-brightness-probe, set that linear level. Down then up: one step from 42168, not from the top.
        auto keyStep = [&](double to) {
            CHECK(displayWrite(display, *handler, gIODisplayBrightnessProbeKey, toLevel(to)));
            return displayWrite(display, *handler, gIODisplayLinearBrightnessKey, toLevel(toFloat(kIODisplayLinearBrightnessProbeKey)));
        };
        CHECK(keyStep(user - 1.0 / 16) && bridge.sets == 2 && bridge.lastSet + 11906 >= 42167 && bridge.lastSet + 11906 <= 42169);
        CHECK(keyStep(user) && bridge.sets == 3 && bridge.lastSet == 42168);
        // Display power (dsyp) Off is one set of 0 and keeps the level (#479).
        CHECK(handler->doIntegerSet(dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey)),
                                    gIODisplayPowerStateKey, 0) && bridge.sets == 4 && bridge.lastSet == 0 &&
              bridge.level == 0 && p.level() == 42168 && p.dark() && handler->string("BigSurfBacklightPower") == "dark");
        // Probes and dsyp are counted, are not "unhandled" records, and the last probe is readable.
        CHECK(countOf(*handler, kIODisplayLinearBrightnessProbeKey) == 1 && countOf(*handler, kIODisplayBrightnessProbeKey) == 2 &&
              countOf(*handler, kIODisplayPowerStateKey) == 1);
        for (auto &line : strings(*handler, "BigSurfBacklightSets")) CHECK(line.find("probe") == std::string::npos);
        auto last = dynamic_cast<OSString *>(handler->getProperty("BigSurfBacklightProbe"));
        // The step up's probe, written while the level was still the step down's.
        CHECK(last && last->value == "brightness-probe 42168 -> linear-brightness-probe 42168 (level 30262/192000)");
        handler->release(); loop->release();
    });
    test("takeover.649_an_apple_display_gets_no_probes", [] {
        // WindowServer cannot set the probes on AppleDisplay; a published pair froze the key path (fb 254).
        BridgeBacklight bridge; bridge.max = 192000; bridge.level = 42168; bridge.minimum = 0;
        BigSurfDisplay::BacklightParameters p; auto loop = IOWorkLoop::workLoop();
        auto handler = BigSurfBacklight::withParameters(&p, loop);
        IODisplay display; p.bind(bridge.portV2());
        CHECK(handler->setDisplay(&display) && handler->string("BigSurfBacklightDisplay") == "OSObject");
        for (auto key : {kIODisplayBrightnessProbeKey, kIODisplayLinearBrightnessProbeKey, kIODisplayPowerStateKey})
            CHECK(brightnessOf(display, key).value == -1);
        CHECK(brightnessOf(display, kIODisplayLinearBrightnessKey).value == 42168);
        handler->release(); loop->release();
    });
    test("takeover.649_the_panel_is_offered_to_apple_backlight_display", [] {
        Surface s; withLargeRamBlock(s); withPanel(s);
        KmsDouble d; panelSink(d); d.current = 0; d.width = 2880; d.height = 1920; d.backlightError = 0;
        BigSurfIntelFramebuffer fb; CHECK(fb.start(&s.gfx));
        // gIOFBHaveBacklight: a registered "backlight" service exists before the first IOFramebuffer::open.
        auto nub = [&]() -> IOService * {
            for (auto child : fb.children)
                if (child->name == "backlight") return dynamic_cast<IOService *>(child);
            return nullptr;
        };
        CHECK(nub() && IOService::mockRegistered().count(nub()) == 1);
        UInt32 type = 0, sense = 9, primary = 9, extended = 9;
        // No backlight handler yet: AppleBacklightDisplay::probe declines and AppleDisplay serves the panel.
        CHECK(fb.getAppleSense(0, &sense, &primary, &extended, &type) == kIOReturnUnsupported);
        CHECK(fb.callPlatformFunction(&bindSymbol(), false, &d, nullptr, nullptr, nullptr) == 0 && d.bound && backlightChild(fb));
        uintptr_t flags = 0;
        CHECK(fb.getAttributeForConnection(0, kConnectionFlags, &flags) == 0 && (flags & kIOConnectionBuiltIn));
        CHECK(fb.getAppleSense(0, &sense, &primary, &extended, &type) == 0 && type == 20 && !sense && !primary && !extended);
        CHECK(fb.getAppleSense(1, nullptr, nullptr, nullptr, &type) == kIOReturnUnsupported);
        CHECK(fb.callPlatformFunction(&bindSymbol(), false, nullptr, nullptr, nullptr, nullptr) == 0);
        CHECK(fb.getAppleSense(0, nullptr, nullptr, nullptr, &type) == kIOReturnUnsupported);
        fb.stop(&s.gfx);
        CHECK(!nub());
        fb.free();
        // The nub exists before KMS binds; its parameter handler remains absent until the bridge reports a backlight.
        Surface t; withLargeRamBlock(t); withPanel(t);
        BigSurfIntelFramebuffer plain; CHECK(plain.start(&t.gfx));
        bool found = false; for (auto child : plain.children) found |= child->name == "backlight";
        CHECK(found);
        plain.stop(&t.gfx); plain.free();
    });
    test("takeover.b45p_restore_takes_only_a_stored_level_of_this_range", [] {
        using BigSurfDisplay::Restored; using BigSurfDisplay::StoredLevel;
        BridgeBacklight bridge; BigSurfDisplay::BacklightParameters p; IOReturn rc = kIOReturnError;
        auto bound = [&] { p.bind(bridge.portP()); CHECK(p.refresh() == kIOReturnSuccess && p.level() == 300); };
        auto saved = [&](uint32_t level) { return bridge.saved.size() == 1 && bridge.saved[0].level == level && bridge.saved[0].max == 937; };
        // No variable: Linux's level, no op; the first commit stores it.
        bound(); CHECK(p.restore(false, StoredLevel{}, rc) == Restored::Absent && rc == kIOReturnSuccess && !bridge.sets);
        p.commit(); CHECK(saved(300));
        // Below the floor (7), above the maximum, another range's level, a value of the wrong length (zeros).
        for (StoredLevel s : {StoredLevel{6, 937}, StoredLevel{938, 937}, StoredLevel{500, 255}, StoredLevel{0, 0}}) {
            bridge.saved.clear(); bound();
            CHECK(p.restore(true, s, rc) == Restored::Unusable && rc == kIOReturnSuccess && !bridge.sets && p.level() == 300);
        }
        // A level of this range: one set; committing it again writes nothing, a new level is handed over once.
        bridge.saved.clear(); bound();
        CHECK(p.restore(true, StoredLevel{500, 937}, rc) == Restored::Nvram && rc == kIOReturnSuccess && bridge.sets == 1 &&
              bridge.lastSet == 500 && p.level() == 500);
        p.commit(); CHECK(bridge.saved.empty());
        CHECK(p.set(640) == kIOReturnSuccess); p.commit(); p.commit(); CHECK(saved(640));
        // The bridge refuses the set (-ENODEV: the connector lost its backlight): Linux's level stays.
        bridge.saved.clear(); bridge.level = 300; bound(); bridge.error = kIOReturnNotReady;
        CHECK(p.restore(true, StoredLevel{500, 937}, rc) == Restored::Nvram && rc == kIOReturnNotReady && p.level() == 300);
    });
    test("takeover.b45p_bind_restores_the_saved_level_and_a_commit_saves_a_new_one", [] {
        IORegistryEntry options; mockOptions() = &options;
        auto store = [&](const void *bytes, unsigned n) {
            auto data = new OSData(bytes, n); options.setProperty("bigsurf-backlight-level", data); data->release();
        };
        auto stored = [&] {
            auto data = dynamic_cast<OSData *>(options.getProperty("bigsurf-backlight-level"));
            uint32_t v[2] = {0, 0}; if (data && data->getLength() == sizeof v) memcpy(v, data->getBytesNoCopy(), sizeof v);
            return std::make_pair(v[0], v[1]);
        };
        // Faults NVRAM can hold: no variable, a short value, a level below the floor or above the maximum, another range.
        {
            Slot0 a(0);
            CHECK(a.d.backlights == 0 && a.fb.string("BigSurfBacklightRestore") == "level 300/937 from linux (nvram absent)");
            a.end();
        }
        const uint32_t shortValue = 500, below[2] = {6, 937}, above[2] = {938, 937}, other[2] = {500, 255};
        const std::pair<const void *, unsigned> unusable[] = {{&shortValue, 4}, {below, 8}, {above, 8}, {other, 8}};
        const char *const lines[] = {"level 300/937 from linux (nvram 0/0 unusable)", "level 300/937 from linux (nvram 6/937 unusable)",
                                     "level 300/937 from linux (nvram 938/937 unusable)",
                                     "level 300/937 from linux (nvram 500/255 unusable)"};
        for (unsigned i = 0; i < 4; ++i) {
            store(unusable[i].first, unusable[i].second);
            Slot0 a(0);
            CHECK(a.d.backlights == 0 && a.d.panelBacklight.level == 300 && a.fb.string("BigSurfBacklightRestore") == lines[i]);
            a.end();
        }
        const uint32_t saved[2] = {500, 937};
        store(saved, sizeof saved);
        Slot0 a(0);
        // Budget: the bind adds the one set that restores, before the handler is published.
        CHECK(a.d.infos == 1 && a.d.backlights == 1 && a.d.panelBacklight.level == 500);
        CHECK(a.fb.string("BigSurfBacklightRestore") == "level 500/937 from nvram");
        auto handler = backlightChild(a.fb); CHECK(handler != nullptr);
        handler->retain(); IODisplay display;
        CHECK(handler->setDisplay(&display) && brightnessOf(display, kIODisplayLinearBrightnessKey).value == 500);
        // WindowServer's boot echo of that level and its commit: nothing to save.
        CHECK(displayWrite(display, *handler, gIODisplayLinearBrightnessKey, 500));
        CHECK(handler->doIntegerSet(nullptr, gIODisplayParametersCommitKey, 0) && a.fb.string("BigSurfBacklightStored") == "<absent>");
        // The slider: sets, then one commit; the write waits for copyLoop_'s thread.
        CHECK(displayWrite(display, *handler, gIODisplayLinearBrightnessKey, 900) &&
              displayWrite(display, *handler, gIODisplayLinearBrightnessKey, 640));
        CHECK(handler->doIntegerSet(nullptr, gIODisplayParametersCommitKey, 0) && stored() == std::make_pair(500u, 937u));
        auto timer = mockLastTimer(); CHECK(timer && timer->pending);
        mockTimerBegin(timer); mockTimerFire(timer);
        CHECK(stored() == std::make_pair(640u, 937u) && options.getProperty("IONVRAM-FORCESYNCNOW-PROPERTY"));
        CHECK(a.fb.string("BigSurfBacklightStored") == "640/937 saved");
        CHECK(handler->doIntegerSet(nullptr, gIODisplayParametersCommitKey, 0) && !timer->pending);
        CHECK(countOf(*handler, "commit") == 3);
        a.end(); CHECK(!mockLastTimer());
        handler->release(); mockOptions() = nullptr;
    });
    test("takeover.g4_brightness_floor_is_the_firmware_lowest_level", [] {
        BridgeBacklight bridge; bridge.max = 192000; bridge.level = 28160; bridge.minimum = 0; // R2: VBT min 0
        BigSurfDisplay::BacklightParameters p; auto loop = IOWorkLoop::workLoop();
        auto handler = BigSurfBacklight::withParameters(&p, loop);
        IODisplay display; p.bind(bridge.portV2());
        CHECK(handler->setDisplay(&display) && p.floor() == 1506);
        auto b = brightnessOf(display); CHECK(b.min == 1506 && b.max == 192000 && b.value == 28160);
        auto params = dynamic_cast<OSDictionary *>(display.getProperty(kIODisplayParametersKey));
        // The slider's bottom (or a saved 0) lands on the floor, in one op; the top is unchanged.
        CHECK(handler->doIntegerSet(params, gIODisplayBrightnessKey, 0) && bridge.sets == 1 && bridge.lastSet == 1506 &&
              brightnessOf(display).value == 1506);
        CHECK(p.set(1505) == kIOReturnSuccess && bridge.lastSet == 1506 && bridge.sets == 2);
        CHECK(p.set(192000) == kIOReturnSuccess && bridge.lastSet == 192000 && p.level() == 192000);
        // A backend whose range is below one firmware step offers its whole range.
        bridge.max = 63; bridge.level = 10; CHECK(p.refresh() == kIOReturnSuccess && p.floor() == 0);
        CHECK(p.set(0) == kIOReturnSuccess && bridge.lastSet == 0);
        handler->release(); loop->release();
    });
}
