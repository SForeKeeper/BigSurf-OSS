// SPDX-License-Identifier: MIT
#include "BacklightParameters.hpp"
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/libkern.h>
#include <string.h>

namespace BigSurfDisplay {
void BacklightParameters::bind(const BacklightPort &port) {
    port_ = port; bound_ = port.backlight != nullptr; level_ = max_ = kind_ = 0; enabled_ = dark_ = false;
    stored_ = StoredLevel{};
}
void BacklightParameters::unbind() { port_ = BacklightPort{}; bound_ = enabled_ = dark_ = false; level_ = max_ = kind_ = 0; }
IOReturn BacklightParameters::refresh() {
    if (!bound_) return kIOReturnNotReady;
    BacklightInfo info{};
    IOReturn status = port_.info ? port_.info(port_.ctx, info) : kIOReturnUnsupported;
    if (status == kIOReturnUnsupported) {
        info = BacklightInfo{};
        status = port_.backlight(port_.ctx, false, info.level, info.max);
    }
    if (status != kIOReturnSuccess) { level_ = max_ = kind_ = 0; enabled_ = dark_ = false; return status; }
    const uint32_t level = dark_ ? level_ : info.level;   // dark: the bridge holds 0, the level is ours
    max_ = info.max; level_ = level > info.max ? info.max : level;
    enabled_ = info.enabled != 0; kind_ = info.kind;
    return kIOReturnSuccess;
}
IOReturn BacklightParameters::set(uint32_t level) {
    if (!present()) return kIOReturnNotReady;
    const uint32_t low = floor();
    uint32_t value = level > max_ ? max_ : level < low ? low : level, max = max_;
    if (dark_) { level_ = value; return kIOReturnSuccess; }   // lit again by setPower(true)
    const IOReturn status = port_.backlight(port_.ctx, true, value, max);
    if (status != kIOReturnSuccess) return status;
    if (max) max_ = max;
    level_ = value > max_ ? max_ : value;
    return kIOReturnSuccess;
}
Restored BacklightParameters::restore(bool found, const StoredLevel &stored, IOReturn &rc) {
    rc = kIOReturnSuccess;
    if (!found) return Restored::Absent;
    if (stored.max != max_ || stored.level < floor() || stored.level > max_) return Restored::Unusable;
    rc = set(stored.level);
    if (rc == kIOReturnSuccess) stored_ = stored;
    return Restored::Nvram;
}
void BacklightParameters::commit() {
    if (!present() || !port_.persist || (stored_.level == level_ && stored_.max == max_)) return;
    stored_ = StoredLevel{level_, max_};
    port_.persist(port_.ctx, stored_);
}
IOReturn BacklightParameters::setPower(bool on) {
    if (!present()) return kIOReturnNotReady;
    if (on != dark_) return kIOReturnSuccess;
    uint32_t value = on ? level_ : 0, max = max_;
    const IOReturn status = port_.backlight(port_.ctx, true, value, max);
    if (status != kIOReturnSuccess) return status;
    if (max) max_ = max;
    if (on) level_ = value > max_ ? max_ : value;
    dark_ = !on;
    return kIOReturnSuccess;
}
namespace {
constexpr char kStoredLevelKey[] = "bigsurf-backlight-level";
// kIONVRAMForceSyncNowPropertyKey (xnu IOKitKeysPrivate.h; ServiceNvram.cpp
// explains why not the rate-limited SyncNow key).
constexpr char kForceSyncNowKey[] = "IONVRAM-FORCESYNCNOW-PROPERTY";
constexpr char kStoredStartupKey[] = "bigsurf-xe-display-startup";
// found: the variable exists; out (size bytes, zeroed first) holds it when it has exactly that size.
bool loadVariable(const char *key, void *out, size_t size) {
    memset(out, 0, size);
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!options) return false;
    OSObject *value = options->copyProperty(key);
    OSData *data = OSDynamicCast(OSData, value);
    if (data && data->getLength() == size) memcpy(out, data->getBytesNoCopy(), size);
    const bool found = value != nullptr;
    if (value) value->release();
    options->release();
    return found;
}
bool saveVariable(const char *key, const void *bytes, size_t size) {
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!options) return false;
    OSData *data = OSData::withBytes(bytes, unsigned(size));
    bool ok = data && options->setProperty(key, data);
    if (data) data->release();
    if (ok) {
        OSString *sync = OSString::withCString(kForceSyncNowKey);
        ok = sync && options->setProperty(kForceSyncNowKey, sync);
        if (sync) sync->release();
    }
    options->release();
    return ok;
}
}
bool loadStoredLevel(StoredLevel &out) { return loadVariable(kStoredLevelKey, &out, sizeof out); }
bool saveStoredLevel(const StoredLevel &level) { return saveVariable(kStoredLevelKey, &level, sizeof level); }
bool loadStoredStartup(StoredStartup &out) { return loadVariable(kStoredStartupKey, &out, sizeof out); }
bool saveStoredStartup(const StoredStartup &mode) { return saveVariable(kStoredStartupKey, &mode, sizeof mode); }
}

