#include "FlexKeyboardHIDEventDriver.hpp"
#include "../KeyRemapRegistry.hpp"
#define super IOHIDEventDriver
OSDefineMetaClassAndStructors(FlexKeyboardHIDEventDriver, IOHIDEventDriver)

bool FlexKeyboardHIDEventDriver::handleStart(IOService* provider) {
    auto* interface = OSDynamicCast(IOHIDInterface, provider);
    IORegistryEntry* device = interface ? interface->getParentEntry(gIOServicePlane) : nullptr;
    OSData* descriptor = device ? OSDynamicCast(OSData, device->getProperty("ReportDescriptor")) : nullptr;
    if (!descriptor || !layout.parse(static_cast<const uint8_t*>(descriptor->getBytesNoCopy()), descriptor->getLength()))
        return false;
    // #885 the event driver dispatches Fn (Globe) itself as the Apple vendor
    // top-case usage; AppleVendorSupported is what IOHIDEventService reads for
    // that usage's legacy keyboard path, as on the wired cover's device.
    layout.dispatchesEvents = true;
    setProperty("AppleVendorSupported", kOSBooleanTrue);
    lock = IOLockAlloc();
    if (!lock) return false;
    if (!super::handleStart(provider)) return false;
    OSArray* elements = interface ? interface->createMatchingElements() : nullptr;
    for (unsigned i = 0; elements && i < elements->getCount(); ++i) {
        auto* e = OSDynamicCast(IOHIDElement, elements->getObject(i));
        if (e && e->getUsagePage() == TypeCover::kPageGenericDesktop &&
            e->getUsage() == TypeCover::kUsageFunctionShift) {
            fnElement = e;
            fnElement->retain();
            break;
        }
    }
    OSSafeReleaseNULL(elements);
    publishSettings();
    TypeCover::publishCopilotReadouts(this, keys.copilot, publishedCopilot, true);
    return true;
}
void FlexKeyboardHIDEventDriver::handleStop(IOService* provider) {
    if (lock) {
        AbsoluteTime now;
        clock_get_uptime(&now);
        IOLockLock(lock);
        queued = 0;
        keys.releaseAll([&](TypeCover::KeyUsage key, bool down, bool) {
            if (TypeCover::isFn(key)) return;
            noteSentinel(key, down);
            super::dispatchKeyboardEvent(now, key.page, key.usage, down, 1, 0, 0, 0);
        });
        IOLockUnlock(lock);
    }
    OSSafeReleaseNULL(fnElement);
    super::handleStop(provider);
}
void FlexKeyboardHIDEventDriver::handleInterruptReport(AbsoluteTime ts, IOMemoryDescriptor* report, IOHIDReportType type, UInt32 id) {
    // The report's key events are collected and mapped together, so the
    // Copilot chord's Shift and GUI can be withheld (FlexKeyboardMapping::report).
    if (lock) {
        IOLockLock(lock);
        queued = 0;
        inReport = true;
        IOLockUnlock(lock);
    }
    // Generic IOHIDEventDriver does not dispatch Generic Desktop Function Shift.
    if (fnElement && type == kIOHIDReportTypeInput && fnElement->getReportID() == id &&
        fnElement->getTimeStamp() == ts) {
        const bool now = fnElement->getValue() != 0;
        const bool before = fnElement->getValue(kIOHIDValueOptionsFlagPrevious) != 0;
        if (now != before)
            dispatchKeyboardEvent(ts, TypeCover::kPageGenericDesktop, TypeCover::kUsageFunctionShift, now, 1, 0, 0, 0);
    }
    super::handleInterruptReport(ts, report, type, id);
    if (lock) {
        IOLockLock(lock);
        flushLocked();
        inReport = false;
        const uint32_t actions = keys.copilot.takeActions(), last = keys.copilot.actionPresses;
        IOLockUnlock(lock);
        // #883 the Copilot key's "action" target: the touch agent performs it.
        TypeCover::sendCopilotActions(this, actions, last);
    }
}
void FlexKeyboardHIDEventDriver::free() {
    if (lock) {
        IOLockFree(lock);
        lock = nullptr;
    }
    super::free();
}
void FlexKeyboardHIDEventDriver::dispatchKeyboardEvent(AbsoluteTime ts, UInt32 page, UInt32 usage, UInt32 value, IOOptionBits flags) {
    dispatchKeyboardEvent(ts, page, usage, value, 1, 0, 0, flags);
}
void FlexKeyboardHIDEventDriver::dispatchKeyboardEvent(AbsoluteTime ts, UInt32 page, UInt32 usage, UInt32 value, UInt8 press, UInt8 longPress, UInt8 speed, IOOptionBits flags) {
    if (!lock || page > 0xffff || usage > 0xffff) {
        super::dispatchKeyboardEvent(ts, page, usage, value, press, longPress, speed, flags);
        return;
    }
    IOLockLock(lock);
    if (queued == kMaxQueued) flushLocked();
    queue[queued++] = {{{static_cast<uint16_t>(page), static_cast<uint16_t>(usage)}, value != 0}, ts, press, longPress, speed, flags};
    // Outside an input report each event is its own batch.
    if (!inReport) flushLocked();
    const uint32_t actions = inReport ? 0 : keys.copilot.takeActions(), last = keys.copilot.actionPresses;
    IOLockUnlock(lock);
    TypeCover::sendCopilotActions(this, actions, last);
}
void FlexKeyboardHIDEventDriver::flushLocked() {
    if (!queued) return;
    TypeCover::FlexKeyboardMapping::KeyEvent events[kMaxQueued];
    for (unsigned i = 0; i < queued; ++i) events[i] = queue[i].event;
    TypeCover::KeyMapping mapping;
    mapping.table = &table;
    mapping.options = options;
    UInt64 ns = 0;
    absolutetime_to_nanoseconds(queue[0].ts, &ns);
    const unsigned n = queued;
    queued = 0;
    keys.report(events, n, mapping, layout, ns, [&](TypeCover::KeyUsage key, bool down, bool, int index) {
        if (TypeCover::isFn(key)) return;
        noteSentinel(key, down);
        const Queued& q = queue[index >= 0 ? index : 0];
        if (index < 0) super::dispatchKeyboardEvent(q.ts, key.page, key.usage, down, 1, 0, 0, 0);
        else super::dispatchKeyboardEvent(q.ts, key.page, key.usage, down, q.press, q.longPress, q.speed, q.flags);
    });
    publishCopilot();
}
IOReturn FlexKeyboardHIDEventDriver::setProperties(OSObject* object) {
    auto* dict = OSDynamicCast(OSDictionary, object);
    if (!dict) return super::setProperties(object);
    OSObject* remap = dict->getObject("KeyRemap");
    OSObject* swap = dict->getObject("KeyModifierSwap");
    OSObject* row = dict->getObject("KeyFunctionRow");
    OSObject* copilot = dict->getObject("KeyCopilotTarget");
    if (!remap && !swap && !row && !copilot) return super::setProperties(object);
    if (!coverSettingWriter()) return kIOReturnNotPrivileged;
    if (!lock || dict->getCount() != 1) return kIOReturnBadArgument;
    TypeCover::RemapTable next;
    if (remap) {
        if (!TypeCover::parseRemap(remap, next)) return kIOReturnBadArgument;
    } else if (swap) {
        if (!OSDynamicCast(OSBoolean, swap)) return kIOReturnBadArgument;
    } else if (row) {
        auto* v = OSDynamicCast(OSString, row);
        if (!v || !(v->isEqualTo("standard") || v->isEqualTo("special"))) return kIOReturnBadArgument;
    }
    int target = 0;
    if (copilot) {
        auto* v = OSDynamicCast(OSString, copilot);
        target = v ? TypeCover::copilotTargetIndex(v->getCStringNoCopy()) : -1;
        if (target < 0) return kIOReturnBadArgument;
    }
    IOLockLock(lock);
    if (remap) table = next;
    else if (swap) options.swapOptionCommand = OSDynamicCast(OSBoolean, swap)->isTrue();
    else if (row) options.standardFunctionKeys = OSDynamicCast(OSString, row)->isEqualTo("standard");
    else options.copilotTarget = static_cast<uint8_t>(target);
    publishSettings();
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}
void FlexKeyboardHIDEventDriver::publishSettings() {
    TypeCover::publishKeySettings(this, table, options);
}
void FlexKeyboardHIDEventDriver::publishCopilot() {
    TypeCover::publishCopilotReadouts(this, keys.copilot, publishedCopilot);
}

// F13–F24 are used as benign sentinels by the bounded virtual-device test.
void FlexKeyboardHIDEventDriver::noteSentinel(TypeCover::KeyUsage key, bool down) {
    if (key.page != TypeCover::kPageKeyboard || key.usage < 0x68 || key.usage > 0x73) return;
    setProperty("KeyboardSentinelUsage", key.usage, 32);
    setProperty("KeyboardSentinelDown", down);
    setProperty("KeyboardSentinelEvents", ++sentinelEvents, 64);
}
