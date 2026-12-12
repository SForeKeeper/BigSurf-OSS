#include "SAMPowerSource.hpp"
#include <libkern/c++/OSSymbol.h>
OSDefineMetaClassAndStructors(SAMPowerSource, IOPMPowerSource)
void SAMPowerSource::publish(const BigSurfSAM::Sample &sample) {
    const BigSurfSAM::Power p = BigSurfSAM::power(sample);
    setProperty("SampleValid", p.valid);
    setExternalConnected(p.external);
    // PSR reports online only; BST reports active charging, not adapter capability.
    // Leave ExternalChargeCapable absent instead of reporting unsupported false
    // for a full battery or a firmware charge limit.
    setBatteryInstalled(p.installed);
    setIsCharging(p.valid && p.charging);
    // IOPMPowerSource has no FullyCharged setter; publish kIOPMFullyChargedKey.
    if (const OSSymbol *key = OSSymbol::withCString(kIOPMFullyChargedKey)) {
        setPSProperty(key, (p.valid && p.full) ? kOSBooleanTrue : kOSBooleanFalse);
        key->release();
    }
    setAtWarnLevel(p.valid && p.warning); setAtCriticalLevel(p.valid && p.critical);
    // An invalid sample clears previous readings. SAMTelemetry holds a transient
    // field failure (BatteryHold) and sends an invalid sample only when a
    // failing field's last good reading is older than HoldLimitNs, when it was
    // never read, or on transport loss.
    setCurrentCapacity(p.valid ? p.current : 0); setMaxCapacity(p.valid ? p.maximum : 0);
    setTimeRemaining(p.valid ? p.minutes : -1); setAmperage(p.valid ? p.amperage : 0);
    setVoltage(p.valid ? p.voltage : 0); setCycleCount(p.valid ? p.cycles : 0);
    const char *values[] = {p.valid && p.installed ? sample.info.manufacturer : "",
        p.valid && p.installed ? sample.info.model : "", p.valid && p.installed ? sample.info.serial : ""};
    for (unsigned i = 0; i < 3; ++i) {
        const OSSymbol *symbol = OSSymbol::withCString(values[i]);
        OSSymbol *value = const_cast<OSSymbol *>(symbol);
        if (!value) continue;
        if (i == 0) setManufacturer(value); else if (i == 1) setModel(value);
        else setSerial(value);
        value->release();
    }
    if (p.valid) {
        // The base setter ignores nullptr; updateStatus only copies keys, so
        // deletion must reach both stores before its change notification.
        if (properties->getObject(errorConditionKey) || getProperty(errorConditionKey)) {
            properties->removeObject(errorConditionKey);
            removeProperty(errorConditionKey);
            settingsChangedSinceUpdate = true;
        }
    } else {
        const OSSymbol *error = OSSymbol::withCString("SAM battery data unavailable");
        if (error) { setErrorCondition(const_cast<OSSymbol *>(error)); error->release(); }
    }
    updateStatus();
}
