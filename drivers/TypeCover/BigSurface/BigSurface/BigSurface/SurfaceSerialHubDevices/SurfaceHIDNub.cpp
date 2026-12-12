//
//  SurfaceHIDNub.cpp
//  SurfaceSerialHubDevices
//
//  Created by Xavier on 2022/5/20.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDElement.h>
#include "SurfaceHIDNub.hpp"
#include "../SurfaceSerialHub/EventActivation.hpp"

#define super SurfaceSerialHubClient
OSDefineMetaClassAndStructors(SurfaceHIDNub, SurfaceSerialHubClient)

bool SurfaceHIDNub::attach(IOService* provider) {
    if (!super::attach(provider))
        return false;

    ssh = OSDynamicCast(SurfaceSerialHubDriver, provider);
    if (!ssh)
        return false;

    return true;
}

void SurfaceHIDNub::detach(IOService* provider) {
    ssh = nullptr;
    super::detach(provider);
}

bool SurfaceHIDNub::start(IOService *provider) {
    if (!super::start(provider))
        return false;
    
    SurfaceHIDDescriptor desc;
    legacy = !ssh->isAwakeOnly();
    if (!legacy || getHIDDescriptor(SurfaceLegacyKeyboardDevice, &desc) != kIOReturnSuccess) {
        legacy = false;
        if (getHIDDescriptor(SurfaceKeyboardDevice, &desc) != kIOReturnSuccess)
            return false;
    }
    LOG("HID version %d", !legacy+1);
    setProperty(SURFACE_LEGACY_HID_STRING, legacy);
    
    PMinit();
    ssh->joinPMtree(this);
    registerPowerDriver(this, myIOPMPowerStates, kIOPMNumberPowerStates);
    
    registerService();
    return true;
}

void SurfaceHIDNub::stop(IOService *provider) {
    notifyInputClosed();
    unregisterHIDEvent(target);
    PMstop();
    super::stop(provider);
}

IOReturn SurfaceHIDNub::setPowerState(unsigned long whichState, IOService *device) {
    if (device != this)
        return kIOReturnInvalid;
    return kIOPMAckImplied;
}

