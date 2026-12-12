//
//  SurfaceSerialHubDriver.hpp
//  SurfaceSerialHub
//
//  Created by Xavier on 2021/10/29.
//  Copyright © 2021 Xia Shangning. All rights reserved.
//

#ifndef SurfaceSerialHubDriver_hpp
#define SurfaceSerialHubDriver_hpp

#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <kern/thread_call.h>

#ifndef BIGSURF_TYPECOVER_CANDIDATE
#include "../../../Dependencies/VoodooGPIO/VoodooGPIO/VoodooGPIO.hpp"
#else
class VoodooGPIO;
#endif
#include "../../../../VoodooSerial/VoodooSerial/VoodooUART/VoodooUARTController.hpp"
#include "SerialProtocol.h"
#include "SamFraming.hpp"
#include "SamTransmit.hpp"
#include "SamPower.hpp"
#include "CoverLifecycle.hpp"
#include "SamLifecycle.hpp"
#include <IOKit/IOConditionLock.h>
#include "EventTrace.hpp"

enum SurfaceSerialEventRegistryType {
    SurfaceSerialEventHostManagedV1 = 0,
    SurfaceSerialEventHostManagedV2,
    SurfaceSerialEventHubManaged,
    SurfaceSerialEventTypeCount
};

#define SSH_REQID_MIN           SSH_TC_COUNT+1
#define SSH_MSG_CACHE_SIZE      BigSurfSAM::FrameCapacity // max length for a single message (Linux SSH_PTL_RX_BUF_LEN)
#define SSH_MSG_LENGTH_UNKNOWN  (SSH_MSG_CACHE_SIZE+1)
#define SSH_RING_BUFFER_SIZE    10
#define SSH_RING_BUFFER_NEXT(pos)   ((pos) + 1) % SSH_RING_BUFFER_SIZE
// Linux ssh_packet_layer/ssh_request_layer: 1 s per ACK attempt, 3 attempts,
// 3 s for a response. 50/150 ms turned slow but valid replies into timeouts.
#define SSH_ACK_TIMEOUT         1000
#define SSH_CMD_TRAIL_CNT       3
#define SSH_WAIT_TIMEOUT        (SSH_ACK_TIMEOUT * SSH_CMD_TRAIL_CNT)
// Linux ssh_request_layer.c SSH_RTL_REQUEST_TIMEOUT: 3 s for the response,
// counted from the ACK (waitResponse). An ACK give-up ends the request at once.
#define SSH_RESPONSE_TIMEOUT    3000
// A request's own time on the link once its frame is on the wire: the full ACK
// budget (every retransmit) plus the response window. Suspend admission uses it.
#define SSH_REQUEST_DEADLINE    (SSH_WAIT_TIMEOUT + SSH_RESPONSE_TIMEOUT)
// Until the ACK: frames queued ahead in the transmit window, then our own.
#define SSH_UNACKED_BACKSTOP    BigSurfSAM::unackedBackstopMs(SSH_WAIT_TIMEOUT, SSH_ACK_TIMEOUT)
// PM acknowledgement allowance (microseconds), NOT a proven worst-case bound:
// lifecycle_lock contention, retried KIP/descriptor reads and subscriber I/O
// can exceed it. System-PM timing remains unqualified; do not infer a veto or
// successful preparation from acknowledgement alone.
#define SSH_PM_ACK_BUDGET_US    60000000
// Protocol share of that allowance for a PM power-off, counted from the PM
// request: lock waits and every SAM request on the way down. The remaining 20 s
// covers local steps (GPIO arm, UART disconnect, cache flush) and scheduling.
#define SSH_SUSPEND_PROTOCOL_BUDGET_MS 40000


class EXPORT SurfaceSerialHubClient : public IOService {
    OSDeclareAbstractStructors(SurfaceSerialHubClient);
    
public:
    /*
     * This method is called when SSH receives corresponding registered events
     * it should NOT block the thread
     * the ACTUAL event handling codes should be done in device driver's own workloop thread
     */
    virtual void eventReceived(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *data_buffer, UInt16 length) = 0;
};

class SurfaceBatteryNub;
class SurfaceHIDNub;

class EXPORT SurfaceSerialHubDriver : public IOService {
    OSDeclareDefaultStructors(SurfaceSerialHubDriver);
    
public:
    UInt16 sendCommand(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq);

