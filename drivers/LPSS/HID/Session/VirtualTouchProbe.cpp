// SPDX-License-Identifier: BSD-3-Clause
// User-space frame client and acceptance probe for BigSurfVirtualTouch (#813).
//
// Opens BigSurfVirtualTouchUserClient (type 0), submits {displayID, width, height}
// with ContactWire v1 frames on selector 0, and reads back the virtual device's
// and built-in BigSurfTouchAdapter's IORegistry counters as JSON. Supports full
// tap+drag+pan+pinch runs, isolated single-gesture runs (--tap-only, --drag-only,
// --pan-only, --pinch-only), held-contact waiting (--hold) for client-death release
// checks, explicit cancellation (--cancel), sequence-gap injection (--gap), passive
// readout (--status), and offline validation (--self-test).
#include "../VirtualTouchCore.hpp"
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <time.h>
#include <unistd.h>

namespace {

constexpr uint64_t kStepNs = 12000000ull; // 12 ms per frame step

struct Snapshot {
    bool present = false;
    bool clientOpen = false;
    uint64_t displayID = 0;
    uint64_t contactsDown = 0;
    uint64_t contactsUp = 0;
    uint64_t held = 0;
    uint64_t rejected = 0;
    uint64_t releases = 0;
    uint64_t taps = 0;
    uint64_t drags = 0;
    uint64_t gestures = 0;
    uint64_t cancels = 0;
    uint64_t bridgeFrames = 0;
    uint64_t outputNeutral = 0;
    uint64_t touchReports = 0;
    uint64_t pointerHelperEvents = 0;
    uint64_t pointerFallbacks = 0;
    uint64_t pointerDropped = 0;
    std::string pointerRoute;
    std::string touchMode;
    std::string touchRotation;
};

bool readUintProp(io_registry_entry_t entry, CFStringRef key, uint64_t &out) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!ref) return false;
    bool ok = false;
    if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
        long long signedVal = 0;
        ok = CFNumberGetValue(static_cast<CFNumberRef>(ref), kCFNumberLongLongType, &signedVal);
        if (ok) out = uint64_t(signedVal);
    } else if (CFGetTypeID(ref) == CFBooleanGetTypeID()) {
        out = CFBooleanGetValue(static_cast<CFBooleanRef>(ref)) ? 1 : 0;
        ok = true;
    }
    CFRelease(ref);
    return ok;
}

bool readBoolProp(io_registry_entry_t entry, CFStringRef key, bool &out) {
    uint64_t v = 0;
    if (!readUintProp(entry, key, v)) return false;
    out = v != 0;
    return true;
}

std::string readStringProp(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!ref) return {};
    std::string result;
    if (CFGetTypeID(ref) == CFStringGetTypeID()) {
        char buf[128]{};
        if (CFStringGetCString(static_cast<CFStringRef>(ref), buf, sizeof(buf), kCFStringEncodingUTF8))
            result = buf;
    }
    CFRelease(ref);
    return result;
}

Snapshot readService(const char *className) {
    Snapshot s{};
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(className));
    if (!svc) return s;
    s.present = true;
    readBoolProp(svc, CFSTR("VirtualTouchClientOpen"), s.clientOpen);
    readUintProp(svc, CFSTR("VirtualTouchDisplayID"), s.displayID);
    readUintProp(svc, CFSTR("VirtualTouchContactsDown"), s.contactsDown);
    readUintProp(svc, CFSTR("VirtualTouchContactsUp"), s.contactsUp);
    readUintProp(svc, CFSTR("VirtualTouchHeld"), s.held);
    readUintProp(svc, CFSTR("VirtualTouchRejected"), s.rejected);
    readUintProp(svc, CFSTR("VirtualTouchReleases"), s.releases);
    readUintProp(svc, CFSTR("TouchTaps"), s.taps);
    readUintProp(svc, CFSTR("TouchDrags"), s.drags);
    readUintProp(svc, CFSTR("TouchGestures"), s.gestures);
    readUintProp(svc, CFSTR("TouchCancels"), s.cancels);
    readUintProp(svc, CFSTR("TouchBridgeFrames"), s.bridgeFrames);
    readUintProp(svc, CFSTR("OutputNeutral"), s.outputNeutral);
    readUintProp(svc, CFSTR("TouchReports"), s.touchReports);
    readUintProp(svc, CFSTR("TouchPointerHelperEvents"), s.pointerHelperEvents);
    readUintProp(svc, CFSTR("TouchPointerRouteFallbacks"), s.pointerFallbacks);
    readUintProp(svc, CFSTR("TouchPointerDropped"), s.pointerDropped);
    s.pointerRoute = readStringProp(svc, CFSTR("TouchPointerRoute"));
    s.touchMode = readStringProp(svc, CFSTR("TouchMode"));
    s.touchRotation = readStringProp(svc, CFSTR("TouchRotation"));
    IOObjectRelease(svc);
    return s;
}

