// SPDX-License-Identifier: GPL-2.0-or-later
// Host test for per-device IOWorkLoop isolation in SurfaceHIDDriver and
// SurfaceHIDDevice (#804).
//
// Compiles the unmodified production SurfaceHIDDevice.cpp and SurfaceHIDDriver.cpp
// against the host IOKit double in stubs/IOKit/IOService.h. Injects stalled SAM
// feature GetReport and SetReport transactions held inside a command gate on the
// target SurfaceHIDDevice's getWorkLoop() (matching IOHIDFamily
// IOHIDLibUserClient::externalMethod, 25G241) for both the 045e:0c8f Flex pairing
// channel and the 045e:0c8e / 045e:09b0 pen-stash channels, while keyboard and
// touchpad input reports arrive over SAM and platform-loop commands run.

#include <IOKit/IOService.h>
#include "../../VoodooSerial/VoodooSerial/VoodooUART/UARTTransport.hpp"
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"

// Pre-satisfy sibling driver headers so SurfaceHIDDevice.cpp and
// SurfaceHIDDriver.cpp compile unmodified without ACPI, UART, or VoodooInput.
#define SurfaceSerialHubDriver_hpp
class SurfaceSerialHubDriver : public IOService {
    OSDeclareDefaultStructors(SurfaceSerialHubDriver)
};
class SurfaceSerialHubClient : public IOService {
    OSDeclareDefaultStructors(SurfaceSerialHubClient)
public:
    virtual void eventReceived(UInt8, UInt8, UInt8, UInt8, UInt8*, UInt16) {}
};

#define VoodooI2CNativeEngine_hpp
class VoodooI2CNativeEngine : public IOService {
    OSDeclareDefaultStructors(VoodooI2CNativeEngine)
public:
    void releaseContacts() {}
};

#define VoodooI2CPrecisionTouchpadHIDEventDriver_hpp
class VoodooI2CPrecisionTouchpadHIDEventDriver : public IOService {
    OSDeclareDefaultStructors(VoodooI2CPrecisionTouchpadHIDEventDriver)
public:
    void cancelConfiguration() {}
    void enterPrecisionTouchpadMode(const char* = "request") {}
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/SurfaceHIDDevice.cpp"
#undef super
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/SurfaceHIDDriver.cpp"
#undef super
#pragma clang diagnostic pop

#include <cassert>
#include <cstdio>
#include <set>

#include "SyntheticKeyboards.hpp"

namespace {
constexpr auto& kTypeCoverKeyboardReportDesc = TestKeyboard::cover;
constexpr auto& kFlexKeyboardReportDesc = TestKeyboard::flex;

// Digitizer touchpad report descriptor with 9-byte numbered input report ID 1.
const uint8_t kTouchpadReportDesc[] = {
    0x05, 0x0d, 0x09, 0x05, 0xa1, 0x01,
    0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
    0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x08, 0x81, 0x02,
    0xc0, 0xc0
};

// Flex pen charger (045e:0c8e) descriptor with feature report 0x11 and input report 0x12.
const uint8_t kFlexPenstashReportDesc[] = {
    0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01,
    0x85, 0x11, 0x09, 0x02, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x08, 0xb1, 0x02,
    0x85, 0x12, 0x09, 0x03, 0x75, 0x08, 0x95, 0x04, 0x81, 0x02,
    0xc0
};

// Type Cover pen stash (045e:09b0) control-only descriptor with feature report 0x11.
const uint8_t kControlOnlyPenstashReportDesc[] = {
    0x06, 0x00, 0xff, 0x09, 0x01, 0xa1, 0x01,
    0x85, 0x11, 0x09, 0x02, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x06, 0xb1, 0x02,
    0xc0
};

// Flex Bluetooth OOB pairing channel (045e:0c8f, vendor page 0xFFF4) with
// feature reports 0x70 and 0x56 and input report 0x6e.
const uint8_t kFlexPairingReportDesc[] = {
    0x06, 0xf4, 0xff, 0x09, 0x01, 0xa1, 0x01,
    0x85, 0x70, 0x09, 0x02, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x10, 0xb1, 0x02,
    0x85, 0x56, 0x09, 0x03, 0x75, 0x08, 0x95, 0x10, 0xb1, 0x02,
    0x85, 0x6e, 0x09, 0x04, 0x75, 0x08, 0x95, 0x10, 0x81, 0x02,
    0xc0
};

struct EndpointConfig {
    bool present {false};
    UInt16 vendor {0x045e};
    UInt16 product {0};
    UInt16 version {0x0100};
    const uint8_t* report_desc {nullptr};
    UInt16 report_desc_len {0};
};

struct SamHoldGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool armed {false};
    SurfaceHIDDeviceType target_device {SurfaceKeyboardDevice};
    UInt8 target_report_id {0};
    bool entered {false};
    bool release {false};
    IOReturn result {kIOReturnSuccess};

