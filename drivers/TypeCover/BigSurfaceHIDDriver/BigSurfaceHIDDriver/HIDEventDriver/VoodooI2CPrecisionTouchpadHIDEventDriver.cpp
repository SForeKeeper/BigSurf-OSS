//
//  VoodooI2CPrecisionTouchpadHIDEventDriver.cpp
//  VoodooI2CHID
//
//  Created by Alexandre on 21/09/2017.
//  Copyright © 2017 Alexandre Daoud. All rights reserved.
//

#include "VoodooI2CPrecisionTouchpadHIDEventDriver.hpp"
#include "../SurfaceHIDDevice.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>

#define super VoodooI2CMultitouchHIDEventDriver
OSDefineMetaClassAndStructors(VoodooI2CPrecisionTouchpadHIDEventDriver, VoodooI2CMultitouchHIDEventDriver);


void VoodooI2CPrecisionTouchpadHIDEventDriver::enterPrecisionTouchpadMode(const char* reason) {
    if (!configuration_lock) return;
    IOLockLock(configuration_lock);
    ready = false;
    setProperty("TouchpadConfigured",false);
    ++generation;
    configuration_requested=true;
    configuring=true;
    configuration_failed=false;
    setProperty("TouchpadConfigurationRequests", ++configuration_requests, 64);
    setProperty("TouchpadConfigurationReason", reason);
    if (!stopping && configuration_call) thread_call_enter(configuration_call);
    IOLockUnlock(configuration_lock);
}

void VoodooI2CPrecisionTouchpadHIDEventDriver::cancelConfiguration() {
    if (!configuration_lock) return;
    IOLockLock(configuration_lock);
    ready = false;
    setProperty("TouchpadConfigured",false);
    ++generation;
    configuration_requested=false;
    configuring=false;
    configuration_failed=false;
    if (configuration_call) thread_call_cancel(configuration_call);
    IOLockUnlock(configuration_lock);
}

bool VoodooI2CPrecisionTouchpadHIDEventDriver::configurationCurrent(UInt64 epoch) {
    IOLockLock(configuration_lock);
    bool current=!stopping && configuration_requested && generation==epoch;
    IOLockUnlock(configuration_lock);
    return current;
}

IOReturn VoodooI2CPrecisionTouchpadHIDEventDriver::configureReport(unsigned id, UInt64 epoch, SInt32 intensity, SInt32 threshold) {
    if(!configurationCurrent(epoch)) return kIOReturnAborted;
    using F = TypeCover::TouchpadFeatures;
    const unsigned length = features.bytes(id);
    auto* report = IOBufferMemoryDescriptor::withCapacity(length, kIODirectionNone);
    if (!report) return kIOReturnNoMemory;
    report->setLength(length);
    auto* bytes = static_cast<UInt8*>(report->getBytesNoCopy());
    bzero(bytes, length); bytes[0] = id;
    // Write-only, as Linux hid-multitouch does by default: the Type Cover never
    // answers a feature GET over SAM, so a read-modify-write left it in mouse
    // mode. A device that drops back to mouse mode is caught by its mouse reports.
    IOReturn result = kIOReturnSuccess;
    const F::Field* fields[] = { &features.mode, &features.surface, &features.buttons, &features.intensity, &features.threshold };
    const SInt32 values[] = { INPUT_MODE_TOUCHPAD, 1, 1, intensity, threshold };
    for (unsigned i=0;i<5;i++)
        if (values[i] >= 0 && fields[i]->present && fields[i]->id == id && !F::put(bytes,length,*fields[i],unsigned(values[i]))) result=kIOReturnBadArgument;
    if (!configurationCurrent(epoch)) result=kIOReturnAborted;
    if (result == kIOReturnSuccess) result = hid_device->setReport(report, kIOHIDReportTypeFeature, id);
    setProperty("TouchpadFeatureReportID", id, 8);
    setProperty("TouchpadFeatureWriteStatus", static_cast<UInt32>(result), 32);
    report->release();
    return result;
}

