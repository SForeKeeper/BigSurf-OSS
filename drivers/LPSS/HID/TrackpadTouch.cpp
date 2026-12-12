// SPDX-License-Identifier: GPL-3.0-or-later
#include "TrackpadTouch.hpp"
#include <IOKit/IOMessage.h>
#include <kern/clock.h>
OSDefineMetaClassAndStructors(BigSurfTouchBridge,IOService);
bool BigSurfTouchBridge::start(IOService *provider) {
    if(!IOService::start(provider))return false;
    clientLock=IORecursiveLockAlloc();if(!clientLock)return false;
    setProperty(VOODOO_INPUT_TRANSFORM_KEY,UInt32(0),32);
    const char *logicalKeys[]={"TrackpadLogicalMaxX","TrackpadLogicalMaxY"};UInt32 logical[2]={32767,32767};
    for(unsigned i=0;i<2;i++)if(auto n=OSDynamicCast(OSNumber,provider->getProperty(logicalKeys[i]))) {
        if(n->unsigned64BitValue()<16||n->unsigned64BitValue()>65535)return false;
        logical[i]=n->unsigned32BitValue();
    }
    maximumX=logical[0];maximumY=logical[1];
    setProperty(VOODOO_INPUT_LOGICAL_MAX_X_KEY,maximumX,32);setProperty(VOODOO_INPUT_LOGICAL_MAX_Y_KEY,maximumY,32);
    const char *keys[]={"TrackpadWidth","TrackpadHeight"};UInt32 dimensions[2]={10000,6500};
    for(unsigned i=0;i<2;i++)if(auto n=OSDynamicCast(OSNumber,provider->getProperty(keys[i]))) {
        if(n->unsigned64BitValue()<1000||n->unsigned64BitValue()>50000)return false;
        dimensions[i]=n->unsigned32BitValue();
    }
    setProperty(VOODOO_INPUT_PHYSICAL_MAX_X_KEY,dimensions[0],32);
    setProperty(VOODOO_INPUT_PHYSICAL_MAX_Y_KEY,dimensions[1],32);
    setProperty("TouchBridgeFrames",deliveredFrames,64);
    setProperty("TouchBridgeOneFingerFrames",oneFingerFrames,64);
    setProperty("TouchBridgeReleaseFrames",releaseFrames,64);
    setProperty("TouchBridgeTapClicks",tapClicks,64);setProperty("TouchBridgeSystemTaps",systemTaps,64);
    setProperty("VoodooInputTrackpointEnabled",kOSBooleanFalse);
    setProperty("VoodooInputSupported",kOSBooleanTrue);registerService();return true;
}
bool BigSurfTouchBridge::handleOpen(IOService *who,IOOptionBits,void *) {
    if(!clientLock||!who||who->getProperty(VOODOO_INPUT_IDENTIFIER)!=kOSBooleanTrue)return false;
    IORecursiveLockLock(clientLock);bool ok=!closing&&(!client||client==who);
    if(ok&&!client){client=who;client->retain();previous=BigSurfTouch::Frame{};}
    IORecursiveLockUnlock(clientLock);return ok;
}
void BigSurfTouchBridge::handleClose(IOService *who,IOOptionBits) {
    if(!clientLock)return;
    IORecursiveLockLock(clientLock);if(client==who){client=nullptr;who->release();previous=BigSurfTouch::Frame{};}
    IORecursiveLockUnlock(clientLock);
}
bool BigSurfTouchBridge::handleIsOpen(const IOService *who) const {
    if(!clientLock)return false;IORecursiveLockLock(clientLock);
    bool ok=client&&(!who||client==who);IORecursiveLockUnlock(clientLock);return ok;
}
// macOS's tap-to-click: the Clicking value the multitouch stack pushes to the
// trackpad driver below this bridge (VoodooInput's simulated device), as
// VoodooI2CNativeEngine reads it. Absent before a user session applies the
// Trackpad settings; then the touchscreen clicks by itself.
bool BigSurfTouchBridge::systemTapToClick() {
    OSObject *found=copyProperty("MultitouchPreferences",gIOServicePlane,kIORegistryIterateRecursively);
    bool on=false;
    if(auto prefs=OSDynamicCast(OSDictionary,found)) {
        OSObject *v=prefs->getObject("Clicking");
        if(auto b=OSDynamicCast(OSBoolean,v))on=b->getValue();
        else if(auto n=OSDynamicCast(OSNumber,v))on=n->unsigned64BitValue()!=0;
    }
    OSSafeReleaseNULL(found);return on;
}
void BigSurfTouchBridge::deliver(const BigSurfTouch::Frame &frame,AbsoluteTime time,bool button) {
    VoodooInputEvent event{};event.timestamp=time;event.contact_count=UInt8(frame.count);
    for(unsigned i=0;i<frame.count;i++) {
        auto &c=frame.contacts[i];auto &t=event.transducers[i];
        t.timestamp=time;t.type=FINGER;t.fingerType=MT2FingerType(kMT2FingerTypeIndexFinger+i%4);
        t.secondaryId=c.id;t.isValid=true;t.isTransducerActive=true;t.isPhysicalButtonDown=button;
        t.currentCoordinates.x=UInt32(uint64_t(c.x)*maximumX/32767);t.currentCoordinates.y=UInt32(uint64_t(c.y)*maximumY/32767);t.currentCoordinates.width=5;
        t.previousCoordinates=t.currentCoordinates;
        for(unsigned j=0;j<previous.count;j++)if(previous.contacts[j].id==c.id) {
            t.previousCoordinates.x=UInt32(uint64_t(previous.contacts[j].x)*maximumX/32767);t.previousCoordinates.y=UInt32(uint64_t(previous.contacts[j].y)*maximumY/32767);break;
        }
    }
    // Keep the recipient alive even if it closes reentrantly during message.
    IOService *recipient=client;recipient->retain();
    messageClient(kIOMessageVoodooInputMessage,recipient,&event,sizeof(event));recipient->release();
    ++deliveredFrames;
    if(frame.count==1)++oneFingerFrames;
    if(!frame.count)++releaseFrames;
    setProperty("TouchBridgeFrames",deliveredFrames,64);
    setProperty("TouchBridgeOneFingerFrames",oneFingerFrames,64);
    setProperty("TouchBridgeReleaseFrames",releaseFrames,64);
    if(client)previous=frame;
}
void BigSurfTouchBridge::emit(const BigSurfTouch::Frame &frame,AbsoluteTime time,bool tap) {
    if(!clientLock)return;
    // Read before taking the lock: the registry walk takes the registry lock.
    const bool click=tap&&!systemTapToClick();
    IORecursiveLockLock(clientLock);
    if(client&&!closing) {
        if(click&&previous.count) {
            // A physical press and release on the still contacts, then the lift, as a
            // Force Touch trackpad reports a click whatever its tap-to-click setting.
            const BigSurfTouch::Frame held=previous;
            deliver(held,time,true);
            if(client&&!closing)deliver(held,time,false);
            setProperty("TouchBridgeTapClicks",++tapClicks,64);
        } else if(tap)setProperty("TouchBridgeSystemTaps",++systemTaps,64);
        if(client&&!closing)deliver(frame,time,false);
    }
    IORecursiveLockUnlock(clientLock);
}
UInt64 BigSurfTouchBridge::framesDelivered() const {
    if(!clientLock)return 0;
    IORecursiveLockLock(clientLock);
    const UInt64 total=deliveredFrames;
    IORecursiveLockUnlock(clientLock);
    return total;
}
void BigSurfTouchBridge::stop(IOService *provider) {
    AbsoluteTime now;clock_get_uptime(&now);emit(BigSurfTouch::Frame{},now,false);
    if(clientLock){IORecursiveLockLock(clientLock);closing=true;IORecursiveLockUnlock(clientLock);}
    IOService::stop(provider);
}
void BigSurfTouchBridge::free() {
    if(client){client->release();client=nullptr;}
    if(clientLock){IORecursiveLockFree(clientLock);clientLock=nullptr;}IOService::free();
}