BigSurfContact::Frame makeOne(uint64_t seq, uint64_t tsNs, uint32_t id, int32_t x, int32_t y) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = 1;
    f.count = 1;
    f.contacts[0].id = id;
    f.contacts[0].x = x;
    f.contacts[0].y = y;
    f.contacts[0].flags = BigSurfContact::Tip | BigSurfContact::Confident |
        BigSurfContact::ConfidenceValid | BigSurfContact::SuppressionValid;
    return f;
}

BigSurfContact::Frame makeTwo(uint64_t seq, uint64_t tsNs,
                              uint32_t idA, int32_t ax, int32_t ay,
                              uint32_t idB, int32_t bx, int32_t by) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = 1;
    f.count = 2;
    const uint32_t ids[2] = {idA, idB};
    const int32_t xs[2] = {ax, bx};
    const int32_t ys[2] = {ay, by};
    for (unsigned i = 0; i < 2; ++i) {
        f.contacts[i].id = ids[i];
        f.contacts[i].x = xs[i];
        f.contacts[i].y = ys[i];
        f.contacts[i].flags = BigSurfContact::Tip | BigSurfContact::Confident |
            BigSurfContact::ConfidenceValid | BigSurfContact::SuppressionValid;
    }
    return f;
}

BigSurfContact::Frame makeAllUp(uint64_t seq, uint64_t tsNs) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = 1;
    f.flags = BigSurfContact::TrueAllUp;
    return f;
}

BigSurfContact::Frame makeCancelled(uint64_t seq, uint64_t tsNs) {
    BigSurfContact::Frame f{};
    f.header.capabilities = BigSurfContact::CompleteFrames | BigSurfContact::Confidence | BigSurfContact::ContactSuppression;
    f.header.sequence = seq;
    f.header.timestampNs = tsNs;
    f.header.transportGeneration = 1;
    f.flags = BigSurfContact::FrameCancelled;
    f.reason = BigSurfContact::Reason::Release;
    return f;
}

template <class Sender>
bool runTap(Sender &send, uint32_t id) {
    return send(makeOne(send.nextSeq(), send.nextTs(), id, 16000, 16000)) &&
           send(makeAllUp(send.nextSeq(), send.nextTs()));
}

template <class Sender>
bool runDrag(Sender &send, uint32_t id) {
    return send(makeOne(send.nextSeq(), send.nextTs(), id, 10000, 16000)) &&
           send(makeOne(send.nextSeq(), send.nextTs(), id, 12000, 16000)) &&
           send(makeOne(send.nextSeq(), send.nextTs(), id, 14000, 16000)) &&
           send(makeAllUp(send.nextSeq(), send.nextTs()));
}

template <class Sender>
bool runPan(Sender &send, uint32_t idA, uint32_t idB) {
    return send(makeTwo(send.nextSeq(), send.nextTs(), idA, 14000, 18000, idB, 18000, 18000)) &&
           send(makeTwo(send.nextSeq(), send.nextTs(), idA, 14000, 16000, idB, 18000, 16000)) &&
           send(makeTwo(send.nextSeq(), send.nextTs(), idA, 14000, 14000, idB, 18000, 14000)) &&
           send(makeAllUp(send.nextSeq(), send.nextTs()));
}

