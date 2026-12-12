// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "TouchFrames.hpp"
#include "../../SAMClients/CallbackHandoff.hpp"
#include "NativePen.hpp"
#include <IOKit/hid/IOHIDInterface.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOLocks.h>
#include <VoodooInputMessages.h>
class BigSurfTouchBridge : public IOService {
    OSDeclareDefaultStructors(BigSurfTouchBridge);
    IOService *client=nullptr;
    IORecursiveLock *clientLock=nullptr;
    bool closing=false;UInt32 maximumX=32767,maximumY=32767;
    BigSurfTouch::Frame previous{};
    UInt64 deliveredFrames=0,oneFingerFrames=0,releaseFrames=0,tapClicks=0,systemTaps=0;
    bool systemTapToClick();
    void deliver(const BigSurfTouch::Frame &,AbsoluteTime,bool button);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    bool handleOpen(IOService *,IOOptionBits,void *) override;
    void handleClose(IOService *,IOOptionBits) override;
    bool handleIsOpen(const IOService *) const override;
    void emit(const BigSurfTouch::Frame &,AbsoluteTime,bool tap);
    UInt64 framesDelivered() const;
};
