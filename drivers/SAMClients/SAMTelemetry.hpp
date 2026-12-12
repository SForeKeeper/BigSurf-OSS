#ifndef BIGSURF_SAM_TELEMETRY_HPP
#define BIGSURF_SAM_TELEMETRY_HPP
#include "../TypeCover/BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SurfaceSerialHubDriver.hpp"
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include "TelemetryCore.hpp"
#include "CallbackHandoff.hpp"
#include "SAMPowerSource.hpp"
#include "PowerCore.hpp"
#include "SMCPlugin.hpp"
#include "SAMTelemetryRepublish.hpp"
#include "ChargeLimit.hpp"
class SAMTelemetry final : public SurfaceSerialHubClient {
    OSDeclareDefaultStructors(SAMTelemetry)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn message(UInt32, IOService *, void * = nullptr) override;
    IOReturn setProperties(OSObject *) override;
    void eventReceived(UInt8, UInt8, UInt8, UInt8, UInt8 *, UInt16) override;
private:
    bool powerAttached {false}, powerStarted {false};
    SAMPowerSource *powerSource {nullptr};
    static IOReturn setProfile(OSObject *, void *, void *, void *, void *);
    bool readProfile(UInt32 &);
    bool writeProfile(UInt32);
    static IOReturn setChargeLimit(OSObject *, void *, void *, void *, void *);
    bool readProtectionPolicy();
    void publishChargeLimit();
    void restoreChargeLimit();
    bool writeChargeMode(UInt32);
    BigSurfSAM::ChargeLimitState chargeLimit;
    SurfaceSerialHubDriver *hub {nullptr};
    IOWorkLoop *loop {nullptr};
    IOCommandGate *gate {nullptr};
    IOInterruptEventSource *events {nullptr};
    IOTimerEventSource *timer {nullptr};
    IOTimerEventSource *eventTimer {nullptr};
    IOTimerEventSource *acRecheckTimer {nullptr};
    IOTimerEventSource *postureRecheckTimer {nullptr};
    bool postureSubscribed {false}, postureEnabled {false}, subscribed {false}, stopping {false}, fanEnabled {false}, smcEnabled {false};
    UInt64 generation {0};
    UInt32 fullSweeps {0}, partialRefreshes {0};
    volatile UInt32 statusEvents {0}, informationEvents {0}, adapterEvents {0};
    BigSurfSAM::RefreshRequests requests;
    BigSurfSAM::Sample shown {};
    BigSurfSAM::PostureCache postureCache;
    BigSurfSAM::PostureSettle postureSettle;
    BigSurfSAM::BatteryHold batteryHold;
    BigSurfSAM::Availability batteryShown;
    void publishAvailability(bool valid, bool stale, UInt64 staleSince);
    bool postureCandidate {false};
    volatile UInt32 postureEvents {0};
    UInt32 postureSourceQueries {0}, postureStateQueries {0}, postureReplyLength {0};
    volatile UInt32 available {1}, epoch {0}, acRecheck {0}, postureRecheck {0};
    UInt32 alarmEpoch {UINT32_MAX};
    BigSurfSAM::ReadyRepublish republish;
    void setAlarm(const BigSurfSAM::Sample &, UInt32 started);
    BigSurfSAM::CallbackHandoff callbacks;
    void signalInvalidation();
    void publishUnavailable();
    static void invalidate(OSObject *, IOInterruptEventSource *, int);
    static void tick(OSObject *, IOTimerEventSource *);
    static IOReturn begin(OSObject *, void *, void *, void *, void *);
    static IOReturn shutDown(OSObject *, void *, void *, void *, void *);
    void refresh(UInt32 reads);
    void cleanup();
};
#endif
