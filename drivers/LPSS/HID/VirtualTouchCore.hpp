// SPDX-License-Identifier: BSD-3-Clause
// State machine and user-client contract for BigSurfVirtualTouch, a second touch
// device instance independent of the built-in panel's BigSurfTouchAdapter (#813).
//
// A single authorized user-space frame client (Hecate or bigsurf-virtual-touch-probe)
// opens BigSurfVirtualTouchUserClient and submits {displayID, width, height} with a
// ContactWire v1 frame on selector 0. Core decodes and sequence-checks the wire frame,
// maintains contact down/up/held/release/reject counters, runs its private Gestures
// recognizer, and emits pointer, scroll, and two-or-more-finger trackpad frames to
// its own BigSurfNativeTouch and BigSurfTouchBridge sinks. Sharing BigSurfTouchAdapter
// instead would mix remote contacts into the panel's gesture arbiter, button ledger,
// and 100 ms sticky-finger timer.
#pragma once
#include "ContactWire.hpp"
#include "TouchGestures.hpp"

namespace BigSurfVirtualTouchCore {

constexpr const char *serviceClassName = "BigSurfVirtualTouch";
constexpr uint32_t userClientType = 0;
constexpr uint32_t selectorSubmitFrame = 0;
constexpr uint32_t scalarInputCount = 3;
constexpr unsigned scalarDisplayID = 0;
constexpr unsigned scalarWidth = 1;
constexpr unsigned scalarHeight = 2;

// Dimensions in [panelMinUm, panelMaxUm] are physical micrometres directly
// (matching GestureConfig::forPanel). Smaller dimensions in [minDimension, panelMinUm)
// are pixel, point, or millimetre extents and scale a 247.6 mm (11" tablet) long edge
// by the supplied aspect ratio so slop and edge bands match the bound display's shape.
constexpr uint64_t minDimension = 64;
constexpr uint64_t panelMinUm = 50000;
constexpr uint64_t panelMaxUm = 1000000;
constexpr int64_t tabletLongEdgeUm = 247600;

enum class CallStatus : uint8_t {
    Ok,
    Unsupported,
    NotPrivileged,
    ExclusiveAccess,
    NotOpen,
    BadArgument,
};

inline bool extentToMicrometres(uint64_t width, uint64_t height, int64_t &widthUm, int64_t &heightUm) {
    if (width < minDimension || height < minDimension || width > panelMaxUm || height > panelMaxUm) return false;
    if (width >= panelMinUm && height >= panelMinUm) {
        widthUm = int64_t(width);
        heightUm = int64_t(height);
        return true;
    }
    if (width >= panelMinUm || height >= panelMinUm) return false;
    if (width >= height) {
        widthUm = tabletLongEdgeUm;
        heightUm = int64_t(uint64_t(tabletLongEdgeUm) * height / width);
        if (heightUm < int64_t(panelMinUm)) heightUm = int64_t(panelMinUm);
    } else {
        heightUm = tabletLongEdgeUm;
        widthUm = int64_t(uint64_t(tabletLongEdgeUm) * width / height);
        if (widthUm < int64_t(panelMinUm)) widthUm = int64_t(panelMinUm);
    }
    return true;
}

// All mutable fields belong to one serialization domain: the owning service's
// IOCommandGate in the kext, or the single test rig on the host. Kept inside the
// service instance rather than on a thread stack because FrameHistory and scratchWire
// together exceed 3 KB against the kext's 4096-byte frame limit.
struct Core {
    uintptr_t ownerToken = 0;
    uint32_t displayID = 0;
    uint32_t boundWidth = 0, boundHeight = 0;

    BigSurfContact::FrameHistory history{};
    BigSurfContact::Frame scratchWire{};
    BigSurfTouch::Gestures gestures{};

    // Gestures runs on the producer's monotonic nanosecond clock so tap, hold, chord,
    // and flick windows reflect frame timestamps rather than IPC scheduling jitter.
    // Timer deadlines are translated to relative waits from kernelUptimeNs because the
    // producer's clock origin (for example zero in synthetic frames or CLOCK_MONOTONIC_RAW
    // across sleep) need not equal XNU clock_get_uptime().
    uint64_t gestureNowNs = 0;
    uint64_t timerBaseFrameNs = 0;
    uint64_t timerBaseUptimeNs = 0;
    uint64_t nextTimerWaitNs = 0;

    uint32_t heldIds[BigSurfContact::maxContacts]{};
    uint32_t heldCount = 0;
    bool awaitingNeutral = false;

    uint64_t contactsDown = 0;
    uint64_t contactsUp = 0;
    uint64_t rejected = 0;
    uint64_t releases = 0;

