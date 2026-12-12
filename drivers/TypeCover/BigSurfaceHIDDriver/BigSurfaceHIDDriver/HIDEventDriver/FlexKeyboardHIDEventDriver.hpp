#pragma once
#include <IOKit/hid/IOHIDEventDriver.h>
#include "../FlexKeyboardMapping.hpp"
#include "../SurfaceHIDDriver.hpp"
class FlexKeyboardHIDEventDriver : public IOHIDEventDriver {
    OSDeclareDefaultStructors(FlexKeyboardHIDEventDriver)
    IOLock* lock = nullptr;
    IOHIDElement* fnElement = nullptr;
    TypeCover::RemapTable table;
    TypeCover::KeyOptions options;
    TypeCover::KeyReportLayout layout;
    TypeCover::FlexKeyboardMapping keys;
    // One input report's key events (FlexKeyboardMapping::report), under lock.
    struct Queued { TypeCover::FlexKeyboardMapping::KeyEvent event; AbsoluteTime ts; UInt8 press, longPress, speed; IOOptionBits flags; };
    static constexpr unsigned kMaxQueued = 48;
    Queued queue[kMaxQueued] {};
    unsigned queued = 0;
    bool inReport = false;
    TypeCover::CopilotKeyState publishedCopilot;
    void flushLocked();
    void publishCopilot();
    void publishSettings();
    UInt64 sentinelEvents = 0;
    void noteSentinel(TypeCover::KeyUsage, bool);
public:
    bool handleStart(IOService*) override;
    void handleStop(IOService*) override;
    void handleInterruptReport(AbsoluteTime, IOMemoryDescriptor*, IOHIDReportType, UInt32) override;
    void free() override;
    IOReturn setProperties(OSObject*) override;
    void dispatchKeyboardEvent(AbsoluteTime, UInt32, UInt32, UInt32, IOOptionBits) override;
    void dispatchKeyboardEvent(AbsoluteTime, UInt32, UInt32, UInt32, UInt8, UInt8, UInt8, IOOptionBits) override;
};
