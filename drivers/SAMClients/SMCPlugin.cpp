// Kernel part of the -sam-smc VirtualSMC plugin, as BigSurfPower's -bsp-smc
// plugin, has no link-time dependency on VirtualSMC or Lilu. VirtualSMC's
// plugin interface is IOKit-level: a first-publish notification on the "APP0001" service name and
// callPlatformFunction("VirtualSMCSubmitPlugin", param1 = our service, param2 = VirtualSMCAPI::Plugin)
// (VirtualSMC kern_vsmc.cpp callPlatformFunction -> kern_keystore.cpp loadPlugin). Only the SDK
// headers are compiled; the SDK's exported helpers are not called:
// - addKey/evector::push_back would call Lilu's kern_os_realloc. The key storage is a static array
//   placed into the plugin's KeyStorage (Lilu evector: ptr, cnt, rsvd). loadPlugin erases the keys
//   that override a stock key (here FNum) from it with evector::erase, which frees the array only when
//   it empties; FNum always comes with F0Ac, F0ID and F0Mn, so it never empties (tests/SMCTests.cpp).
// - SMCValue overrides update(), the one non-inline virtual of VirtualSMCValue, and sets the fields
//   init() would set, so the binary imports no VirtualSMC or Lilu symbol.
// loadPlugin overrides a stock key in place and panics if a second plugin overrides the same one;
// BigSurfPower (-bsp-smc) overrides none and shares no key with this table (tests/SMCTests.cpp).
#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include "SMCKeys.hpp"
#include "SMCPlugin.hpp"
namespace {
using namespace BigSurfSAM;
static_assert(smc::Ui8 == SmcKeyTypeUint8 && smc::Fpe2 == SmcKeyTypeFpe2 && smc::Sp78 == SmcKeyTypeSp78 && smc::Fds == SmcKeyTypeFds, "SMC key types");
static_assert(smc::key("FNum") == SMC_MAKE_IDENTIFIER('F', 'N', 'u', 'm'), "SMC key byte order");
struct StorageView { VirtualSMCKeyValue *ptr; size_t cnt, rsvd; };
static_assert(sizeof(VirtualSMCAPI::KeyStorage) == sizeof(StorageView), "Lilu evector layout");
smc::Cache cache;
smc::Key keys[smc::MaxKeys];
unsigned keyCount;
VirtualSMCKeyValue entries[smc::MaxKeys];
VirtualSMCAPI::Plugin plugin {"SAMTelemetry", 1, VirtualSMCAPI::Version, {}, {}};
IONotifier *notifier;
IOService *submitter;
uint64_t staleAbs;
uint32_t armedFlag, submittedFlag, fanKeys;
int32_t submitResult;
class SMCValue final : public VirtualSMCValue {
    smc::Key key;
public:
    explicit SMCValue(const smc::Key &k) : key(k) {
        size = k.size; type = k.type; serializeLevel = SerializeLevel::None;
        attr = SMC_KEY_ATTRIBUTE_READ | (k.source == smc::Source::Temperature || k.source == smc::Source::FanActual ? 0 : SMC_KEY_ATTRIBUTE_CONST);
    }
    SMC_RESULT update(const SMC_DATA *src) override { memcpy(data, src, size); return SmcSuccess; }
protected:
    // Cache loads only: runs inside VirtualSMC's MMIO/PMIO emulation.
    SMC_RESULT readAccess() override { smc::read(key, cache, mach_absolute_time(), data); return SmcSuccess; }
};
bool published(void *, void *, IOService *vsmc, IONotifier *) {
    if (!vsmc || __atomic_load_n(&submittedFlag, __ATOMIC_ACQUIRE)) return false;
    const IOReturn result = vsmc->callPlatformFunction(VirtualSMCAPI::SubmitPlugin, true, submitter, &plugin, nullptr, nullptr);
    __atomic_store_n(&submitResult, int32_t(result), __ATOMIC_RELAXED);
    if (result == kIOReturnSuccess) __atomic_store_n(&submittedFlag, 1U, __ATOMIC_RELEASE);
    IOLog("SAMTelemetry: smc %s keys=%u to %s result=0x%x\n", result == kIOReturnSuccess ? "submitted" : "submission failed",
        keyCount, vsmc->getName(), result);
    return result == kIOReturnSuccess;
}
void dropValues() {
    for (unsigned i = 0; i < keyCount; ++i) {
        delete static_cast<SMCValue *>(atomic_load_explicit(&entries[i].value, memory_order_relaxed));
        atomic_store_explicit(&entries[i].value, static_cast<VirtualSMCValue *>(nullptr), memory_order_relaxed);
    }
    *reinterpret_cast<StorageView *>(&plugin.data) = StorageView {nullptr, 0, 0};
    keyCount = 0;
}
}
namespace BigSurfSAM { namespace smcplugin {
bool requested() {
    int value = 0;
    return PE_parse_boot_argn("-sam-smc", &value, sizeof(value));
}
void publish(const Sample &s) {
    if (__atomic_load_n(&armedFlag, __ATOMIC_ACQUIRE)) smc::publish(cache, s, mach_absolute_time(), staleAbs);
}
void unavailable() { smc::invalidate(cache); }
bool armed() { return __atomic_load_n(&armedFlag, __ATOMIC_ACQUIRE); }
void arm(IOService *owner, uint16_t availableSensors, bool fan) {
    if (armed() || !owner) return;
    nanoseconds_to_absolutetime(smc::StaleNS, &staleAbs);
    keyCount = smc::buildKeys(keys, availableSensors, fan);
    for (unsigned i = 0; i < keyCount; ++i) {
        SMCValue *v = new SMCValue(keys[i]);
        if (!v) { dropValues(); IOLog("SAMTelemetry: smc inactive: key allocation failed\n"); return; }
        entries[i] = VirtualSMCKeyValue::create(keys[i].name, v);
    }
    *reinterpret_cast<StorageView *>(&plugin.data) = StorageView {keyCount ? entries : nullptr, keyCount, keyCount};
    if (plugin.data.size() != keyCount || plugin.data.data() != (keyCount ? entries : nullptr)) {
        dropValues(); IOLog("SAMTelemetry: smc inactive: key storage layout\n"); return;
    }
    fanKeys = fan;
    OSDictionary *matching = IOService::nameMatching(VirtualSMCAPI::ServiceName);
    if (!matching) { dropValues(); IOLog("SAMTelemetry: smc inactive: matching allocation failed\n"); return; }
    owner->retain(); submitter = owner;
    __atomic_store_n(&armedFlag, 1U, __ATOMIC_RELEASE);
    IOLog("SAMTelemetry: smc waiting for %s keys=%u mask=0x%04x fan=%u\n", VirtualSMCAPI::ServiceName, keyCount, availableSensors, fan);
    // Fires at once if VirtualSMC is already published, else when it publishes; never without it.
    notifier = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, published, nullptr);
    matching->release();
    if (!notifier) IOLog("SAMTelemetry: smc inactive: notification failed\n");
}
void disarm() {
    smc::invalidate(cache);
    if (!armed() || __atomic_load_n(&submittedFlag, __ATOMIC_ACQUIRE)) return;
    // Not submitted: VirtualSMC never saw the keys. remove() waits for a running handler.
    if (notifier) { notifier->remove(); notifier = nullptr; }
    if (__atomic_load_n(&submittedFlag, __ATOMIC_ACQUIRE)) return;
    dropValues();
    if (submitter) { submitter->release(); submitter = nullptr; }
    __atomic_store_n(&armedFlag, 0U, __ATOMIC_RELEASE);
}
void status(char *out, size_t size) {
    const char *state = !armed() ? "waiting for sensors" : __atomic_load_n(&submittedFlag, __ATOMIC_ACQUIRE) ? "submitted" :
        !notifier ? "inactive" : __atomic_load_n(&submitResult, __ATOMIC_RELAXED) ? "submission failed" : "waiting for APP0001";
    // Temperature keys carry their SAM instance (the Telemetry Temperatures "Instance"): TZ7C:9.
    char names[smc::MaxKeys * 9 + 1] = {};
    for (unsigned i = 0; armed() && i < keyCount; ++i) {
        const uint32_t k = keys[i].name;
        char name[10];
        if (keys[i].source == smc::Source::Temperature)
            snprintf(name, sizeof(name), "%c%c%c%c:%u ", char(k), char(k >> 8), char(k >> 16), char(k >> 24), keys[i].sensor + 1U);
        else snprintf(name, sizeof(name), "%c%c%c%c ", char(k), char(k >> 8), char(k >> 16), char(k >> 24));
        strlcat(names, name, sizeof(names));
    }
    snprintf(out, size, "%s keys=%u fan=%u result=0x%x %s", state, armed() ? keyCount : 0, armed() ? fanKeys : 0,
        unsigned(__atomic_load_n(&submitResult, __ATOMIC_RELAXED)), names);
}
unsigned long long reads() { return __atomic_load_n(&cache.reads, __ATOMIC_RELAXED); }
} }