    void arm(SurfaceHIDDeviceType dev, UInt8 report_id, IOReturn status = kIOReturnSuccess) {
        std::lock_guard<std::mutex> lock(mutex);
        armed = true;
        target_device = dev;
        target_report_id = report_id;
        entered = false;
        release = false;
        result = status;
    }

    bool waitEntered(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this] { return entered; });
    }

    void unblock() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            release = true;
            armed = false;
        }
        cv.notify_all();
    }

    bool intercept(SurfaceHIDDeviceType dev, UInt8 report_id, IOReturn& status_out) {
        std::unique_lock<std::mutex> lock(mutex);
        if (!armed || dev != target_device || report_id != target_report_id)
            return false;
        entered = true;
        cv.notify_all();
        cv.wait(lock, [this] { return release; });
        status_out = result;
        return true;
    }
};

struct SamTransportState {
    std::mutex config_mutex;
    std::map<SurfaceHIDDeviceType, EndpointConfig> endpoints;
    SamHoldGate hold;
    OSObject* event_target {nullptr};
    SurfaceHIDNub::EventHandler event_handler {nullptr};

    void setEndpoint(SurfaceHIDDeviceType type, UInt16 product,
                     const uint8_t* desc, size_t desc_len, bool present = true) {
        std::lock_guard<std::mutex> lock(config_mutex);
        EndpointConfig cfg;
        cfg.present = present;
        cfg.vendor = 0x045e;
        cfg.product = product;
        cfg.version = 0x0100;
        cfg.report_desc = desc;
        cfg.report_desc_len = static_cast<UInt16>(desc_len);
        endpoints[type] = cfg;
    }

    bool lookup(SurfaceHIDDeviceType type, EndpointConfig& out) {
        std::lock_guard<std::mutex> lock(config_mutex);
        auto it = endpoints.find(type);
        if (it == endpoints.end() || !it->second.present) return false;
        out = it->second;
        return true;
    }
};

SamTransportState*& activeSam() {
    static SamTransportState* state = nullptr;
    return state;
}

// Stands in for IOPlatformExpertDevice at the root of the ACPI/SSH provider chain.
class PlatformExpertRoot : public IOService {
public:
    PlatformExpertRoot() : loop_(IOWorkLoop::workLoop()) {}
    IOWorkLoop* getWorkLoop() const override { return loop_; }
    void free() override {
        OSSafeReleaseNULL(loop_);
        IOService::free();
    }
private:
    IOWorkLoop* loop_ {nullptr};
};

} // namespace

// SurfaceHIDNub methods exercised by SurfaceHIDDriver and SurfaceHIDDevice.
bool SurfaceHIDNub::attach(IOService* provider) { return IOService::attach(provider); }
void SurfaceHIDNub::detach(IOService* provider) { IOService::detach(provider); }
bool SurfaceHIDNub::start(IOService* provider) { return IOService::start(provider); }
void SurfaceHIDNub::stop(IOService* provider) { IOService::stop(provider); }
IOReturn SurfaceHIDNub::setPowerState(unsigned long, IOService*) { return kIOReturnSuccess; }

void SurfaceHIDNub::noteDriverStart(const char* stage, IOReturn status, const char* detail) {
    driver_started = (stage == nullptr && status == kIOReturnSuccess);
    if (stage) setProperty("SurfaceHIDStartFailure", stage);
    else removeProperty("SurfaceHIDStartFailure");
    if (detail) setProperty("SurfaceHIDStartDetail", detail);
}