    static CallStatus admit(uint32_t type, bool privileged) {
        if (type != userClientType) return CallStatus::Unsupported;
        return privileged ? CallStatus::Ok : CallStatus::NotPrivileged;
    }

    // Applies one setting string as BigSurfTouchAdapter does, while keeping TouchRotation
    // fixed at 0 because remote frames arrive in the bound display's logical orientation (#815).
    bool applySetting(const char *key, const char *value) {
        if (!key || !value) return false;
        if (BigSurfTouch::equal(key, "TouchRotation")) return BigSurfTouch::equal(value, "0");
        return BigSurfTouch::applySetting(gestures.wanted, gestures.requested, key, value);
    }

    // Caller holds the command gate. Admits at most one open client at a time.
    CallStatus openClient(uintptr_t clientToken) {
        if (!clientToken) return CallStatus::BadArgument;
        if (ownerToken) return CallStatus::ExclusiveAccess;
        ownerToken = clientToken;
        displayID = 0;
        boundWidth = boundHeight = 0;
        history.resetSession();
        gestureNowNs = 0;
        timerBaseFrameNs = timerBaseUptimeNs = nextTimerWaitNs = 0;
        awaitingNeutral = false;
        return CallStatus::Ok;
    }

    // Caller holds the command gate. Invoked from clientClose() and clientDied();
    // repeated calls for an already-closed client token are no-ops.
    template <class OutputSink>
    bool closeClient(uintptr_t clientToken, uint64_t kernelUptimeNs, OutputSink &sink) {
        if (!ownerToken || ownerToken != clientToken) return false;
        releaseHeld(kernelUptimeNs, /*rearmIdle=*/true, sink);
        ownerToken = 0;
        displayID = 0;
        sink.setBoundDisplay(0);
        boundWidth = boundHeight = 0;
        awaitingNeutral = false;
        return true;
    }

    // Caller holds the command gate during service stop/cleanup.
    template <class OutputSink>
    void shutdown(uint64_t kernelUptimeNs, OutputSink &sink) {
        releaseHeld(kernelUptimeNs, /*rearmIdle=*/true, sink);
        ownerToken = 0;
        displayID = 0;
        sink.setBoundDisplay(0);
        boundWidth = boundHeight = 0;
        awaitingNeutral = false;
    }

    // Caller holds the command gate. Validates {displayID, width, height} and the
    // ContactWire v1 payload before updating gesture or contact state.
    template <class OutputSink>
    CallStatus submitFrame(uintptr_t clientToken, uint64_t rawDisplayID, uint64_t rawWidth, uint64_t rawHeight,
                           const uint8_t *bytes, size_t byteLen, uint64_t kernelUptimeNs, OutputSink &sink) {
        if (!ownerToken || clientToken != ownerToken) return CallStatus::NotOpen;

        int64_t widthUm = 0, heightUm = 0;
        if (!rawDisplayID || rawDisplayID > 0xffffffffULL ||
            !extentToMicrometres(rawWidth, rawHeight, widthUm, heightUm) ||
            !BigSurfContact::decodeFrame(bytes, byteLen, scratchWire)) {
            ++rejected;
            releaseHeld(kernelUptimeNs, /*rearmIdle=*/true, sink);
            awaitingNeutral = false;
            return CallStatus::BadArgument;
        }

        const BigSurfContact::HistoryResult order = history.accept(scratchWire);
        if (order == BigSurfContact::HistoryResult::Invalid ||
            order == BigSurfContact::HistoryResult::StaleTransport ||
            order == BigSurfContact::HistoryResult::StaleSequence) {
            ++rejected;
            releaseHeld(kernelUptimeNs, /*rearmIdle=*/true, sink);
            awaitingNeutral = false;
            return CallStatus::BadArgument;
        }

        if (scratchWire.header.timestampNs > gestureNowNs) gestureNowNs = scratchWire.header.timestampNs;

        const uint32_t nextDisplay = uint32_t(rawDisplayID);
        const uint32_t nextWidth = uint32_t(rawWidth);
        const uint32_t nextHeight = uint32_t(rawHeight);
        const bool geometryChanged = boundWidth != 0 &&
            (displayID != nextDisplay || boundWidth != nextWidth || boundHeight != nextHeight);

        if (order == BigSurfContact::HistoryResult::Gap || order == BigSurfContact::HistoryResult::NewTransport) {
            const bool stillTouching = hasAnyTouching(scratchWire);
            releaseHeld(kernelUptimeNs, /*rearmIdle=*/!stillTouching, sink);
            applyGeometry(nextDisplay, nextWidth, nextHeight, widthUm, heightUm, sink);
            awaitingNeutral = stillTouching;
            return CallStatus::Ok;
        }

        if (geometryChanged && isActive(sink)) {
            const bool stillTouching = hasNonCancelledTouching(scratchWire);
            releaseHeld(kernelUptimeNs, /*rearmIdle=*/!stillTouching, sink);
            applyGeometry(nextDisplay, nextWidth, nextHeight, widthUm, heightUm, sink);
            awaitingNeutral = stillTouching;
            return CallStatus::Ok;
        }
        if (!boundWidth || geometryChanged) applyGeometry(nextDisplay, nextWidth, nextHeight, widthUm, heightUm, sink);

        if (isCancelledFrame(scratchWire)) {
            const bool stillTouching = hasNonCancelledTouching(scratchWire);
            releaseHeld(kernelUptimeNs, /*rearmIdle=*/!stillTouching, sink);
            awaitingNeutral = stillTouching;
            return CallStatus::Ok;
        }

        if (awaitingNeutral) {
            if (BigSurfContact::genuineAllUp(scratchWire)) {
                awaitingNeutral = false;
                dispatchGesture(gestures.accept(BigSurfTouch::Frame{}, gestureNowNs), kernelUptimeNs, sink);
            }
            return CallStatus::Ok;
        }

        BigSurfTouch::Frame filtered{};
        filtered.hasSuppressedContact = (scratchWire.flags & BigSurfContact::SuppressedPresent) != 0 ||
            (scratchWire.count == 0 && !(scratchWire.flags & BigSurfContact::TrueAllUp));
        for (unsigned i = 0; i < scratchWire.count; ++i) {
            const BigSurfContact::Contact &c = scratchWire.contacts[i];
            if (!activeConfidentContact(c)) continue;
            BigSurfTouch::Contact &dst = filtered.contacts[filtered.count++];
            dst.id = c.id;
            dst.x = c.x;
            dst.y = c.y;
            dst.tip = true;
            dst.confidence = true;
            dst.hasConfidence = (c.flags & BigSurfContact::ConfidenceValid) != 0;
        }

        updateHeldContacts(scratchWire, filtered);
        dispatchGesture(gestures.accept(filtered, gestureNowNs), kernelUptimeNs, sink);
        return CallStatus::Ok;
    }