void VoodooI2CPrecisionTouchpadHIDEventDriver::configure(thread_call_param_t owner, thread_call_param_t) {
    auto* self=static_cast<VoodooI2CPrecisionTouchpadHIDEventDriver*>(owner);
    IOLockLock(self->configuration_lock);
    const UInt64 epoch=self->generation;
    const bool stop=self->stopping || !self->configuration_requested;
    const SInt32 intensity=self->requested_intensity, threshold=self->requested_threshold;
    IOLockUnlock(self->configuration_lock);
    if(stop) return;
    IOReturn result=self->configureReport(self->features.mode.id,epoch,intensity,threshold);
    unsigned previous=self->features.mode.id;
    const TypeCover::TouchpadFeatures::Field* fields[]={&self->features.surface,&self->features.buttons};
    for(auto* field:fields) {
        if(result!=kIOReturnSuccess) break;
        IOLockLock(self->configuration_lock);
        bool current=!self->stopping && self->configuration_requested && self->generation==epoch;
        IOLockUnlock(self->configuration_lock);
        if(!current) return;
        if(field->present && field->id!=previous && field->id!=self->features.mode.id) {
            result=self->configureReport(field->id,epoch,intensity,threshold);
            previous=field->id;
        }
    }
    // #372 settings in a report of their own. Their result never gates input:
    // the pad works at the firmware's own intensity and threshold.
    const TypeCover::TouchpadFeatures::Field* settings[]={&self->features.intensity,&self->features.threshold};
    const SInt32 wanted[]={intensity,threshold};
    unsigned written=0;
    for(unsigned i=0;i<2 && result==kIOReturnSuccess;i++) {
        const auto* field=settings[i];
        if(wanted[i]<0 || !field->present || field->id==self->features.mode.id || field->id==self->features.surface.id ||
           field->id==self->features.buttons.id || field->id==written) continue;
        if(!self->configurationCurrent(epoch)) return;
        IOReturn status=self->configureReport(field->id,epoch,intensity,threshold);
        written=field->id;
        IOLockLock(self->configuration_lock);
        ++self->setting_writes; if(status!=kIOReturnSuccess) ++self->setting_failures;
        self->setProperty("TouchpadSettingWrites",self->setting_writes,64);
        self->setProperty("TouchpadSettingFailures",self->setting_failures,64);
        self->setProperty("TouchpadSettingWriteStatus",static_cast<UInt32>(status),32);
        IOLockUnlock(self->configuration_lock);
    }
    IOLockLock(self->configuration_lock);
    if(!self->stopping && self->configuration_requested && self->generation==epoch) {
        self->ready=result==kIOReturnSuccess;
        self->configuring=false;
        self->configuration_failed=!self->ready;
        self->setProperty("TouchpadConfigured",self->ready);
        self->setProperty("TouchpadConfigurationStatus",static_cast<UInt32>(result),32);
        self->setProperty("TouchpadConfigurationGeneration",epoch,64);
    }
    IOLockUnlock(self->configuration_lock);
}

IOReturn VoodooI2CPrecisionTouchpadHIDEventDriver::setProperties(OSObject* properties) {
    OSDictionary* dict = OSDynamicCast(OSDictionary, properties);
    const char* keys[] = { "TouchpadHapticIntensity", "TouchpadButtonPressThreshold" };
    if (!dict || !configuration_lock || (!dict->getObject(keys[0]) && !dict->getObject(keys[1])))
        return super::setProperties(properties);
    if (!coverSettingWriter()) return kIOReturnNotPrivileged;
    const TypeCover::TouchpadFeatures::Field* fields[] = { &features.intensity, &features.threshold };
    SInt32 values[] = { -1, -1 };
    unsigned found = 0;
    for (unsigned i = 0; i < 2; i++) {
        OSObject* object = dict->getObject(keys[i]);
        if (!object) continue;
        OSNumber* number = OSDynamicCast(OSNumber, object);
        if (!number) return kIOReturnBadArgument;
        if (!fields[i]->present) return kIOReturnUnsupported;
        if (!TypeCover::TouchpadFeatures::inRange(*fields[i], number->unsigned32BitValue()) || number->unsigned64BitValue() > 0xff)
            return kIOReturnBadArgument;
        values[i] = SInt32(number->unsigned32BitValue());
        ++found;
    }
    if (dict->getCount() != found) return kIOReturnBadArgument;
    IOLockLock(configuration_lock);
    if (values[0] >= 0) requested_intensity = values[0];
    if (values[1] >= 0) requested_threshold = values[1];
    IOLockUnlock(configuration_lock);
    for (unsigned i = 0; i < 2; i++)
        if (values[i] >= 0) setProperty(keys[i], UInt32(values[i]), 32);
    enterPrecisionTouchpadMode("setting");
    return kIOReturnSuccess;
}

void VoodooI2CPrecisionTouchpadHIDEventDriver::drainConfiguration() {
    if(configuration_lock) {
        IOLockLock(configuration_lock); stopping=true; ready=false; ++generation; setProperty("TouchpadConfigured",false); IOLockUnlock(configuration_lock);
    }
    if(configuration_call) thread_call_cancel_wait(configuration_call);
}

bool VoodooI2CPrecisionTouchpadHIDEventDriver::willTerminate(IOService* provider, IOOptionBits options) {
    drainConfiguration();
    return super::willTerminate(provider,options);
}
void VoodooI2CPrecisionTouchpadHIDEventDriver::handleStop(IOService* provider) {
    drainConfiguration();
    super::handleStop(provider);
}
void VoodooI2CPrecisionTouchpadHIDEventDriver::free() {
    if(configuration_call) { thread_call_cancel_wait(configuration_call); thread_call_free(configuration_call); }
    if(configuration_lock) IOLockFree(configuration_lock);
    super::free();
}