template <class Sender>
bool runPinch(Sender &send, uint32_t idA, uint32_t idB) {
    return send(makeTwo(send.nextSeq(), send.nextTs(), idA, 14500, 16000, idB, 17500, 16000)) &&
           send(makeTwo(send.nextSeq(), send.nextTs(), idA, 12500, 16000, idB, 19500, 16000)) &&
           send(makeTwo(send.nextSeq(), send.nextTs(), idA, 11000, 16000, idB, 21000, 16000)) &&
           send(makeAllUp(send.nextSeq(), send.nextTs()));
}

// Offline self-test run during build-lpss-hid.py and test-lpss-hid.py: exercises the
// exact wire encoding and Core state machine without opening IOKit or HID services.
bool selfTest() {
    struct LocalSink {
        BigSurfTouchOutput::Ledger ledger{};
        uint64_t bridgeFrames = 0;
        uint32_t boundDisplayID = 0;
        uint32_t lastPointerDisplayID = 0;
        bool hasTouchEndpoint() const { return true; }
        bool outputNeutral() const { return ledger.neutral(); }
        void setBoundDisplay(uint32_t id) { boundDisplayID = id; }
        void emitPointer(const BigSurfTouchOutput::Event &e) {
            BigSurfTouchOutput::Batch b{};
            if (!ledger.accept(e, b)) std::abort();
            lastPointerDisplayID = boundDisplayID;
        }
        void emitTrackpad(const BigSurfTouch::Frame &, bool) { ++bridgeFrames; }
        void emitShell(BigSurfTouch::ShellAction) {}
        void emitBinding(uint64_t) {}
        void cancelOutput() {
            const BigSurfTouchOutput::Batch b = ledger.cancel();
            if (b.count) lastPointerDisplayID = boundDisplayID;
        }
        void cancelTimer() {}
        void armTimerNs(uint64_t) {}
    } sink;

    BigSurfVirtualTouchCore::Core core{};
    const uintptr_t token = 0x1234;
    if (core.openClient(token) != BigSurfVirtualTouchCore::CallStatus::Ok) return false;

    struct LocalSender {
        BigSurfVirtualTouchCore::Core *core;
        LocalSink *sink;
        uintptr_t token;
        uint64_t seq = 0;
        uint64_t ts = 1000000ull;
        uint64_t nextSeq() { return ++seq; }
        uint64_t nextTs() { ts += kStepNs; return ts; }
        bool operator()(const BigSurfContact::Frame &f) {
            uint8_t wire[BigSurfContact::maxFrameBytes]{};
            const size_t n = BigSurfContact::encodeFrame(wire, sizeof(wire), f);
            if (!n) return false;
            return core->submitFrame(token, 7, 2360, 1640, wire, n, f.header.timestampNs, *sink) ==
                BigSurfVirtualTouchCore::CallStatus::Ok;
        }
    } sender{&core, &sink, token};

    if (!runTap(sender, 1) || !runDrag(sender, 2) || !runPan(sender, 3, 4) || !runPinch(sender, 5, 6))
        return false;
    if (core.contactsDown != 6 || core.contactsUp != 6 || core.heldCount != 0 ||
        core.gestures.counters.taps != 1 || core.gestures.counters.drags != 1 ||
        core.gestures.counters.gestures != 2 || sink.bridgeFrames != 6 ||
        sink.boundDisplayID != 7 || sink.lastPointerDisplayID != 7 ||
        core.rejected != 0 || core.releases != 0 || !sink.outputNeutral())
        return false;
    if (!core.closeClient(token, sender.nextTs(), sink) || core.releases != 0 || sink.boundDisplayID != 0)
        return false;

    // Hold drag then close: releases increments once (carrying display 7 on the release),
    // held drops to 0, boundDisplayID clears afterwards, and output neutralizes.
    if (core.openClient(token) != BigSurfVirtualTouchCore::CallStatus::Ok) return false;
    sender.seq = 0;
    sink.lastPointerDisplayID = 0;
    if (!sender(makeOne(sender.nextSeq(), sender.nextTs(), 9, 10000, 16000)) ||
        !sender(makeOne(sender.nextSeq(), sender.nextTs(), 9, 12000, 16000)))
        return false;
    if (core.heldCount != 1 || sink.outputNeutral() || sink.lastPointerDisplayID != 7) return false;
    sink.lastPointerDisplayID = 0;
    if (!core.closeClient(token, sender.nextTs(), sink)) return false;
    return core.heldCount == 0 && core.releases == 1 && sink.outputNeutral() &&
        sink.lastPointerDisplayID == 7 && sink.boundDisplayID == 0;
}