IOReturn SurfaceHIDNub::registerHIDEvent(OSObject *owner, EventHandler callback) {
    if (!ssh) return kIOReturnNotReady;
    Registration registration {this, owner, callback};
    return ssh->runClientRegistrationAction(&SurfaceHIDNub::registerGated, &registration);
}
IOReturn SurfaceHIDNub::registerGated(OSObject *, void *argument, void *, void *, void *) {
    Registration *r = static_cast<Registration *>(argument);
    return r->nub->registerInternal(r->owner, r->handler);
}
void SurfaceHIDNub::unregisterHIDEvent(OSObject *owner) {
    if (!ssh) return;
    Registration registration {this, owner, nullptr};
    ssh->runClientRegistrationAction(&SurfaceHIDNub::unregisterGated, &registration);
}
IOReturn SurfaceHIDNub::unregisterGated(OSObject *, void *argument, void *, void *, void *) {
    Registration *r = static_cast<Registration *>(argument);
    r->nub->unregisterInternal(r->owner);
    return kIOReturnSuccess;
}
void SurfaceHIDNub::notifyInputClosed() {
    if (!ssh) return;
    ssh->runClientAction(&SurfaceHIDNub::closeGated, this);
    // The HID driver only queues the close. A caller off the SAM work loop
    // waits for it, so held keys are released while the children are live; on
    // that work loop the wait could deadlock against a pending HID request.
    if (!ssh->holdsWorkLoop()) messageClients(kSurfaceHIDMessageInputDrain);
}
void SurfaceHIDNub::notifyInputOpened() {
    if (!ssh) return;
    // Open the HID driver's session first, so no report is dropped once the
    // nub resumes delivery on the SAM gate.
    messageClients(kSurfaceHIDMessageInputOpen);
    ssh->runClientAction(&SurfaceHIDNub::openGated, this);
}
void SurfaceHIDNub::noteDriverStart(const char *stage, IOReturn status, const char *detail) {
    if (stage && !strcmp(stage, "starting")) {
        setProperty("SurfaceHIDStartAttempts", ++driver_start_attempts, 32);
        setProperty("SurfaceHIDDriverStarted", false);
        return;
    }
    driver_started = !stage;
    setProperty("SurfaceHIDDriverStarted", driver_started);
    if (!stage) {
        removeProperty("SurfaceHIDStartFailure");
        removeProperty("SurfaceHIDStartStatus");
        removeProperty("SurfaceHIDStartDetail");
        return;
    }
    setProperty("SurfaceHIDStartFailure", stage);
    setProperty("SurfaceHIDStartStatus", static_cast<UInt32>(status), 32);
    if (detail) setProperty("SurfaceHIDStartDetail", detail);
    else removeProperty("SurfaceHIDStartDetail");
    IOLog("SurfaceHIDNub: SurfaceHIDDriver start failed at %s (%s) status %#x\n", stage, detail ? detail : "-", status);
}
void SurfaceHIDNub::noteDriverStopped() {
    driver_started = false;
    setProperty("SurfaceHIDDriverStarted", false);
}
void SurfaceHIDNub::endDriverStart() {
    if (start_gate.endStart() && ssh) ssh->requestLifecyclePass();
}
bool SurfaceHIDNub::requestCoverReprobe() {
    // Only a fully started driver: during start the hub would defer removal.
    return ssh && !hot_removed && driver_started && ssh->requestCoverReprobe();
}
bool SurfaceHIDNub::requestTouchpadRetry() {
    return ssh && !hot_removed && driver_started && ssh->requestCoverReprobe(false);
}
IOReturn SurfaceHIDNub::openGated(OSObject *, void *argument, void *, void *, void *) {
    SurfaceHIDNub *nub = static_cast<SurfaceHIDNub *>(argument);
    if (nub->handler && nub->target) nub->input_closed = false;
    return kIOReturnSuccess;
}
IOReturn SurfaceHIDNub::closeGated(OSObject *, void *argument, void *, void *, void *) {
    SurfaceHIDNub *nub = static_cast<SurfaceHIDNub *>(argument);
    nub->input_closed = true;
    if (nub->handler && nub->target) {
        nub->handler(nub->target, nub, nub->legacy ? SurfaceLegacyKeyboardDevice : SurfaceKeyboardDevice, nullptr, 0);
        if (!nub->legacy) nub->handler(nub->target, nub, SurfaceTouchpadDevice, nullptr, 0);
    }
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::registerInternal(OSObject* owner, EventHandler _handler) {
    if (!owner || !_handler)
        return kIOReturnError;
    if (target) {
        LOG("HID event already registered for a handler!");
        return kIOReturnNoResources;
    }
    
    // SurfaceHIDDriver::start has already started children, allocated reports
    // and opened InputSession before calling us. Publish the retained callback
    // before the first enable, which may deliver an immediate input event.
    return BigSurfSAM::activateEvent<IOReturn>(kIOReturnSuccess,
        [&]() { owner->retain(); target=owner; handler=_handler; input_closed=false; },
        [&]() -> IOReturn {
    IOReturn ret;
    if (legacy)
        ret = ssh->registerEvent(this, SurfaceSerialEventHostManagedV1, SSH_TC_KBD, SurfaceLegacyKeyboardDevice);
    else {
        ret = ssh->registerEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceKeyboardDevice);
        // Linux enables each HID device's events in its own probe: a touchpad
        // that refuses leaves the keyboard's events on.
        if (ret == kIOReturnSuccess) {
            touchpad_registered = true;
            touchpad_registered = ssh->registerEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceTouchpadDevice) == kIOReturnSuccess;
            setProperty("TypeCoverTouchpadEventsReady", touchpad_registered);
        }
    }
    if (ret != kIOReturnSuccess) {
        return ret;
    }
    if (!legacy && getProperty("TypeCoverPenstashPresent") == kOSBooleanTrue) {
        penstash_registered = true; // admit an event delivered during enable
        penstash_registered = ssh->registerEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfacePenstashDevice) == kIOReturnSuccess;
        setProperty("TypeCoverPenstashEventsReady", penstash_registered);
    }
    if (!legacy && getProperty("TypeCoverPairingPresent") == kOSBooleanTrue) {
        pairing_registered = true;
        pairing_registered = ssh->registerEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfacePairingDevice) == kIOReturnSuccess;
        setProperty("TypeCoverPairingEventsReady", pairing_registered);
    }
    return kIOReturnSuccess;
        },
        [&]() { unregisterInternal(owner); });
}