void VoodooI2CPrecisionTouchpadHIDEventDriver::handleInterruptReport(AbsoluteTime timestamp, IOMemoryDescriptor *report, IOHIDReportType report_type, UInt32 report_id) {
    if (!configuration_lock) return;
    if (report_type == kIOHIDReportTypeInput)
        noteInputReport(report_id);
    IOLockLock(configuration_lock);
    const bool configured=ready, pending=configuring, failed=configuration_failed;
    IOLockUnlock(configuration_lock);
    UInt64 now;
    absolutetime_to_nanoseconds(timestamp, &now);
    const bool detectable = report_type == kIOHIDReportTypeInput && digitiser.contact_count;
    const bool touch = !detectable || report_id == digitiser.contact_count->getReportID();
    using R = TypeCover::TouchpadRecovery;
    const R::Action action = R::onReport(configured, pending, failed, touch, detectable, now,
        last_digitizer_report, last_mode_retry, mode_retried, started_at);
    switch (action) {
    case R::Action::Deliver:
        break;
    case R::Action::Drop:
        if (!configured) {
            ++ignored_unconfigured;
            if (ignored_throttle.due(now, 250000000ULL))
                setProperty("TouchpadReportsIgnoredUnconfigured", ignored_unconfigured, 64);
        }
        return;
    case R::Action::Reconfigure:
    case R::Action::ReconfigureAndReprobe:
        last_mode_retry = now;
        mode_retried = true;
        if (!configured) {
            // The last mode write failed; the device is reporting again.
            setProperty("TouchpadFailedConfigurationRetries", ++failed_retries, 64);
            enterPrecisionTouchpadMode("failed-retry");
            return;
        }
        // A touchpad that falls back to mouse mode sends its mouse report
        // instead. The Flex does this after mode writes that SAM acknowledged
        // and after a reattach that powers it up again (#74).
        setProperty("TouchpadModeRetries", ++mode_retries, 64);
        setProperty("TouchpadModeRetryReportID", report_id, 8);
        if (action == R::Action::ReconfigureAndReprobe) {
            // Later than start-up: the cover was reset. Linux re-creates the
            // children on reattach; ask the hub (rate-limited) to do the same.
            SurfaceHIDDevice* device = OSDynamicCast(SurfaceHIDDevice, hid_device);
            bool admitted = device && device->requestCoverReprobe();
            if (admitted) setProperty("TouchpadReprobeRequests", ++reprobe_requests, 64);
        }
        enterPrecisionTouchpadMode("mouse-fallback");
        return;
    }
    if (detectable) last_digitizer_report = now;

    super::handleInterruptReport(timestamp, report, report_type, report_id);
}

bool VoodooI2CPrecisionTouchpadHIDEventDriver::handleStart(IOService* provider) {
    configuration_lock=IOLockAlloc();
    if(!configuration_lock) return false;
    if (!super::handleStart(provider))
        return false;

    if (!digitiser.input_mode)
        return false;

    IOMemoryDescriptor* descriptor=nullptr;
    if(hid_device->newReportDescriptor(&descriptor)!=kIOReturnSuccess || !descriptor) return false;
    const size_t length=descriptor->getLength();
    UInt8* bytes=length && length<=16384?new UInt8[length]:nullptr;
    bool parsed=bytes && descriptor->readBytes(0,bytes,length)==length && features.parse(bytes,length);
    delete[] bytes;
    descriptor->release();
    if(!parsed) return false;
    configuration_call=thread_call_allocate_with_options(&configure,this,THREAD_CALL_PRIORITY_KERNEL,THREAD_CALL_OPTIONS_ONCE);
    if(!configuration_call) return false;
    setProperty("TouchpadConfigured",false);
    setProperty("TouchpadReportsIgnoredUnconfigured", ignored_unconfigured, 64);
    // #372 ranges for aced: absent when the descriptor has no such feature.
    if (features.intensity.present) {
        setProperty("TouchpadHapticIntensityMin", UInt32(features.intensity.min), 32);
        setProperty("TouchpadHapticIntensityMax", UInt32(features.intensity.max), 32);
    }
    if (features.threshold.present) {
        setProperty("TouchpadButtonPressThresholdMin", UInt32(features.threshold.min), 32);
        setProperty("TouchpadButtonPressThresholdMax", UInt32(features.threshold.max), 32);
    }
    {
        UInt64 now, ns;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now, &ns);
        started_at = ns;
    }
    enterPrecisionTouchpadMode("start");

    return true;
}

IOReturn VoodooI2CPrecisionTouchpadHIDEventDriver::setPowerState(unsigned long whichState, IOService* whatDevice) {
    if (whatDevice != this)
        return kIOReturnInvalid;
    if (!whichState) {
        cancelConfiguration();
        if (awake)
            awake = false;
    } else {
        if (!awake) {
            enterPrecisionTouchpadMode("power-on");
            awake = true;
        }
    }
    return kIOPMAckImplied;
}