struct KernelSender {
    io_connect_t connect = IO_OBJECT_NULL;
    uint64_t displayID = 1;
    uint64_t width = 247600;
    uint64_t height = 178500;
    uint64_t seq = 0;
    uint64_t lastTs = 0;
    kern_return_t lastKr = KERN_SUCCESS;

    uint64_t nextSeq() { return ++seq; }
    uint64_t nextTs() {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now <= lastTs) now = lastTs + 1000ull;
        lastTs = now;
        return now;
    }
    void pace() const {
        struct timespec req{0, long(kStepNs)};
        nanosleep(&req, nullptr);
    }
    bool operator()(const BigSurfContact::Frame &f) {
        uint8_t wire[BigSurfContact::maxFrameBytes]{};
        const size_t n = BigSurfContact::encodeFrame(wire, sizeof(wire), f);
        if (!n) { lastKr = kIOReturnBadArgument; return false; }
        const uint64_t scalars[BigSurfVirtualTouchCore::scalarInputCount] = {displayID, width, height};
        lastKr = IOConnectCallMethod(connect, BigSurfVirtualTouchCore::selectorSubmitFrame,
                                     scalars, BigSurfVirtualTouchCore::scalarInputCount,
                                     wire, n, nullptr, nullptr, nullptr, nullptr);
        if (lastKr != KERN_SUCCESS) return false;
        pace();
        return true;
    }
};

void printSnapshotJson(const char *label, const Snapshot &s) {
    std::printf("\"%s\":{\"present\":%s,\"client_open\":%s,\"display_id\":%llu,"
                "\"contacts_down\":%llu,\"contacts_up\":%llu,\"held\":%llu,"
                "\"rejected\":%llu,\"releases\":%llu,\"taps\":%llu,\"drags\":%llu,"
                "\"gestures\":%llu,\"cancels\":%llu,\"bridge_frames\":%llu,"
                "\"output_neutral\":%llu,\"touch_reports\":%llu,"
                "\"pointer_route\":\"%s\",\"pointer_helper_events\":%llu,"
                "\"pointer_fallbacks\":%llu,\"pointer_dropped\":%llu,"
                "\"touch_mode\":\"%s\",\"touch_rotation\":\"%s\"}",
                label, s.present ? "true" : "false", s.clientOpen ? "true" : "false",
                static_cast<unsigned long long>(s.displayID),
                static_cast<unsigned long long>(s.contactsDown),
                static_cast<unsigned long long>(s.contactsUp),
                static_cast<unsigned long long>(s.held),
                static_cast<unsigned long long>(s.rejected),
                static_cast<unsigned long long>(s.releases),
                static_cast<unsigned long long>(s.taps),
                static_cast<unsigned long long>(s.drags),
                static_cast<unsigned long long>(s.gestures),
                static_cast<unsigned long long>(s.cancels),
                static_cast<unsigned long long>(s.bridgeFrames),
                static_cast<unsigned long long>(s.outputNeutral),
                static_cast<unsigned long long>(s.touchReports),
                s.pointerRoute.c_str(),
                static_cast<unsigned long long>(s.pointerHelperEvents),
                static_cast<unsigned long long>(s.pointerFallbacks),
                static_cast<unsigned long long>(s.pointerDropped),
                s.touchMode.c_str(),
                s.touchRotation.c_str());
}

bool parseUintArg(const char *text, uint64_t &out) {
    if (!text || !*text) return false;
    char *end = nullptr;
    const unsigned long long v = std::strtoull(text, &end, 0);
    if (!end || *end != '\0') return false;
    out = uint64_t(v);
    return true;
}

enum class Mode { RunAll, TapOnly, DragOnly, PanOnly, PinchOnly, Hold, Cancel, Gap, Status, SelfTest };

} // namespace