void SurfaceHIDNub::unregisterInternal(OSObject* owner) {
    if (!target)
        return;
    if (target == owner) {
        // An enable may have delivered key-down before returning an error.
        // Neutralize input while the retained callback is still live, then
        // revoke it before any sleeping firmware disable or final release.
        closeGated(nullptr,this,nullptr,nullptr,nullptr);
        // Clear the callback before disabling firmware events (which sleeps).
        // Once the gated action returns, no borrowed report remains in flight.
        OSObject *previous = target;
        target = nullptr;
        handler = nullptr;
        if (legacy)
            ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV1, SSH_TC_KBD, SurfaceLegacyKeyboardDevice);
        else {
            ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceKeyboardDevice);
            if (touchpad_registered) ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfaceTouchpadDevice);
            touchpad_registered = false;
            if (penstash_registered) ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfacePenstashDevice);
            penstash_registered = false;
            if (pairing_registered) ssh->unregisterEvent(this, SurfaceSerialEventHostManagedV2, SSH_TC_HID, SurfacePairingDevice);
            pairing_registered = false;
            setProperty("TypeCoverPairingEventsReady", false);
        }
        previous->release();
    } else
        LOG("HID event not registered for this handler!");
}

void SurfaceHIDNub::eventReceived(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *data_buffer, UInt16 length) {
    SurfaceHIDDeviceType device;
    if (legacy) {
        if ((cid != SSH_EVENT_CID_KBD_INPUT_GENERIC && cid != SSH_EVENT_CID_KBD_INPUT_HOTKEYS)
            || tid != SSH_TID_SECONDARY
            || iid != SurfaceLegacyKeyboardDevice)
            goto error;
        
        device = SurfaceLegacyKeyboardDevice;
    } else {
        if (tc != SSH_TC_HID || cid != SSH_EVENT_CID_HID_INPUT || tid != SSH_TID_SECONDARY)
            goto error;
        
        switch (iid) {
            case SurfaceKeyboardDevice:
                device = SurfaceKeyboardDevice;
                break;
            case SurfacePenstashDevice:
                device = SurfacePenstashDevice;
                break;
            case SurfacePairingDevice:
                if (!pairing_registered) goto error;
                device = SurfacePairingDevice;
                break;
            case SurfaceTouchpadDevice:
                device = SurfaceTouchpadDevice;
                break;
            default:
                goto error;
        }
    }
    
    if (handler && !input_closed)
        handler(target, this, device, data_buffer, length);
    return;
    
error:
    DBG_LOG("Unknown HID event with tid: %d, iid: %d, cid: %d, data_len: %d", tid, iid, cid, length);
}

IOReturn SurfaceHIDNub::getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor *desc) {
    return getDescriptorData(device, SurfaceHIDDescriptorEntry, reinterpret_cast<UInt8 *>(desc), sizeof(SurfaceHIDDescriptor));
}

IOReturn SurfaceHIDNub::getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes *attr) {
    return getDescriptorData(device, SurfaceHIDAttributesEntry, reinterpret_cast<UInt8 *>(attr), sizeof(SurfaceHIDAttributes));
}