void SurfaceHIDNub::noteDriverStopped() { driver_started = false; }
void SurfaceHIDNub::endDriverStart() { (void)start_gate.endStart(); }
bool SurfaceHIDNub::requestCoverReprobe() { return true; }
bool SurfaceHIDNub::requestTouchpadRetry() { return true; }

IOReturn SurfaceHIDNub::registerHIDEvent(OSObject* owner, EventHandler cb) {
    if (!owner || !cb || target) return kIOReturnNoResources;
    owner->retain();
    target = owner;
    handler = cb;
    input_closed = false;
    if (activeSam()) {
        activeSam()->event_target = owner;
        activeSam()->event_handler = cb;
    }
    return kIOReturnSuccess;
}

void SurfaceHIDNub::unregisterHIDEvent(OSObject* owner) {
    if (target && target == owner) {
        if (!input_closed && handler) {
            input_closed = true;
            handler(target, this, legacy ? SurfaceLegacyKeyboardDevice : SurfaceKeyboardDevice, nullptr, 0);
            if (!legacy) handler(target, this, SurfaceTouchpadDevice, nullptr, 0);
        }
        OSObject* prev = target;
        target = nullptr;
        handler = nullptr;
        if (activeSam()) {
            activeSam()->event_target = nullptr;
            activeSam()->event_handler = nullptr;
        }
        prev->release();
    }
}

void SurfaceHIDNub::eventReceived(UInt8, UInt8, UInt8 iid, UInt8, UInt8* data_buffer, UInt16 length) {
    if (handler && !input_closed)
        handler(target, this, static_cast<SurfaceHIDDeviceType>(iid), data_buffer, length);
}