    // Caller holds the command gate when IOTimerEventSource fires.
    template <class OutputSink>
    void handleTimeout(uint64_t firedUptimeNs, OutputSink &sink) {
        nextTimerWaitNs = 0;
        const uint64_t elapsed = firedUptimeNs > timerBaseUptimeNs ? (firedUptimeNs - timerBaseUptimeNs) : 0;
        const uint64_t candidate = timerBaseFrameNs + elapsed;
        if (candidate > gestureNowNs) gestureNowNs = candidate;
        dispatchGesture(gestures.timeout(gestureNowNs), firedUptimeNs, sink);
    }

    template <class PropSink>
    void publish(PropSink &props, uint64_t bridgeFrames, bool outputNeutral) const {
        BigSurfTouch::publishGestures(gestures, props);
        props.number("TouchPanelWidthUm", uint64_t(gestures.config.widthUm), 32);
        props.number("TouchPanelHeightUm", uint64_t(gestures.config.heightUm), 32);
        props.flag("VirtualTouchClientOpen", ownerToken != 0);
        props.number("VirtualTouchDisplayID", displayID, 32);
        props.number("VirtualTouchWidth", boundWidth, 32);
        props.number("VirtualTouchHeight", boundHeight, 32);
        props.number("VirtualTouchContactsDown", contactsDown, 64);
        props.number("VirtualTouchContactsUp", contactsUp, 64);
        props.number("VirtualTouchHeld", heldCount, 32);
        props.number("VirtualTouchRejected", rejected, 64);
        props.number("VirtualTouchReleases", releases, 64);
        props.number("TouchBridgeFrames", bridgeFrames, 64);
        props.number("OutputNeutral", uint32_t(outputNeutral), 32);
    }

private:
    static bool activeConfidentContact(const BigSurfContact::Contact &c) {
        if (!(c.flags & BigSurfContact::Tip)) return false;
        if (c.flags & (BigSurfContact::Suppressed | BigSurfContact::ContactCancelled)) return false;
        if ((c.flags & BigSurfContact::ConfidenceValid) && !(c.flags & BigSurfContact::Confident)) return false;
        return true;
    }

    static bool isCancelledFrame(const BigSurfContact::Frame &f) {
        if (f.flags & BigSurfContact::FrameCancelled) return true;
        for (unsigned i = 0; i < f.count; ++i)
            if (f.contacts[i].flags & BigSurfContact::ContactCancelled) return true;
        return false;
    }