IOReturn SurfaceHIDNub::getReportDescriptor(SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len) {
    return getDescriptorData(device, SurfaceReportDescriptorEntry, buffer, len);
}

// Linux surface_hid/surface_kbd wrap every request in ssam_retry: up to three
// attempts on a timeout or I/O error. A request the hub refused as not ready
// (PM quiesce or asleep) waits for admission, up to 5 s twice, instead of
// failing a whole driver start (kit104/105: keyboard-attach NotReady).
template<class F> static IOReturn samRetry(SurfaceSerialHubDriver *hub, F request) {
    return BigSurfSAM::retryWithAdmission<IOReturn>(kIOReturnNotReady, request,
        [](IOReturn result) { return result == kIOReturnTimeout || result == kIOReturnIOError || result == kIOReturnNotResponding; },
        [&]() { return hub && hub->waitForRequestAdmission(5000) == kIOReturnSuccess; });
}

IOReturn SurfaceHIDNub::getDescriptorData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len) {
    last_reply = {};
    IOReturn status = hot_removed ? kIOReturnNoDevice :
        legacy ? getLegacyData(device, entry, buffer, buffer_len) : getData(device, entry, buffer, buffer_len);
    if (status != kIOReturnSuccess) {
        // Rare (start-up only): identify which descriptor request failed.
        OSDictionary *failure = OSDictionary::withCapacity(16);
        if (failure) {
            bool clients = false, awake = false, stopping = false, suspended = false;
            if (ssh) ssh->copyRequestState(clients, awake, stopping, suspended);
            // Reply* describe the last SAM reply as received (legacy covers: none).
            const char *keys[] = {"Device", "Entry", "Length", "Status", "HubClientsReady", "HubAwake", "HubStopping", "HubSuspended",
                                  "ReplyStatus", "ReplyBytes", "AskedOffset", "ReplyEntry", "ReplyOffset", "ReplyLength", "ReplyEnd"};
            const UInt64 values[] = {static_cast<UInt64>(device), static_cast<UInt64>(entry), buffer_len, static_cast<UInt32>(status),
                                     clients, awake, stopping, suspended,
                                     static_cast<UInt32>(last_reply.status), last_reply.received, last_reply.asked_offset,
                                     last_reply.entry, last_reply.offset, last_reply.length, last_reply.end};
            for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
                OSNumber *number = OSNumber::withNumber(values[i], 32);
                if (number) { failure->setObject(keys[i], number); number->release(); }
            }
            OSString *check = OSString::withCString(last_reply.check ? last_reply.check : "none");
            if (check) { failure->setObject("ReplyCheck", check); check->release(); }
            setProperty("SurfaceHIDLastDescriptorFailure", failure);
            failure->release();
        }
    }
    return status;
}

IOReturn SurfaceHIDNub::getLegacyData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len) {
    return samRetry(ssh, [&] { return ssh->getResponse(SSH_TC_KBD, SSH_TID_SECONDARY, device, SSH_CID_KBD_GET_DESCRIPTOR, reinterpret_cast<UInt8 *>(&entry), 1, true, buffer, buffer_len); });
}