int main(int argc, char **argv) {
    Mode mode = Mode::RunAll;
    uint64_t explicitDisplay = 0, explicitWidth = 0, explicitHeight = 0;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!std::strcmp(arg, "--run")) mode = Mode::RunAll;
        else if (!std::strcmp(arg, "--tap-only")) mode = Mode::TapOnly;
        else if (!std::strcmp(arg, "--drag-only")) mode = Mode::DragOnly;
        else if (!std::strcmp(arg, "--pan-only")) mode = Mode::PanOnly;
        else if (!std::strcmp(arg, "--pinch-only")) mode = Mode::PinchOnly;
        else if (!std::strcmp(arg, "--hold")) mode = Mode::Hold;
        else if (!std::strcmp(arg, "--cancel")) mode = Mode::Cancel;
        else if (!std::strcmp(arg, "--gap")) mode = Mode::Gap;
        else if (!std::strcmp(arg, "--status")) mode = Mode::Status;
        else if (!std::strcmp(arg, "--self-test")) mode = Mode::SelfTest;
        else if (!std::strcmp(arg, "--display") && i + 1 < argc) {
            if (!parseUintArg(argv[++i], explicitDisplay) || !explicitDisplay || explicitDisplay > 0xffffffffULL) {
                std::fprintf(stderr, "invalid --display\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--width") && i + 1 < argc) {
            if (!parseUintArg(argv[++i], explicitWidth)) { std::fprintf(stderr, "invalid --width\n"); return 2; }
        } else if (!std::strcmp(arg, "--height") && i + 1 < argc) {
            if (!parseUintArg(argv[++i], explicitHeight)) { std::fprintf(stderr, "invalid --height\n"); return 2; }
        } else {
            std::fprintf(stderr,
                "usage: %s [--run|--tap-only|--drag-only|--pan-only|--pinch-only|--hold|--cancel|--gap|--status|--self-test]"
                " [--display ID] [--width W --height H]\n", argv[0]);
            return 2;
        }
    }

    if (mode == Mode::SelfTest) {
        if (!selfTest()) {
            std::fprintf(stderr, "virtual-touch-probe self-test failed\n");
            return 1;
        }
        std::printf("{\"status\":\"self_test_ok\"}\n");
        return 0;
    }

    if (mode == Mode::Status) {
        const Snapshot vt = readService(BigSurfVirtualTouchCore::serviceClassName);
        const Snapshot panel = readService("BigSurfTouchAdapter");
        std::printf("{");
        printSnapshotJson("virtual_touch", vt);
        std::printf(",");
        printSnapshotJson("panel_adapter", panel);
        std::printf("}\n");
        return vt.present ? 0 : 1;
    }

    uint64_t displayID = explicitDisplay;
    if (!displayID) {
        // Under an unattended ssh session without a GUI login CGMainDisplayID() may
        // return 0; fall back to display ID 1 so headless probe runs still bind cleanly.
        const CGDirectDisplayID mainID = CGMainDisplayID();
        displayID = mainID ? uint64_t(mainID) : 1ull;
    }
    uint64_t width = explicitWidth ? explicitWidth : 247600ull;
    uint64_t height = explicitHeight ? explicitHeight : 178500ull;
    if (explicitDisplay && !explicitWidth && !explicitHeight) {
        const size_t pxW = CGDisplayPixelsWide(CGDirectDisplayID(explicitDisplay));
        const size_t pxH = CGDisplayPixelsHigh(CGDirectDisplayID(explicitDisplay));
        if (pxW >= BigSurfVirtualTouchCore::minDimension && pxH >= BigSurfVirtualTouchCore::minDimension) {
            width = uint64_t(pxW);
            height = uint64_t(pxH);
        }
    }

    const Snapshot beforeVt = readService(BigSurfVirtualTouchCore::serviceClassName);
    const Snapshot beforePanel = readService("BigSurfTouchAdapter");

    io_service_t service = IOServiceGetMatchingService(
        MACH_PORT_NULL, IOServiceMatching(BigSurfVirtualTouchCore::serviceClassName));
    if (!service) {
        std::fprintf(stderr, "BigSurfVirtualTouch service not found\n");
        return 1;
    }

    io_connect_t connect = IO_OBJECT_NULL;
    const kern_return_t openKr = IOServiceOpen(
        service, mach_task_self(), BigSurfVirtualTouchCore::userClientType, &connect);
    IOObjectRelease(service);
    if (openKr != KERN_SUCCESS) {
        std::fprintf(stderr, "IOServiceOpen(BigSurfVirtualTouch) failed: 0x%x\n", unsigned(openKr));
        return 1;
    }

    KernelSender sender{};
    sender.connect = connect;
    sender.displayID = displayID;
    sender.width = width;
    sender.height = height;

    if (mode == Mode::Hold) {
        const bool ok = sender(makeOne(sender.nextSeq(), sender.nextTs(), 1, 10000, 16000)) &&
                        sender(makeOne(sender.nextSeq(), sender.nextTs(), 1, 12000, 16000));
        if (!ok) {
            std::fprintf(stderr, "submitFrame(--hold) failed: 0x%x\n", unsigned(sender.lastKr));
            IOServiceClose(connect);
            return 1;
        }
        std::printf("{\"status\":\"holding\",\"pid\":%d,\"display_id\":%llu,\"width\":%llu,\"height\":%llu}\n",
                    int(getpid()),
                    static_cast<unsigned long long>(displayID),
                    static_cast<unsigned long long>(width),
                    static_cast<unsigned long long>(height));
        std::fflush(stdout);
        for (;;) pause();
    }

    bool ok = false;
    switch (mode) {
    case Mode::RunAll:
        ok = runTap(sender, 1) && runDrag(sender, 2) && runPan(sender, 3, 4) && runPinch(sender, 5, 6);
        break;
    case Mode::TapOnly:
        ok = runTap(sender, 1);
        break;
    case Mode::DragOnly:
        ok = runDrag(sender, 2);
        break;
    case Mode::PanOnly:
        ok = runPan(sender, 3, 4);
        break;
    case Mode::PinchOnly:
        ok = runPinch(sender, 5, 6);
        break;
    case Mode::Cancel:
        ok = sender(makeOne(sender.nextSeq(), sender.nextTs(), 1, 10000, 16000)) &&
             sender(makeOne(sender.nextSeq(), sender.nextTs(), 1, 12000, 16000)) &&
             sender(makeCancelled(sender.nextSeq(), sender.nextTs()));
        break;
    case Mode::Gap:
        ok = sender(makeOne(sender.nextSeq(), sender.nextTs(), 1, 10000, 16000)) &&
             sender(makeOne(sender.nextSeq(), sender.nextTs(), 1, 12000, 16000)) &&
             sender(makeAllUp(sender.nextSeq() + 1, sender.nextTs()));
        break;
    default:
        break;
    }

    IOServiceClose(connect);
    if (!ok) {
        std::fprintf(stderr, "submitFrame failed: 0x%x\n", unsigned(sender.lastKr));
        return 1;
    }

    const Snapshot afterVt = readService(BigSurfVirtualTouchCore::serviceClassName);
    const Snapshot afterPanel = readService("BigSurfTouchAdapter");

    bool verdict = afterVt.present &&
        (afterVt.rejected == beforeVt.rejected) &&
        (afterVt.held == 0) &&
        (afterVt.outputNeutral == 1) &&
        !afterVt.clientOpen;
    if (mode == Mode::RunAll) {
        const uint64_t downDelta = afterVt.contactsDown - beforeVt.contactsDown;
        const uint64_t upDelta = afterVt.contactsUp - beforeVt.contactsUp;
        verdict = verdict &&
            downDelta == 6 &&
            downDelta == upDelta &&
            (afterVt.taps - beforeVt.taps) == 1 &&
            (afterVt.drags - beforeVt.drags) == 1;
        if (beforeVt.touchMode == "direct-pointer+trackpad-gestures") {
            verdict = verdict && (afterVt.gestures - beforeVt.gestures) == 2;
        }
    }

    std::printf("{\"verdict\":\"%s\",\"display_id\":%llu,\"width\":%llu,\"height\":%llu,",
                verdict ? "pass" : "fail",
                static_cast<unsigned long long>(displayID),
                static_cast<unsigned long long>(width),
                static_cast<unsigned long long>(height));
    printSnapshotJson("before", beforeVt);
    std::printf(",");
    printSnapshotJson("after", afterVt);
    std::printf(",");
    printSnapshotJson("panel_before", beforePanel);
    std::printf(",");
    printSnapshotJson("panel_after", afterPanel);
    std::printf("}\n");
    return verdict ? 0 : 1;
}