using BigSurfDisplay::BacklightParameters;
OSDefineMetaClassAndStructors(BigSurfBacklight, IODisplayParameterHandler);

BigSurfBacklight *BigSurfBacklight::withParameters(BacklightParameters *params, IOWorkLoop *loop) {
    if (!params || !loop) return nullptr;
    auto handler = new BigSurfBacklight;
    if (handler && !handler->init()) { handler->release(); return nullptr; }
    if (handler) { handler->params_ = params; handler->loop_ = loop; }
    return handler;
}
IOReturn BigSurfBacklight::refreshAction(OSObject *, void *params, void *, void *, void *) {
    return static_cast<BacklightParameters *>(params)->refresh();
}
IOReturn BigSurfBacklight::setAction(OSObject *, void *params, void *level, void *, void *) {
    return static_cast<BacklightParameters *>(params)->set(uint32_t(uintptr_t(level)));
}
IOReturn BigSurfBacklight::commitAction(OSObject *, void *params, void *, void *, void *) {
    static_cast<BacklightParameters *>(params)->commit();
    return kIOReturnSuccess;
}
IOReturn BigSurfBacklight::powerAction(OSObject *, void *params, void *on, void *, void *) {
    return static_cast<BacklightParameters *>(params)->setPower(on != nullptr);
}
namespace {
// The three names one level serves (#45 B: CoreDisplay writes linear-brightness).
constexpr unsigned kLevelKeys = 3;
const char *const kLevelNames[kLevelKeys] = {kIODisplayBrightnessKey, kIODisplayLinearBrightnessKey,
                                             kIODisplayUsableLinearBrightnessKey};
const OSSymbol *levelKey(unsigned i) {
    return i == 0 ? gIODisplayBrightnessKey : i == 1 ? gIODisplayLinearBrightnessKey : gIODisplayUsableLinearBrightnessKey;
}
SInt32 clampLevel(uint32_t level) { return SInt32(level > 0x7fffffffU ? 0x7fffffffU : level); }
// #649: CoreDisplay's user/linear conversion pair (kIODisplayBrightnessProbeKey,
// kIODisplayLinearBrightnessProbeKey). Both carry the level range, so the
// conversion is the identity: the user level is the linear level.
constexpr unsigned kProbeKeys = 2;
const char *const kProbeNames[kProbeKeys] = {kIODisplayBrightnessProbeKey, kIODisplayLinearBrightnessProbeKey};
const OSSymbol *probeKey(unsigned i) { return i == 0 ? gIODisplayBrightnessProbeKey : gIODisplayLinearBrightnessProbeKey; }
bool isProbe(const OSSymbol *name) {
    for (unsigned i = 0; name && i < kProbeKeys; ++i) if (name->isEqualTo(kProbeNames[i])) return true;
    return false;
}
// #649: WindowServer may set the probes only on an AppleBacklightDisplay
// (com.apple.WindowServer.sb: iokit-registry-entry-class "AppleBacklightDisplay"
// allows brightness, brightness-probe, linear-brightness, linear-brightness-probe;
// "AppleDisplay" only IODisplayParameters and pscn). On any other display a probe
// write fails and CoreDisplay's RefreshUserBrightness reads a stale linear probe,
// so the pair and dsyp are published only there.
constexpr char kBacklightDisplayClass[] = "AppleBacklightDisplay";
bool backlightDisplay(const IODisplay *display) {
    const OSMetaClass *meta = display ? display->getMetaClass() : nullptr;
    return meta && !strcmp(meta->getClassName(), kBacklightDisplayClass);
}
// AppleBacklightDisplay::initPowerManagement takes display power through "dsyp"
// when the display publishes its range (kIODisplayPowerStateOff..On); without it
// power goes through "brightness" over 0..255 (fPowerUsesBrightness), which
// would set this level to 255 of 192000 on every power change.
constexpr SInt32 kPowerStateOff = 0, kPowerStateOn = 2;
}
bool BigSurfBacklight::ours(const OSSymbol *name) {
    for (unsigned i = 0; name && i < kLevelKeys; ++i) if (name->isEqualTo(kLevelNames[i])) return true;
    return false;
}
// IOFramebufferParameterHandler's pattern: copy the display's parameters, add
// ours, set the copy back.
bool BigSurfBacklight::publish() {
    if (!display_ || !params_->present()) return false;
    OSObject *old = display_->copyProperty(kIODisplayParametersKey);
    OSDictionary *current = OSDynamicCast(OSDictionary, old);
    OSDictionary *dict = current ? OSDictionary::withDictionary(current) : OSDictionary::withCapacity(4);
    if (old) old->release();
    if (!dict) return false;
    const uint32_t cap = 0x7fffffff;
    const uint32_t max = params_->maximum() > cap ? cap : params_->maximum();
    const uint32_t low = params_->floor() > max ? max : params_->floor();
    const SInt32 value = SInt32(params_->level() > max ? max : params_->level());
    bool ok = true;
    for (unsigned i = 0; ok && i < kLevelKeys; ++i)
        ok = IODisplay::addParameter(dict, levelKey(i), SInt32(low), SInt32(max)) &&
             IODisplay::setParameter(dict, levelKey(i), value);
    const bool backlight = backlightDisplay(display_);
    for (unsigned i = 0; ok && backlight && i < kProbeKeys; ++i)
        ok = IODisplay::addParameter(dict, probeKey(i), SInt32(low), SInt32(max)) &&
             IODisplay::setParameter(dict, probeKey(i), value);
    if (ok && backlight)
        ok = IODisplay::addParameter(dict, gIODisplayPowerStateKey, kPowerStateOff, kPowerStateOn) &&
             IODisplay::setParameter(dict, gIODisplayPowerStateKey, kPowerStateOn);
    ok = ok && IODisplay::addParameter(dict, gIODisplayParametersCommitKey, 0, 1) &&
         IODisplay::setParameter(dict, gIODisplayParametersCommitKey, 0);
    if (ok) display_->setProperty(kIODisplayParametersKey, dict);
    dict->release();
    return ok;
}
void BigSurfBacklight::count(const char *name) {
    for (Count &c : counts_) {
        if (!c.name[0]) strlcpy(c.name, name, sizeof c.name);
        if (!strncmp(c.name, name, sizeof c.name - 1)) { ++c.n; return; }
    }
}
void BigSurfBacklight::record(const char *name, uint32_t value, bool handled, IOReturn rc) {
    Record &r = records_[seq_ % kRecords];
    r = Record{};
    r.seq = ++seq_; r.value = value; r.handled = handled; r.rc = int32_t(rc);
    r.level = params_->level(); r.max = params_->maximum();
    strlcpy(r.name, name, sizeof r.name);
    count(name);
}
void BigSurfBacklight::publishRecords() {
    OSArray *list = OSArray::withCapacity(kRecords);
    OSDictionary *counts = OSDictionary::withCapacity(kCounted);
    if (list) {
        const uint32_t first = seq_ > kRecords ? seq_ - kRecords : 0;
        for (uint32_t s = first; s < seq_; ++s) {
            const Record &r = records_[s % kRecords];
            char line[96];
            if (r.handled)
                snprintf(line, sizeof line, "#%u %s %u -> level %u/%u rc 0x%x", r.seq, r.name, r.value, r.level, r.max,
                         unsigned(r.rc));
            else
                snprintf(line, sizeof line, "#%u %s %u unhandled", r.seq, r.name, r.value);
            if (OSString *s2 = OSString::withCString(line)) { list->setObject(s2); s2->release(); }
        }
        setProperty("BigSurfBacklightSets", list);
        list->release();
    }
    if (counts) {
        for (const Count &c : counts_) {
            if (!c.name[0]) break;
            if (OSNumber *num = OSNumber::withNumber(c.n, 32)) { counts->setObject(c.name, num); num->release(); }
        }
        setProperty("BigSurfBacklightSetCounts", counts);
        counts->release();
    }
}
// IODisplay::setProperties hands each handler the write before it walks the
// keys IODisplayParameters holds; a key no handler published goes no further.
bool BigSurfBacklight::observe(void *ctx, const OSSymbol *key, OSObject *object) {
    auto self = static_cast<BigSurfBacklight *>(ctx);
    if (!key || ours(key) || isProbe(key) || key->isEqualTo(kIODisplayPowerStateKey) ||
        key->isEqualTo(kIODisplayParametersCommitKey)) return false;
    if (OSDictionary *d = OSDynamicCast(OSDictionary, object)) object = d->getObject(gIODisplayValueKey);
    OSNumber *num = OSDynamicCast(OSNumber, object);
    self->record(key->getCStringNoCopy(), num ? num->unsigned32BitValue() : 0xffffffffU, false, kIOReturnUnsupported);
    return false;
}
IOReturn BigSurfBacklight::setProperties(OSObject *properties) {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict || !display_) return kIOReturnUnsupported;
    if (OSDictionary *inner = OSDynamicCast(OSDictionary, dict->getObject(gIODisplayParametersKey))) dict = inner;
    const uint32_t before = seq_;
    dict->iterateObjects(this, &BigSurfBacklight::observe);
    if (seq_ != before) publishRecords();
    return kIOReturnUnsupported;
}
bool BigSurfBacklight::setDisplay(IODisplay *display) {
    display_ = display;
    if (!display_) return false;
    const OSMetaClass *meta = display_->getMetaClass();
    setProperty("BigSurfBacklightDisplay", meta ? meta->getClassName() : "?");
    if (loop_->runAction(&BigSurfBacklight::refreshAction, this, params_) != kIOReturnSuccess) return false;
    return publish();
}
// IODisplay::setForKey passes the parameter's own dictionary as params; the
// level goes into all three names of the display's IODisplayParameters, so a
// read of any of them after a set of one shows the level the bridge stored.
bool BigSurfBacklight::doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) {
    (void)params;
    if (paramName && paramName->isEqualTo(kIODisplayParametersCommitKey)) {
        loop_->runAction(&BigSurfBacklight::commitAction, this, params_);
        count(kIODisplayParametersCommitKey); publishRecords();
        return true;
    }
    if (isProbe(paramName)) {
        // No bridge op: the written probe's twin takes the same value (IODisplay::setForKey
        // stores the written one), and CoreDisplay reads the twin back.
        OSObject *prop = display_ ? display_->copyProperty(kIODisplayParametersKey) : nullptr;
        OSDictionary *dict = OSDynamicCast(OSDictionary, prop);
        const SInt32 v = clampLevel(value);
        bool ok = dict != nullptr;
        for (unsigned i = 0; ok && i < kProbeKeys; ++i) ok = IODisplay::setParameter(dict, probeKey(i), v);
        if (prop) prop->release();
        count(paramName->getCStringNoCopy());
        char line[96];
        snprintf(line, sizeof line, "%s %u -> %s %u (level %u/%u)", paramName->getCStringNoCopy(), value,
                 paramName->isEqualTo(kIODisplayBrightnessProbeKey) ? kIODisplayLinearBrightnessProbeKey
                                                                     : kIODisplayBrightnessProbeKey,
                 ok ? value : 0, params_->level(), params_->maximum());
        setProperty("BigSurfBacklightProbe", line);
        publishRecords();
        return ok;
    }
    if (paramName && paramName->isEqualTo(kIODisplayPowerStateKey)) {
        // #479, #485: Off darkens the backlight, MinUsable (the dim state) and On light it at the kept level.
        const IOReturn rc = loop_->runAction(&BigSurfBacklight::powerAction, this, params_,
                                             reinterpret_cast<void *>(uintptr_t(SInt32(value) > kPowerStateOff)));
        record(kIODisplayPowerStateKey, value, true, rc);
        setProperty("BigSurfBacklightPower", params_->dark() ? "dark" : "lit");
        publishRecords();
        return true;
    }
    if (!ours(paramName)) return false;
    const IOReturn rc = loop_->runAction(&BigSurfBacklight::setAction, this, params_,
                                         reinterpret_cast<void *>(uintptr_t(value)));
    record(paramName->getCStringNoCopy(), value, true, rc);
    if (rc == kIOReturnSuccess && display_) {
        OSObject *prop = display_->copyProperty(kIODisplayParametersKey);
        if (OSDictionary *dict = OSDynamicCast(OSDictionary, prop))
            for (unsigned i = 0; i < kLevelKeys; ++i) IODisplay::setParameter(dict, levelKey(i), clampLevel(params_->level()));
        if (prop) prop->release();
    }
    publishRecords();
    return true;
}
bool BigSurfBacklight::doUpdate() {
    if (!display_ || loop_->runAction(&BigSurfBacklight::refreshAction, this, params_) != kIOReturnSuccess) return false;
    return publish();
}