    // Capacity variant copies only a complete fitting response; actual is zero on failure.
    IOReturn getResponseCapacity(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, UInt8 *buffer, UInt16 capacity, UInt16 *actual);
    IOReturn submitCommand(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq);

    // Waits for transport ACK only; never call from the SAM workloop.
    IOReturn submitCommandAndWaitACK(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len);

    IOReturn getResponse(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, UInt8 *buffer, UInt16 buffer_len);

    IOReturn registerEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid);
    
    void unregisterEvent(SurfaceSerialHubClient *client, SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid);
    
    IOReturn runClientAction(IOCommandGate::Action action, void *arg0 = nullptr, void *arg1 = nullptr);
    // True on the SAM work loop thread or inside one of its gated actions.
    bool holdsWorkLoop() const { return work_loop && (work_loop->onThread() || work_loop->inGate()); }
    // Serializes a complete client callback registration across firmware waits.
    IOReturn runClientRegistrationAction(IOCommandGate::Action action, void *arg0 = nullptr, void *arg1 = nullptr);
    // Optional GPIO interested-driver worker only; never invoke on a gate.
    IOReturn prepareForGPIOPowerOff();
    // False preserves the caller recovery hint until our PM transition settles.
    bool recoverFromGPIOPowerOn();
    // A HID child saw evidence of a reset cover (configured touchpad back in
    // mouse mode). Rate-limited; never blocks. Returns true if admitted.
    // limited false: the HID driver's own bounded touchpad boot retry (#635).
    bool requestCoverReprobe(bool limited = true);
    // A HID nub's driver start ended after the hub deferred its removal.
    void requestLifecyclePass() { scheduleLifecycle(0); }
    // For a client request that returned kIOReturnNotReady: sleep (never on
    // the SAM workloop) until requests are admitted again, up to timeout_ms.
    // kIOReturnSuccess means retry; otherwise the reason it is still refused.
    IOReturn waitForRequestAdmission(UInt32 timeout_ms);
    // Readiness snapshot for failure reports (SurfaceHIDLastDescriptorFailure).
    void copyRequestState(bool &clients, bool &awake_now, bool &stopping_now, bool &suspended) const;
    bool isAwakeOnly() const { return awake_only; }

    bool init(OSDictionary* properties) override;
    
    IOService* probe(IOService* provider, SInt32* score) override;

    bool start(IOService* provider) override;

    void stop(IOService* provider) override;
    
    void free() override;
    
    IOReturn setPowerState(unsigned long whichState, IOService *whatDevice) override;
    // #635 stage A: Linux's shutdown sequence on power-off and restart.
    void systemWillShutdown(IOOptionBits specifier) override;
    // PM thread: records whether the UART domain can still power the hub, so a
    // following off is classified as parent-initiated (domain) or self-initiated.
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOReturn setProperties(OSObject *properties) override;

    IOReturn enableInterrupt(int source) override;
    
    IOReturn disableInterrupt(int source) override;

    IOReturn getInterruptType(int source, int *interruptType) override;
    
    IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) override;
    
    IOReturn unregisterInterrupt(int source) override;
    