IOReturn SurfaceHIDNub::getData(SurfaceHIDDeviceType device, SurfaceHIDDescriptorEntryType entry, UInt8 *buffer, UInt16 buffer_len) {
    if (!buffer || !buffer_len) return kIOReturnBadArgument;
    const UInt16 slice_max = 0x76;  // Windows and Linux: 128-byte payload with the header
    UInt8 cache[SURFACE_HID_DESC_HEADER_SIZE + slice_max] {};
    SurfaceHIDDescriptorBufferHeader *chunk = reinterpret_cast<SurfaceHIDDescriptorBufferHeader *>(cache);
    size_t offset = 0;
    bool finished = false;
    while (!finished && offset < buffer_len) {
        UInt16 actual = 0;
        IOReturn status = samRetry(ssh, [&] {
            chunk->entry = entry; chunk->offset = static_cast<UInt32>(offset);
            chunk->length = slice_max; chunk->finished = false;
            return ssh->getResponseCapacity(SSH_TC_HID, SSH_TID_SECONDARY, device, SSH_CID_HID_GET_DESCRIPTOR,
                cache, SURFACE_HID_DESC_HEADER_SIZE, true, cache, sizeof(cache), &actual);
        });
        last_reply = {status, actual, static_cast<UInt32>(offset), 0, 0, 0, 0, "transport"};
        if (status != kIOReturnSuccess) return status;
        if (actual < SURFACE_HID_DESC_HEADER_SIZE) { last_reply.check = "short-header"; return kIOReturnUnderrun; }
        last_reply.entry = chunk->entry; last_reply.offset = chunk->offset;
        last_reply.length = chunk->length; last_reply.end = chunk->finished;
        BigSurfSAM::DescriptorSlice slice = BigSurfSAM::descriptorSlice(offset, chunk->offset, chunk->length, buffer_len,
            slice_max, actual - SURFACE_HID_DESC_HEADER_SIZE);
        last_reply.check = BigSurfSAM::sliceCheckName(slice.check);
        last_reply.empty_slice = BigSurfSAM::emptySliceReply(true, actual, SURFACE_HID_DESC_HEADER_SIZE,
            chunk->length, slice.check);
        if (!slice.ok) return kIOReturnBadArgument;
        finished = chunk->finished;
        memcpy(buffer + slice.offset, chunk->data, slice.copy);
        offset = slice.offset + slice.copy;
    }
    if (offset != buffer_len) { last_reply.check = "ended-early"; return kIOReturnUnderrun; }
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::getHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id, UInt8 *buffer, UInt16 len, UInt16 *actual) {
    if (!actual) return kIOReturnBadArgument;
    *actual = 0;
    if (!buffer || !len) return kIOReturnBadArgument;
    if (hot_removed) return kIOReturnNoDevice;
    if (legacy) {
        UInt8 payload = 0;
        UInt8 report[SURFACE_LEGACY_FEAT_REPORT_SIZE];
        
        if (len < SURFACE_LEGACY_FEAT_REPORT_SIZE)
            return kIOReturnNoSpace;
        
        IOReturn ret = samRetry(ssh, [&] { return ssh->getResponse(SSH_TC_KBD, SSH_TID_SECONDARY, device, SSH_CID_KBD_GET_FEAT_REPORT, &payload, 1, true, report, SURFACE_LEGACY_FEAT_REPORT_SIZE); });
        if (ret != kIOReturnSuccess)
            return ret;
        if (report[0] != report_id)
            return kIOReturnUnsupported;
        
        memcpy(buffer, report, SURFACE_LEGACY_FEAT_REPORT_SIZE);
        *actual = SURFACE_LEGACY_FEAT_REPORT_SIZE;
        return kIOReturnSuccess;
    } else
        return samRetry(ssh, [&] { return ssh->getResponseCapacity(SSH_TC_HID, SSH_TID_SECONDARY, device, SSH_CID_HID_GET_FEAT_REPORT, &report_id, 1, true, buffer, len, actual); });
}

IOReturn SurfaceHIDNub::setHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id, bool feature, UInt8 *buffer, UInt16 len) {
    if (!buffer || !len || len > SSH_MSG_CACHE_SIZE - 18 || buffer[0] != report_id) return kIOReturnBadArgument;
    if (hot_removed) return kIOReturnNoDevice;
    if (!legacy) {
        UInt8 cid = feature ? SSH_CID_HID_SET_FEAT_REPORT : SSH_CID_HID_OUT_REPORT;
        return samRetry(ssh, [&] { return ssh->submitCommandAndWaitACK(SSH_TC_HID, SSH_TID_SECONDARY, device, cid, buffer, len); });
    }
    return kIOReturnUnsupported;
}