IOReturn SurfaceHIDNub::getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor* desc) {
    EndpointConfig cfg;
    if (!desc || !activeSam() || !activeSam()->lookup(device, cfg))
        return kIOReturnNotFound;
    desc->desc_len = sizeof(SurfaceHIDDescriptor);
    desc->desc_type = kIOUSBDecriptorTypeHID;
    desc->hid_version = 0x0111;
    desc->country_code = 0;
    desc->num_descriptors = 1;
    desc->report_desc_type = kIOUSBDecriptorTypeReport;
    desc->report_desc_len = cfg.report_desc_len;
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes* attr) {
    EndpointConfig cfg;
    if (!attr || !activeSam() || !activeSam()->lookup(device, cfg))
        return kIOReturnNotFound;
    std::memset(attr, 0, sizeof(*attr));
    attr->length = sizeof(SurfaceHIDAttributes);
    attr->vendor = cfg.vendor;
    attr->product = cfg.product;
    attr->version = cfg.version;
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::getReportDescriptor(SurfaceHIDDeviceType device, UInt8* buffer, UInt16 len) {
    EndpointConfig cfg;
    if (!buffer || !activeSam() || !activeSam()->lookup(device, cfg) || len != cfg.report_desc_len)
        return kIOReturnBadArgument;
    std::memcpy(buffer, cfg.report_desc, len);
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::getHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id,
                                        UInt8* buffer, UInt16 len, UInt16* actual) {
    if (!buffer || !actual || !len || !activeSam()) return kIOReturnBadArgument;
    IOReturn held_status = kIOReturnSuccess;
    if (activeSam()->hold.intercept(device, report_id, held_status) && held_status != kIOReturnSuccess)
        return held_status;
    std::memset(buffer, 0xa5, len);
    buffer[0] = report_id;
    *actual = len;
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDNub::setHIDRawReport(SurfaceHIDDeviceType device, UInt8 report_id,
                                        bool, UInt8* buffer, UInt16 len) {
    if (!buffer || !len || buffer[0] != report_id || !activeSam()) return kIOReturnBadArgument;
    IOReturn held_status = kIOReturnSuccess;
    if (activeSam()->hold.intercept(device, report_id, held_status))
        return held_status;
    return kIOReturnSuccess;
}

namespace {

// Runs a synchronous GetReport or SetReport inside an IOCommandGate on the
// device's getWorkLoop(), matching IOHIDFamily IOHIDLibUserClient::externalMethod (25G241).
struct UserClientCallArgs {
    SurfaceHIDDevice* device;
    IOBufferMemoryDescriptor* report;
    IOHIDReportType type;
    UInt8 report_id;
    bool is_set;
};

IOReturn runUserClientReportGated(OSObject*, void* raw, void*, void*, void*) {
    auto* args = static_cast<UserClientCallArgs*>(raw);
    if (args->is_set)
        return args->device->setReport(args->report, args->type, args->report_id);
    return args->device->getReport(args->report, args->type, args->report_id);
}

IOReturn callUserClientReport(SurfaceHIDDevice* device, bool is_set, UInt8 report_id, size_t length) {
    IOWorkLoop* wl = device->getWorkLoop();
    assert(wl != nullptr);
    IOCommandGate* gate = IOCommandGate::commandGate(device);
    assert(wl->addEventSource(gate) == kIOReturnSuccess);
    IOBufferMemoryDescriptor* buf = IOBufferMemoryDescriptor::withCapacity(length, kIODirectionInOut);
    auto* bytes = static_cast<uint8_t*>(buf->getBytesNoCopy());
    bytes[0] = report_id;
    for (size_t i = 1; i < length; ++i) bytes[i] = static_cast<uint8_t>(i);
    UserClientCallArgs args {device, buf, kIOHIDReportTypeFeature, report_id, is_set};
    IOReturn status = gate->runAction(&runUserClientReportGated, &args);
    wl->removeEventSource(gate);
    OSSafeReleaseNULL(gate);
    OSSafeReleaseNULL(buf);
    return status;
}

IOReturn noopGatedAction(OSObject*, void* flag, void*, void*, void*) {
    *static_cast<bool*>(flag) = true;
    return kIOReturnSuccess;
}

bool platformCommandCompletes(IOWorkLoop* platform_loop) {
    // Models AppleUSBUserHCIUserClient running a Bluetooth controller command
    // on its IOCommandGate attached to IOPlatformExpertDevice's work loop (#790).
    if (!platform_loop->tryCloseGateFor(std::chrono::milliseconds(100)))
        return false;
    platform_loop->openGate();
    OSObject dummy;
    IOCommandGate* bt_gate = IOCommandGate::commandGate(&dummy);
    assert(platform_loop->addEventSource(bt_gate) == kIOReturnSuccess);
    bool ran = false;
    IOReturn r = bt_gate->runAction(&noopGatedAction, &ran);
    platform_loop->removeEventSource(bt_gate);
    OSSafeReleaseNULL(bt_gate);
    return r == kIOReturnSuccess && ran;
}

SurfaceHIDDevice* findChildByName(SurfaceHIDDriver* driver, const std::string& wanted, bool active_only = true) {
    for (IORegistryEntry* entry : driver->childrenSnapshot()) {
        auto* dev = dynamic_cast<SurfaceHIDDevice*>(entry);
        if (!dev) continue;
        if (active_only && dev->boolProperty("TypeCoverParked", false)) continue;
        if (dev->nameString() == wanted) return dev;
    }
    return nullptr;
}

void sendKeyboardAndTouchpadBurst(SurfaceHIDNub* nub, uint8_t seq_base) {
    for (uint8_t i = 0; i < 4; ++i) {
        uint8_t kbd[12] = {0x01, 0x00, static_cast<uint8_t>((i & 1) ? 0x00 : (0x04 + (seq_base + i / 2)))};
        uint8_t tpd[9] = {0x01, static_cast<uint8_t>(seq_base + i), 0x10, 0x20, 0, 0, 0, 0, 0};
        nub->eventReceived(0x15, 0x02, SurfaceKeyboardDevice, 0x00, kbd, sizeof(kbd));
        nub->eventReceived(0x15, 0x02, SurfaceTouchpadDevice, 0x00, tpd, sizeof(tpd));
    }
}

struct DriverHarness {
    SamTransportState sam;
    PlatformExpertRoot* platform {nullptr};
    SurfaceSerialHubDriver* hub {nullptr};
    SurfaceHIDNub* nub {nullptr};
    SurfaceHIDDriver* driver {nullptr};

    void configureFlexCover(UInt16 penstash_pid = 0x0c8e,
                            const uint8_t* pen_desc = kFlexPenstashReportDesc,
                            size_t pen_desc_len = sizeof(kFlexPenstashReportDesc),
                            bool with_pairing = true) {
        sam.setEndpoint(SurfaceKeyboardDevice, 0x0c8b, kFlexKeyboardReportDesc, sizeof(kFlexKeyboardReportDesc));
        sam.setEndpoint(SurfaceTouchpadDevice, 0x0c8d, kTouchpadReportDesc, sizeof(kTouchpadReportDesc));
        sam.setEndpoint(SurfacePenstashDevice, penstash_pid, pen_desc, pen_desc_len);
        sam.setEndpoint(SurfacePairingDevice, 0x0c8f, kFlexPairingReportDesc, sizeof(kFlexPairingReportDesc), with_pairing);
    }

    bool start() {
        activeSam() = &sam;
        platform = OSTypeAlloc(PlatformExpertRoot);
        hub = OSTypeAlloc(SurfaceSerialHubDriver);
        nub = OSTypeAlloc(SurfaceHIDNub);
        driver = OSTypeAlloc(SurfaceHIDDriver);
        assert(platform->init() && hub->init() && nub->init() && driver->init());
        assert(hub->attach(platform) && hub->start(platform));
        nub->setProperty(SURFACE_LEGACY_HID_STRING, false);
        assert(nub->attach(hub) && nub->start(hub));
        assert(driver->attach(nub));
        SInt32 score = 0;
        assert(driver->probe(nub, &score) == driver);
        return driver->start(nub);
    }

    void teardown(bool driver_was_started = true) {
        if (driver) {
            if (driver_was_started) driver->stop(nub);
            driver->detach(nub);
            OSSafeReleaseNULL(driver);
        }
        if (nub) {
            nub->stop(hub);
            nub->detach(hub);
            OSSafeReleaseNULL(nub);
        }
        if (hub) {
            hub->stop(platform);
            hub->detach(platform);
            OSSafeReleaseNULL(hub);
        }
        OSSafeReleaseNULL(platform);
        activeSam() = nullptr;
    }
};

// Verifies keyboard, touchpad, pen stash (045e:0c8e), and pairing (045e:0c8f)
// each own a distinct non-platform IOWorkLoop, and that holding a synchronous
// GetReport or SetReport gate on the pairing or pen-stash device delays neither
// keyboard/touchpad report delivery nor platform-loop Bluetooth commands (#804).
void verifyHeldPairingAndPenstashRequests() {
    {
        DriverHarness h;
        h.configureFlexCover();
        assert(h.start());
        assert(h.driver->boolProperty("TypeCoverPenstashPublished"));
        assert(h.driver->boolProperty("TypeCoverPairingPublished"));
        assert(h.nub->boolProperty("TypeCoverTouchpadPresent"));

        SurfaceHIDDevice* keyboard = findChildByName(h.driver, "Surface Keyboard");
        SurfaceHIDDevice* touchpad = findChildByName(h.driver, "Surface Touchpad");
        SurfaceHIDDevice* penstash = findChildByName(h.driver, "Surface Pen Stash");
        SurfaceHIDDevice* pairing = findChildByName(h.driver, "Surface Flex Pairing");
        assert(keyboard && touchpad && penstash && pairing);

        IOWorkLoop* platform_loop = h.platform->getWorkLoop();
        assert(platform_loop != nullptr);
        // SurfaceHIDDriver, SurfaceHIDNub, and SurfaceSerialHubDriver keep their
        // own loops private, so their inherited getWorkLoop() is platform_loop.
        assert(h.driver->getWorkLoop() == platform_loop);

        std::set<IOWorkLoop*> loops {
            platform_loop,
            keyboard->getWorkLoop(),
            touchpad->getWorkLoop(),
            penstash->getWorkLoop(),
            pairing->getWorkLoop(),
        };
        assert(loops.count(nullptr) == 0);
        assert(loops.size() == 5);

        size_t expected_kbd = 0;
        size_t expected_tpd = 0;

        auto verifyIsolationWhileHeld = [&](SurfaceHIDDevice* target, SurfaceHIDDeviceType type,
                                            bool is_set, UInt8 report_id, size_t length, uint8_t seq) {
            h.sam.hold.arm(type, report_id);
            std::atomic<bool> call_finished {false};
            std::atomic<IOReturn> call_status {kIOReturnError};
            std::thread client([&] {
                call_status.store(callUserClientReport(target, is_set, report_id, length),
                                  std::memory_order_release);
                call_finished.store(true, std::memory_order_release);
            });

            assert(h.sam.hold.waitEntered(std::chrono::milliseconds(2000)));
            // The client thread is blocked inside SAM while holding target's work-loop gate.
            assert(!target->getWorkLoop()->tryCloseGateFor(std::chrono::milliseconds(5)));
            assert(!call_finished.load(std::memory_order_acquire));

            // Bluetooth bridge commands on the platform loop complete without waiting.
            assert(platformCommandCompletes(platform_loop));

            // Keyboard and touchpad input reports continue to deliver while target's gate is held.
            const size_t base_kbd = expected_kbd;
            const size_t base_tpd = expected_tpd;
            sendKeyboardAndTouchpadBurst(h.nub, seq);
            expected_kbd += 4;
            expected_tpd += 4;
            assert(keyboard->waitForReportCount(expected_kbd, std::chrono::milliseconds(2000)));
            assert(touchpad->waitForReportCount(expected_tpd, std::chrono::milliseconds(2000)));
            assert(!call_finished.load(std::memory_order_acquire));
            auto kbd_reports = keyboard->deliveredReports();
            auto tpd_reports = touchpad->deliveredReports();
            for (uint8_t i = 0; i < 4; ++i) {
                const uint8_t expected_key = (i & 1) ? 0x00 : static_cast<uint8_t>(0x04 + (seq + i / 2));
                assert(kbd_reports[base_kbd + i].size() == 12);
                assert(kbd_reports[base_kbd + i][0] == 0x01 && kbd_reports[base_kbd + i][2] == expected_key);
                assert(tpd_reports[base_tpd + i].size() == 9);
                assert(tpd_reports[base_tpd + i][0] == 0x01 && tpd_reports[base_tpd + i][1] == static_cast<uint8_t>(seq + i));
            }
            assert(h.driver->message(kSurfaceHIDMessageInputDrain, h.nub) == kIOReturnSuccess);
            assert(h.driver->uintProperty("HIDInputLateReports", 0) == 0);
            assert(h.driver->uintProperty("HIDReportCallLate", 0) == 0);

            // While pen stash is stalled, a pairing-channel GetReport also completes unimpeded.
            if (type == SurfacePenstashDevice)
                assert(callUserClientReport(pairing, false, 0x70, 17) == kIOReturnSuccess);

            h.sam.hold.unblock();
            client.join();
            assert(call_status.load(std::memory_order_acquire) == kIOReturnSuccess);
            if (is_set) {
                assert(target->uintProperty("SetReportID") == report_id);
                assert(target->uintProperty("SetReportStatus", 1) == 0);
            } else {
                assert(target->uintProperty("FeatureReportID") == report_id);
                assert(target->uintProperty("FeatureReportStatus", 1) == 0);
            }
        };

        // Flex 045e:0c8f pairing-channel feature 0x70 GetReport and 0x56 SetReport held.
        verifyIsolationWhileHeld(pairing, SurfacePairingDevice, false, 0x70, 17, 0);
        verifyIsolationWhileHeld(pairing, SurfacePairingDevice, true, 0x56, 17, 4);

        // Flex 045e:0c8e pen-charger feature 0x11 GetReport and SetReport held.
        verifyIsolationWhileHeld(penstash, SurfacePenstashDevice, false, 0x11, 9, 8);
        verifyIsolationWhileHeld(penstash, SurfacePenstashDevice, true, 0x11, 9, 12);

        // Contrast check: holding the keyboard's own gate for >= 100 ms delays
        // keyboard delivery and increments HIDInputLateReports / HIDReportCallLate,
        // while leaving the touchpad's gate and the platform gate free (#863).
        {
            std::mutex hold_mutex;
            std::condition_variable hold_cv;
            bool holding = false;
            bool reports_queued = false;
            std::thread kbd_holder([&] {
                keyboard->getWorkLoop()->closeGate();
                {
                    std::lock_guard<std::mutex> lock(hold_mutex);
                    holding = true;
                }
                hold_cv.notify_all();
                {
                    std::unique_lock<std::mutex> lock(hold_mutex);
                    hold_cv.wait(lock, [&] { return reports_queued; });
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(130));
                keyboard->getWorkLoop()->openGate();
            });
            {
                std::unique_lock<std::mutex> lock(hold_mutex);
                hold_cv.wait(lock, [&] { return holding; });
            }
            assert(platformCommandCompletes(platform_loop));
            assert(touchpad->getWorkLoop()->tryCloseGateFor(std::chrono::milliseconds(20)));
            touchpad->getWorkLoop()->openGate();
            uint8_t kbd_down[12] = {0x01, 0x00, 0x05};
            uint8_t kbd_up[12] = {0x01, 0x00, 0x00};
            h.nub->eventReceived(0x15, 0x02, SurfaceKeyboardDevice, 0x00, kbd_down, sizeof(kbd_down));
            h.nub->eventReceived(0x15, 0x02, SurfaceKeyboardDevice, 0x00, kbd_up, sizeof(kbd_up));
            {
                std::lock_guard<std::mutex> lock(hold_mutex);
                reports_queued = true;
            }
            hold_cv.notify_all();
            expected_kbd += 2;
            assert(keyboard->waitForReportCount(expected_kbd, std::chrono::milliseconds(2000)));
            kbd_holder.join();
            assert(h.driver->message(kSurfaceHIDMessageInputDrain, h.nub) == kIOReturnSuccess);
            assert(h.driver->uintProperty("HIDInputLateReports") >= 2);
            assert(h.driver->uintProperty("HIDReportCallLate") >= 1);
        }

        h.teardown(true);
    }
    assert(OSObject::liveObjects().load() == 0);
    assert(IOWorkLoop::liveWorkLoops().load() == 0);
}

// Verifies control-only Type Cover pen stash (045e:09b0), cover-swap work-loop
// isolation across parked covers, and attach-failure work-loop cleanup.
void verifyTypeCoverPenstashSwapAndRollback() {
    {
        DriverHarness h;
        h.sam.setEndpoint(SurfaceKeyboardDevice, 0x09ae,
                          kTypeCoverKeyboardReportDesc, sizeof(kTypeCoverKeyboardReportDesc));
        h.sam.setEndpoint(SurfaceTouchpadDevice, 0x09af,
                          kTouchpadReportDesc, sizeof(kTouchpadReportDesc));
        h.sam.setEndpoint(SurfacePenstashDevice, 0x09b0,
                          kControlOnlyPenstashReportDesc, sizeof(kControlOnlyPenstashReportDesc));
        h.sam.setEndpoint(SurfacePairingDevice, 0x0c8f,
                          kFlexPairingReportDesc, sizeof(kFlexPairingReportDesc), false);
        assert(h.start());
        assert(h.driver->boolProperty("TypeCoverPenstashPublished"));
        assert(!h.driver->boolProperty("TypeCoverPairingPublished"));

        SurfaceHIDDevice* kbd_a = findChildByName(h.driver, "Surface Keyboard");
        SurfaceHIDDevice* tpd_a = findChildByName(h.driver, "Surface Touchpad");
        SurfaceHIDDevice* penstash = findChildByName(h.driver, "Surface Pen Stash");
        assert(kbd_a && tpd_a && penstash && penstash->inputCapacity() == 0);
        IOWorkLoop* platform_loop = h.platform->getWorkLoop();
        IOWorkLoop* kbd_a_loop = kbd_a->getWorkLoop();

        // Hold GetReport on 045e:09b0 pen stash; keyboard and touchpad deliver unimpeded.
        h.sam.hold.arm(SurfacePenstashDevice, 0x11);
        std::thread pen_client([&] {
            assert(callUserClientReport(penstash, false, 0x11, 7) == kIOReturnSuccess);
        });
        assert(h.sam.hold.waitEntered(std::chrono::milliseconds(2000)));
        assert(platformCommandCompletes(platform_loop));
        sendKeyboardAndTouchpadBurst(h.nub, 20);
        assert(kbd_a->waitForReportCount(4, std::chrono::milliseconds(2000)));
        assert(tpd_a->waitForReportCount(4, std::chrono::milliseconds(2000)));
        h.sam.hold.unblock();
        pen_client.join();

        // Swap to a Flex keyboard on reopen: the parked cover keeps its loop, and
        // the newly attached cover gets a fresh non-platform work loop (#628, #804).
        h.sam.setEndpoint(SurfaceKeyboardDevice, 0x0c8b,
                          kFlexKeyboardReportDesc, sizeof(kFlexKeyboardReportDesc));
        h.sam.setEndpoint(SurfaceTouchpadDevice, 0x0c8d,
                          kTouchpadReportDesc, sizeof(kTouchpadReportDesc));
        assert(h.driver->message(kSurfaceHIDMessageInputOpen, h.nub) == kIOReturnSuccess);
        assert(h.nub->uintProperty("HIDIdentityRebuilds") == 1);
        assert(h.nub->uintProperty("HIDIdentityParked") == 1);
        SurfaceHIDDevice* kbd_b = findChildByName(h.driver, "Surface Keyboard", true);
        assert(kbd_b && kbd_b != kbd_a);
        assert(kbd_b->getWorkLoop() != nullptr);
        assert(kbd_b->getWorkLoop() != platform_loop);
        assert(kbd_b->getWorkLoop() != kbd_a_loop);
        assert(kbd_b->getWorkLoop() != penstash->getWorkLoop());

        h.teardown(true);
    }
    assert(OSObject::liveObjects().load() == 0);
    assert(IOWorkLoop::liveWorkLoops().load() == 0);

    // Attach rollback: pen stash with an unrecognized PID allocates own_loop in
    // SurfaceHIDDevice::attach, fails the identity check, and releases own_loop cleanly.
    {
        DriverHarness h;
        h.configureFlexCover(0xdead);
        assert(h.start());
        assert(!h.driver->boolProperty("TypeCoverPenstashPublished"));
        assert(h.driver->boolProperty("TypeCoverPairingPublished"));
        h.teardown(true);
    }
    assert(OSObject::liveObjects().load() == 0);
    assert(IOWorkLoop::liveWorkLoops().load() == 0);

    // Driver's own workLoop() (nth=1) and keyboard's attach workLoop() (nth=2)
    // allocation failures each roll back cleanly without leaking work loops.
    for (int fail_nth : {1, 2}) {
        DriverHarness h;
        h.configureFlexCover();
        activeSam() = &h.sam;
        h.platform = OSTypeAlloc(PlatformExpertRoot);
        h.hub = OSTypeAlloc(SurfaceSerialHubDriver);
        h.nub = OSTypeAlloc(SurfaceHIDNub);
        h.driver = OSTypeAlloc(SurfaceHIDDriver);
        assert(h.platform->init() && h.hub->init() && h.nub->init() && h.driver->init());
        assert(h.hub->attach(h.platform) && h.hub->start(h.platform));
        h.nub->setProperty(SURFACE_LEGACY_HID_STRING, false);
        assert(h.nub->attach(h.hub) && h.nub->start(h.hub));
        assert(h.driver->attach(h.nub));
        SInt32 score = 0;
        assert(h.driver->probe(h.nub, &score) == h.driver);
        IOWorkLoop::failOnCall().store(fail_nth, std::memory_order_release);
        assert(!h.driver->start(h.nub));
        if (fail_nth == 2) {
            auto* detail = dynamic_cast<OSString*>(h.nub->getProperty("SurfaceHIDStartDetail"));
            assert(detail && detail->isEqualTo("work-loop"));
        }
        h.teardown(false);
        assert(OSObject::liveObjects().load() == 0);
        assert(IOWorkLoop::liveWorkLoops().load() == 0);
    }
}

} // namespace

int main() {
    verifyHeldPairingAndPenstashRequests();
    verifyTypeCoverPenstashSwapAndRollback();
    std::puts("DeviceWorkLoopTests: pass");
    return 0;
}