private:
    class CircleIDCounter {
    private:
        UInt16 min;
        UInt16 max;
        UInt16 id;
    public:
        CircleIDCounter(UInt16 _min, UInt16 _max){
            min = _min;
            max = _max;
            id = min-1;
        }
        
        UInt16 getID() {
            UInt16 ret = ++id;
            if (id == max)
                id = min-1;
            return ret;
        }
    };

    struct WaitingRequest {
        queue_entry entry;
        bool    waiting;
        bool ack_only {false};
        BigSurfSAM::ReplyState completion;
        BigSurfSAM::RequestClock clock;
        IOReturn status;
        UInt16  req_id;
        UInt8 tc, tid, iid, cid;
        UInt8*  data;
        UInt16  data_len;
    };

    // Queue position, sequence, request ID, window and retry state: TxFrame.
    struct PendingCommand : BigSurfSAM::TxFrame {
        UInt8*  buffer {nullptr};
        UInt16  len {0};
        IOTimerEventSource* timer {nullptr};
    };

    struct MessageCache {
        UInt8   cache[SSH_MSG_CACHE_SIZE];
        UInt16  len;
        UInt16  pos;
        bool    partial_syn;
    };

    struct RingBuffer {
        UInt8* buffer;
        UInt16 filled_len;
        uint64_t stamp_ns; // when the UART work loop handed the chunk over
    };
    
    struct EventHandler {
        queue_entry entry;
        UInt8 target_iid;
        SurfaceSerialEventRegistryType registry_type;
        SurfaceSerialHubClient *client;
    };
    
    IOWorkLoop*             work_loop {nullptr};
    IOCommandGate*          command_gate {nullptr};
    IOInterruptEventSource* uart_interrupt {nullptr};
    IOInterruptEventSource* gpio_interrupt {nullptr};
    IOACPIPlatformDevice*   acpi_device {nullptr};
    VoodooUARTController*   uart_controller {nullptr};
    VoodooGPIO*             gpio_controller {nullptr};
    SurfaceBatteryNub*      battery_nub {nullptr};
    SurfaceHIDNub*          hid_nub {nullptr};
    
    bool            awake {true};
    bool            awake_only {false};
    bool            stopping {false};
    bool clients_ready {true};
    thread_t lifecycle_thread {nullptr};
    bool            uart_connected {false};
    IOLock*         receive_lock {nullptr};
    UInt64 ring_drops {0}, invalid_frames {0}, tx_failures {0}, ack_timeouts {0}, retries {0}, response_timeouts {0};
    UInt64 ack_waits {0}, ack_completed {0}, ack_cancelled {0};
    // Requests refused by admitRequest(), per reason (SAM gate).
    UInt64 refused_quiesced {0}, refused_asleep {0}, refused_stopping {0}, admission_waits {0};
    unsigned admission_waiters {0}; // drained by shutdownGated like waiting_list
    void publishAdmission();
    // Linux SSH_RTL_MAX_PENDING; a request beyond it waits for a slot.
    BigSurfSAM::RequestSlots request_slots;
    unsigned request_slot_waiters {0}; // drained by shutdownGated like waiting_list
    UInt64 request_slot_waits {0};
    IOReturn takeRequestSlot();
    void releaseRequestSlot();
    // Stall readouts (SAM work loop): EC retransmissions the duplicate filter
    // dropped, ACKs the UART did not take, the wait from the UART hand-off to
    // parsing, and how long one ACK took to transmit.
    UInt64 duplicate_frames {0}, ack_send_failures {0};
    BigSurfUART::DelayStat receive_delay, ack_send;
    // #863: request outcomes, command frames the SAM loop transmitted (it waits
    // in the UART gate), and the slowest client eventReceived on this loop.
    BigSurfSAM::RequestStats request_stats;
    BigSurfUART::DelayStat frame_send, event_dispatch;
    UInt64 event_dispatch_max_tc {0};
    UInt64 published_diagnostics[33] {};
    bool diagnostics_published {false};
    void publishDiagnostics();
    void setLifecycleThread(thread_t thread);
    bool isLifecycleThread();
    UInt64 transport_generation {0}; // Advanced whenever pending traffic is flushed.
    BigSurfSAM::Decoder decoder;
    BigSurfSAM::InvalidFrameLog invalid_frame_log; // receive_lock
    UInt64 published_invalid_frames {~0ULL};       // registry readers; a race only republishes
    void publishInvalidFrameLog();
public:
    bool serializeProperties(OSSerialize *s) const APPLE_KEXT_OVERRIDE;