    static bool hasAnyTouching(const BigSurfContact::Frame &f) {
        for (unsigned i = 0; i < f.count; ++i)
            if (f.contacts[i].flags & BigSurfContact::Tip) return true;
        return false;
    }

    static bool hasNonCancelledTouching(const BigSurfContact::Frame &f) {
        if (f.flags & BigSurfContact::FrameCancelled) return false;
        for (unsigned i = 0; i < f.count; ++i) {
            const uint16_t flags = f.contacts[i].flags;
            if ((flags & BigSurfContact::Tip) && !(flags & BigSurfContact::ContactCancelled)) return true;
        }
        return false;
    }

    static bool containsId(const uint32_t *ids, unsigned count, uint32_t id) {
        for (unsigned i = 0; i < count; ++i) if (ids[i] == id) return true;
        return false;
    }

    static const BigSurfContact::Contact *findWireContact(const BigSurfContact::Frame &f, uint32_t id) {
        for (unsigned i = 0; i < f.count; ++i) if (f.contacts[i].id == id) return &f.contacts[i];
        return nullptr;
    }

    template <class OutputSink>
    void applyGeometry(uint32_t nextDisplay, uint32_t nextWidth, uint32_t nextHeight,
                       int64_t widthUm, int64_t heightUm, OutputSink &sink) {
        displayID = nextDisplay;
        sink.setBoundDisplay(nextDisplay);
        boundWidth = nextWidth;
        boundHeight = nextHeight;
        gestures.config = BigSurfTouch::GestureConfig::forPanel(widthUm, heightUm);
        gestures.configRotation = 0;
    }

    void updateHeldContacts(const BigSurfContact::Frame &wire, const BigSurfTouch::Frame &filtered) {
        for (unsigned i = 0; i < heldCount; ++i) {
            const uint32_t oldId = heldIds[i];
            bool stillActive = false;
            for (unsigned j = 0; j < filtered.count; ++j)
                if (filtered.contacts[j].id == oldId) { stillActive = true; break; }
            if (stillActive) continue;
            // Absent IDs and explicit Tip=0 records are genuine lifts; a contact still
            // touching with Suppressed/!Confident was palm-filtered in place, not lifted.
            const BigSurfContact::Contact *raw = findWireContact(wire, oldId);
            if (!raw || !(raw->flags & BigSurfContact::Tip)) ++contactsUp;
        }
        for (unsigned j = 0; j < filtered.count; ++j) {
            if (!containsId(heldIds, heldCount, filtered.contacts[j].id)) ++contactsDown;
        }
        heldCount = filtered.count;
        for (unsigned j = 0; j < filtered.count; ++j) heldIds[j] = filtered.contacts[j].id;
    }

    template <class OutputSink>
    bool isActive(const OutputSink &sink) const {
        return heldCount > 0 ||
            (gestures.state != BigSurfTouch::GestureState::Idle &&
             gestures.state != BigSurfTouch::GestureState::Blocked) ||
            !sink.outputNeutral();
    }

    template <class OutputSink>
    void releaseHeld(uint64_t kernelUptimeNs, bool rearmIdle, OutputSink &sink) {
        const bool wasActive = isActive(sink);
        heldCount = 0;
        nextTimerWaitNs = 0;
        sink.cancelTimer();
        const BigSurfTouch::GestureOutput out = rearmIdle ? gestures.expire() : gestures.cancel();
        dispatchGesture(out, kernelUptimeNs, sink);
        sink.cancelOutput();
        if (wasActive) ++releases;
    }

    template <class OutputSink>
    void dispatchGesture(const BigSurfTouch::GestureOutput &out, uint64_t kernelUptimeNs, OutputSink &sink) {
        if (sink.hasTouchEndpoint()) gestures.counters.directPointerEvents += out.pointerCount;
        for (unsigned i = 0; i < out.pointerCount; ++i) sink.emitPointer(out.pointer[i]);
        if (out.trackpad) sink.emitTrackpad(out.trackpadFrame, out.trackpadTap);
        if (out.shell != BigSurfTouch::ShellAction::None) sink.emitShell(out.shell);
        if (out.binding) sink.emitBinding(out.binding);
        if (!out.deadline) {
            nextTimerWaitNs = 0;
            sink.cancelTimer();
            return;
        }
        const uint64_t waitNs = out.deadline > gestureNowNs ? (out.deadline - gestureNowNs) : 1000ull;
        timerBaseFrameNs = gestureNowNs;
        timerBaseUptimeNs = kernelUptimeNs;
        nextTimerWaitNs = waitNs;
        sink.armTimerNs(waitNs);
    }
};

} // namespace BigSurfVirtualTouchCore
