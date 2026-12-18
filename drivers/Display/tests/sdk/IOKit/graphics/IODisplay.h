// SPDX-License-Identifier: MIT
// Host stand-in for the parts of IOGraphicsFamily's IODisplay.h that
// BacklightParameters.cpp uses (#45 I4). Parameter dictionaries hold, per
// parameter, a dictionary with "min", "max" and "value" numbers, as
// IODisplay::addParameter / setParameter build them.
#pragma once
#include <IOKit/graphics/IOFramebuffer.h>
#include <map>
#include <string>
#define kIODisplayParametersKey "IODisplayParameters"
#define kIODisplayBrightnessKey "brightness"
#define kIODisplayParametersCommitKey "commit"
#define kIODisplayLinearBrightnessKey "linear-brightness"
#define kIODisplayUsableLinearBrightnessKey "usable-linear-brightness"
#define kIODisplayBrightnessProbeKey "brightness-probe"
#define kIODisplayLinearBrightnessProbeKey "linear-brightness-probe"
#define kIODisplayPowerStateKey "dsyp"
class OSDictionary : public OSObject {
public:
    ~OSDictionary() override { for (auto &item : items) item.second->release(); }
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    static OSDictionary *withDictionary(const OSDictionary *other) {
        auto copy = new OSDictionary;
        for (auto &item : other->items) copy->setObject(item.first.c_str(), item.second);
        return copy;
    }
    bool setObject(const char *key, OSObject *value) {
        value->retain(); auto &slot = items[key]; if (slot) slot->release(); slot = value; return true;
    }
    OSObject *getObject(const char *key) const { auto found = items.find(key); return found == items.end() ? nullptr : found->second; }
    OSObject *getObject(const OSSymbol *key) const { return key ? getObject(key->value.c_str()) : nullptr; }
    // libkern OSDictionary::iterateObjects(refcon, callback): stops when the callback returns true.
    bool iterateObjects(void *refcon, bool (*callback)(void *, const OSSymbol *, OSObject *)) {
        for (auto &item : items) { OSSymbol key(item.first.c_str()); if (callback(refcon, &key, item.second)) return true; }
        return false;
    }
    std::map<std::string, OSObject *> items;
};
static const OSSymbol *const gIODisplayParametersKey = new OSSymbol(kIODisplayParametersKey);
static const OSSymbol *const gIODisplayBrightnessKey = new OSSymbol(kIODisplayBrightnessKey);
static const OSSymbol *const gIODisplayParametersCommitKey = new OSSymbol(kIODisplayParametersCommitKey);
static const OSSymbol *const gIODisplayLinearBrightnessKey = new OSSymbol(kIODisplayLinearBrightnessKey);
static const OSSymbol *const gIODisplayUsableLinearBrightnessKey = new OSSymbol(kIODisplayUsableLinearBrightnessKey);
static const OSSymbol *const gIODisplayBrightnessProbeKey = new OSSymbol(kIODisplayBrightnessProbeKey);
static const OSSymbol *const gIODisplayLinearBrightnessProbeKey = new OSSymbol(kIODisplayLinearBrightnessProbeKey);
static const OSSymbol *const gIODisplayPowerStateKey = new OSSymbol(kIODisplayPowerStateKey);
static const OSSymbol *const gIODisplayValueKey = new OSSymbol("value");
class IODisplay : public IOService {
public:
    static bool addParameter(OSDictionary *params, const OSSymbol *name, SInt32 min, SInt32 max) {
        auto entry = OSDictionary::withCapacity(3);
        auto lo = new OSNumber(uint64_t(int64_t(min)), 32), hi = new OSNumber(uint64_t(int64_t(max)), 32), value = new OSNumber(0, 32);
        entry->setObject("min", lo); entry->setObject("max", hi); entry->setObject("value", value);
        lo->release(); hi->release(); value->release();
        params->setObject(name->value.c_str(), entry); entry->release(); return true;
    }
    static bool setParameter(OSDictionary *params, const OSSymbol *name, SInt32 value) {
        auto entry = dynamic_cast<OSDictionary *>(params->getObject(name->value.c_str()));
        if (!entry) return false;
        auto number = new OSNumber(uint64_t(int64_t(value)), 32); entry->setObject("value", number); number->release();
        return true;
    }
};
class IODisplayParameterHandler : public IOService {
public:
    virtual bool setDisplay(IODisplay *display) = 0;
    virtual bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) = 0;
    virtual bool doDataSet(const OSSymbol *paramName, OSData *value) = 0;
    virtual bool doUpdate() = 0;
    // IORegistryEntry::setProperties: IODisplay::setProperties hands each handler the write first.
    virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }
};