private:
    BigSurfSAM::Sequence receive_sequence;
    RingBuffer      ring_buffer[SSH_RING_BUFFER_SIZE];
    int             current {0};
    int             last {SSH_RING_BUFFER_SIZE-1};
    MessageCache    rx_msg;
    // Host data frames in submission order; at most one sequenced frame is
    // released without an ACK (SamTransmit.hpp).
    BigSurfSAM::TxQueue<PendingCommand> pending_list;
    void pumpTransmit();
    void destroyCommand(PendingCommand *cmd);
    queue_head_t    waiting_list;
    queue_head_t    event_handler_lists[SSH_REQID_MIN];
    // Protected by the SAM gate plus event-update lease across firmware waits.
    bool battery_events_suppressed {false};
    BigSurfSAM::EventPowerState battery_event_power[SurfaceSerialEventTypeCount][256];
    bool battery_event_direct[SurfaceSerialEventTypeCount][256] {};
    bool d0_notifications_supported {false};
    IOReturn suspend_preparation_status {kIOReturnNotReady};
    bool event_update_busy {false};
    unsigned event_update_callers {0};
    bool client_update_busy {false};
    unsigned client_update_callers {0};
    
    CircleIDCounter seq_counter {CircleIDCounter(0x00, 0xff)};
    CircleIDCounter req_counter {CircleIDCounter(SSH_REQID_MIN, 0xffff)};
    
    UInt32  baudrate {0};
    UInt8   data_bits {0};
    UInt8   stop_bits {0};
    UInt8   parity {0};
    bool    flow_control {false};
    UInt16  fifo_size {0};
    UInt16  gpio_pin {0};
    UInt16  gpio_irq {0};
    
    struct CommandArguments {
        UInt8 tc, tid, iid, cid;
        UInt8 *payload;
        UInt16 payload_len;
        bool seq;
        UInt8 *response;
        UInt16 response_len;
        UInt16 request_id;
        bool exact {true};
    };
    IOReturn submitCommandGated(CommandArguments *args);
    IOReturn waitACKGated(CommandArguments *args);
    IOReturn sleepForRequest(WaitingRequest &request);
    void completeACK(UInt16 request_id, IOReturn status);
    bool requestFitsSuspend();
    IOReturn getResponseGated(CommandArguments *args);
    UInt16 sendCommandInternal(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *payload, UInt16 payload_len, bool seq, IOReturn *status = nullptr);
    IOReturn registerEventGated(SurfaceSerialHubClient *client, void *type, void *tc, void *iid);
    IOReturn unregisterEventGated(SurfaceSerialHubClient *client, void *type, void *tc, void *iid);
    void cancelPending(UInt16 request_id);
    void bufferReceived(VoodooUARTController *sender, UInt8 *buffer, UInt16 length);
    
    IOReturn sendACK(UInt8 seq_id);
    
    IOReturn sendNAK();
    
    IOReturn processMessage();
    
    void processReceivedBuffer(IOInterruptEventSource *sender, int count);
    
    bool publishNubs();
    // Only the lifecycle worker / PM caller may create or destroy children.
    // Neither runs on the SAM workloop needed to service synchronous queries.
    thread_call_t lifecycle_call {nullptr};
    thread_call_t power_call {nullptr};
    bool power_pending {false};
    bool gpio_resume_requested {false};
    unsigned long power_target {1};
    // Device-local off only (lifecycle_lock). After D0-exit the EC stops answering
    // the UART until a platform wake, which a local off does not have.
    IOService *standbyProvider {}; // retained while a replacement may wait for this interval
    IOConditionLock *standbyFence {};
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;
    void releaseStandbyHold();
    bool standbyHeld {false}; // lifecycle_lock, from display-off through link restoration
    bool skip_display_off {false}, skip_d0_exit {false};
    // lifecycle_lock: a self-initiated PM off neither notifies the EC nor arms wake.
    bool skip_wake_arm {false};
    // Hibernation entry (Linux pm_poweroff): every event off, no wake arm.
    bool hibernate_entry {false};
    // lifecycle_lock: D0-exit was sent (ACK or not) and no D0-entry answered since.
    bool d0_exit_sent {false};
    // lifecycle_lock: the EC got display-off/D0-exit for the current suspension
    // and has not answered since. False after a quiet (self-initiated) off.
    bool ec_off_notified {false};
    bool late_suspend_ran {false}; // lifecycle_lock; set by the late protocol, read by powerCall
    // receive_lock; written on the PM thread. Domain = parent can power state 1.
    bool power_domain_powered {true};
    bool power_target_domain_powered {true}; // classification of power_target
    BigSurfSAM::PowerTransitionLog power_log;          // lifecycle_lock
    void recordPowerTransition(bool on, bool domain_powered, bool was_suspended, bool late, bool prepared);
    // display-off/D0-exit/wake arm (lifecycle_lock). link false: the UART could
    // not be reconnected, so nothing is sent and wake is not armed.
    void runSuspendProtocol(bool link, bool vetoable = false);
    bool uartAwake();
    uint64_t suspend_deadline_ns {0}; // receive_lock; 0 when no PM power-off is pending
    static void powerCall(thread_call_param_t, thread_call_param_t);
    IOLock *lifecycle_lock {nullptr};
    bool lifecycle_stopping {false};
    bool lifecycle_suspended {false};
    BigSurfSAM::ResumeRecovery resume_recovery;
    BigSurfSAM::CoverEpoch cover_epoch;
    UInt64 published_epoch {0};
    bool hid_input_open {false};
    // Lifecycle diagnostics and hot-removal state (Linux SSAM_HUB_HOT_REMOVED).
    // Protected by receive_lock; event-side values are set on the SAM workloop.
    bool hid_hot_removed_hint {false};
    // Set by a KIP connection event, delivered to clients by the lifecycle pass.
    bool kip_connection_notify {false};
    uint64_t hid_published_ns {0};
    BigSurfSAM::ReprobeLimiter reprobe_limiter;
    BigSurfSAM::StartWatchdog start_watchdog;          // lifecycle_lock
    // Last epoch a pass finished (lifecycle_lock); ~0 until the first one.
    UInt64 cover_settled_epoch {~0ULL};
    BigSurfSAM::PassFollowUp pass_follow_up;           // lifecycle_lock
    uint64_t lifecycle_due {0};                        // receive_lock; 0: no pass pending
    unsigned lifecycleFollowUpMs(bool battery_restored);
    // Protected by the SAM gate: firmware event disable is skipped for a
    // hot-removed cover's HID tuples, as Linux surface_hid_stop does.
    bool hid_events_hot_removed {false};
    struct LifecycleCounters {
        uint64_t kip_connection_events, kip_disconnect_events, kip_connect_events,
            kip_connect_while_published, posture_events, posture_disconnect_events,
            reprobe_requests, reprobe_requests_rejected;            // receive_lock
        uint64_t queries, query_failures, query_disconnected, kip_state_changes,
            updates, hid_terminations, hid_publications, hid_publication_failures,
            hid_reprobes, hid_reopens, removals_deferred,
            hid_start_watchdog, hid_terminations_avoided,
            hid_detaches_kept, hid_reattach_reopens, hid_reopens_unneeded; // lifecycle_lock
    } lifecycle_counters {};
    BigSurfSAM::DetachCycle detach_cycle;              // lifecycle_lock
    UInt8 last_kip_state {0xff};
    BigSurfSAM::EventDiagnostics event_diagnostics;   // SAM gate
    BigSurfSAM::EventDiagnostics event_snapshot;      // lifecycle_lock (publisher copy)
    uint64_t published_event_version {~0ULL};
    LifecycleCounters published_counters {};
    bool counters_published {false};
    void recordEvent(const SurfaceSerialCommand *command, UInt16 length);
    void publishLifecycleDiagnostics();
    static uint64_t uptimeNs();
    bool takeHotRemovedHint();
    void markHotRemoved();
    static void lifecycleCall(thread_call_param_t, thread_call_param_t);
    void scheduleLifecycle(unsigned milliseconds);
    void updateCover();
    // hot_removed: the cover is gone or reset; skip firmware disables and
    // fail the old children's requests fast, as Linux does for hot removal.
    void removeHIDNub(bool hot_removed = false);
    void closeHIDInput();
    void reopenHIDInput();
    bool queryCover(bool &connected);
    // ssam_retry: a SAM notification (display-off/on, D0-exit/entry), 3 tries on timeout.
    IOReturn notifySAM(UInt8 cid, UInt8 &status);
    bool lifecycleStopping();
    bool restoreUART();
    bool restoreLink();
    bool recoverCover(bool defer_children = false);
    IOReturn setDevicePowerLocked(unsigned long whichState, bool defer_children = false, bool intervalEdge = false);
    void lifecycleStage(const char *stage);
    bool restoreEventRegistrations();
    IOReturn disableEventRegistrations();
    IOReturn suppressBatteryEvents();
    bool restoreBatteryEvents();
    unsigned eventReferences(SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid);
    IOReturn syncBatteryEvent(SurfaceSerialEventRegistryType type, UInt8 iid, bool force = false);
    IOReturn evaluateSAMDSM(UInt32 function, OSObject **result);
    IOReturn loadSAMCapabilities();
    
    void gpioWakeUp(IOInterruptEventSource *sender, int count);
    
    void _process(UInt8* buffer, UInt16 length);
    
    IOReturn sendCommandGated(UInt8 *tx_buffer, UInt16 *len, bool *seq);
    
    void commandTimeout(IOTimerEventSource* timer);
    
    IOReturn waitResponse(UInt16 *req_id, UInt8 *buffer, UInt16 *buffer_len, bool exact);
    
    IOReturn sendEventCommand(SurfaceSerialEventRegistryType type, UInt8 tc, UInt8 iid, bool enable);
    
    IOReturn getDeviceResources();
    
    VoodooUARTController* getUARTController();
    
    VoodooGPIO* getGPIOController();
    
    IOReturn flushCacheGated();
    IOReturn shutdownGated();
    
    void releaseResources();
};

#endif /* SurfaceSerialHubDriver_hpp */
