// SPDX-License-Identifier: GPL-2.0-or-later
#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#include "BTUSBCore.h"
#include "BTIOKit.h"
#include "BTUSBFlexHID.h"
#include "BTUSBFlex.h"
#import "BTUSBFlexProcess.h"
#include "BTUSBStall.h"
#include "BTUSBStore.h"
#include <mach/mach_time.h>
#include <signal.h>
#include <unistd.h>
#include <stdatomic.h>
#include <IOKit/IOMessage.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <errno.h>
#include <libproc.h>

/* Fixed eight-byte, versioned, root-only control protocol; no raw HCI payload.
 * Serviced by the bridge timer on its serial queue. A slow client cannot block
 * the transport, and a lost client never causes an injected update to retry. */
struct flex_control_socket {
    int listener, client, pending;
    unsigned used, sent, sending;
    uint8_t request[9], response[BSBT_FLEX_CONTROL_REPLY + 1];
    uint64_t clientAt;
};
static uint64_t control_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int control_open(void) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strlcpy(address.sun_path, BSBT_FLEX_SOCKET, sizeof(address.sun_path));
    struct stat st;
    if (!lstat(BSBT_FLEX_SOCKET, &st)) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid || (st.st_mode & 0777) != 0600) return -1;
        int probe = socket(AF_UNIX, SOCK_STREAM, 0);
        if (probe < 0) return -1;
        int rc = connect(probe, (struct sockaddr *)&address, sizeof(address));
        int error = errno;
        close(probe);
        if (!rc || error != ECONNREFUSED || unlink(BSBT_FLEX_SOCKET)) return -1;
    } else if (errno != ENOENT) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    mode_t mask = umask(077);
    int rc = bind(fd, (struct sockaddr *)&address, sizeof(address));
    umask(mask);
    if (rc) { close(fd); return -1; }
    if (chmod(BSBT_FLEX_SOCKET, 0600) || fcntl(fd, F_SETFL, O_NONBLOCK) || listen(fd, 4)) {
        close(fd); unlink(BSBT_FLEX_SOCKET); return -1;
    }
    return fd;
}
static void control_tick(struct flex_control_socket *s, struct btusb *core) {
    if (s->listener < 0) return;
    if (s->client < 0) {
        int fd = accept(s->listener, NULL, NULL);
        if (fd < 0) return;
        uid_t uid; gid_t gid;
        int yes = 1;
        if (getpeereid(fd, &uid, &gid) || uid || fcntl(fd, F_SETFL, O_NONBLOCK) ||
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes))) { close(fd); return; }
        s->client = fd; s->used = s->sent = s->sending = s->pending = 0;
        s->clientAt = control_now();
        memset(s->response, 0, sizeof(s->response));
    }
    int status = BSBT_EXIT_USAGE;
    char *reply = (char *)s->response + 1;
    if (!s->sending && !s->pending) {
        ssize_t n = recv(s->client, s->request + s->used, sizeof(s->request) - s->used, 0);
        if (n > 0) s->used += (unsigned)n;
        else if (!n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) goto closed;
        if (s->used >= 8) {
            if (s->used != 8 || memcmp(s->request, "FLX\1", 4) || s->request[6] || s->request[7]) {
                snprintf(reply, BSBT_FLEX_CONTROL_REPLY, "invalid Flex control message; no policy changed");
            } else s->pending = btusb_flex_control(core, s->request[4], s->request[5], reply, BSBT_FLEX_CONTROL_REPLY, &status);
            if (!s->pending) { s->sending = 1; s->response[0] = (uint8_t)status; }
        }
    }
    if (s->pending && !btusb_flex_control_result(core, reply, BSBT_FLEX_CONTROL_REPLY, &status)) {
        s->pending = 0; s->sending = 1; s->response[0] = (uint8_t)status;
    }
    if (s->sending) {
        ssize_t n = send(s->client, s->response + s->sent, sizeof(s->response) - s->sent, 0);
        if (n > 0) {
            s->sent += (unsigned)n;
            if (s->sent == sizeof(s->response)) goto closed;
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) goto closed;
    }
    if (control_now() - s->clientAt < 6000) return;
 closed:
    /* Core still owns an already-submitted command if the caller vanishes.
     * Consume its result before accepting another control. */
    if (s->pending) {
        if (btusb_flex_control_result(core, reply, BSBT_FLEX_CONTROL_REPLY, &status)) return;
        s->pending = 0;
    }
    close(s->client); s->client = -1;
}


/* All framework state and the C core are confined to the controller queue. */
@interface BTUSBHost : NSObject {
@public
    IOUSBHostControllerInterface *controller;
    BOOL shuttingDown;
    NSMutableDictionary<NSNumber *, IOUSBHostCIDeviceStateMachine *> *devices;
    NSMutableDictionary<NSNumber *, IOUSBHostCIEndpointStateMachine *> *endpoints;
}
@end
@implementation BTUSBHost
@end
static int sdk_result(BOOL ok, NSError *error, const char *operation) {
    if (!ok && error)
        fprintf(stderr, "bigsurf-btusb: %s: %s (domain=%s code=%ld)\n", operation,
                error.localizedDescription.UTF8String ?: "framework operation failed",
                error.domain.UTF8String ?: "-", (long)error.code);
    return ok;
}
/* #790: the handler and kernel-crossing call the controller queue is in. */
static struct btusb_stall stall;
#define STALL_CALL(site, expr) ({ btusb_stall_enter_call(&stall, site, control_now()); \
    __typeof__(expr) stallResult = (expr); btusb_stall_leave_call(&stall); stallResult; })
static void stall_report(const char *text) {
    char line[256], date[32], zone[8];
    struct timespec t;
    struct tm local;
    date[0] = zone[0] = '\0';
    if (!clock_gettime(CLOCK_REALTIME, &t) && localtime_r(&t.tv_sec, &local)) {
        strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local);
        strftime(zone, sizeof(zone), "%z", &local);
    }
    int n = snprintf(line, sizeof(line), "%s.%03ld%s %s\n", date, (long)(t.tv_nsec / 1000000L), zone, text);
    /* write(2), not stdio: the stalled queue may hold the stream's lock. */
    if (n > 0) (void)!write(STDERR_FILENO, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
}
static BTUSBHost *host(void *p) { return (__bridge BTUSBHost *)p; }
static NSNumber *key(unsigned a, unsigned e) { return @((a << 8) | e); }
static int ci_inspect(void *p, const IOUSBHostCIMessage *c) { return [host(p)->controller.controllerStateMachine inspectCommand:c error:NULL]; }
static int ci_respond(void *p, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s) { NSError *error = nil; BOOL ok = STALL_CALL("controller respond", [host(p)->controller.controllerStateMachine respondToCommand:c status:s error:&error]); return sdk_result(ok, error, "ci_respond"); }
static int ci_frame(void *p, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s, uint64_t f, uint64_t t) { NSError *error = nil; BOOL ok = STALL_CALL("controller respond", [host(p)->controller.controllerStateMachine respondToCommand:c status:s frame:f timestamp:t error:&error]); return sdk_result(ok, error, "ci_frame"); }
static int port_inspect(void *p, const IOUSBHostCIMessage *c) { return [[host(p)->controller getPortStateMachineForCommand:c error:NULL] inspectCommand:c error:NULL]; }
static int port_respond(void *p, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s) { NSError *error = nil; BOOL ok = STALL_CALL("port respond", [[host(p)->controller getPortStateMachineForCommand:c error:&error] respondToCommand:c status:s error:&error]); return sdk_result(ok, error, "port_respond"); }
static void port_power(void *p, unsigned n, int on) { [host(p)->controller getPortStateMachineForPort:n error:NULL].powered = on != 0; }
static void port_connect(void *p, unsigned n, int on) { [host(p)->controller getPortStateMachineForPort:n error:NULL].connected = on != 0; }
static int port_link(void *p, unsigned n, IOUSBHostCILinkState s, IOUSBHostCIDeviceSpeed speed, int inhibit) { NSError *error = nil; BOOL ok = STALL_CALL("port link state", [[host(p)->controller getPortStateMachineForPort:n error:&error] updateLinkState:s speed:speed inhibitLinkStateChange:inhibit != 0 error:&error]); return sdk_result(ok, error, "port_link"); }
static int device_create(void *p, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s, unsigned a) {
    IOUSBHostCIDeviceStateMachine *d = [[IOUSBHostCIDeviceStateMachine alloc] initWithInterface:host(p)->controller command:c error:NULL];
    if (!d || !STALL_CALL("device create respond", [d respondToCommand:c status:s deviceAddress:a error:NULL])) return 0;
    if (s == IOUSBHostCIMessageStatusSuccess) host(p)->devices[@(a)] = d;
    return 1;
}
static int device_inspect(void *p, unsigned a, const IOUSBHostCIMessage *c) { return [host(p)->devices[@(a)] inspectCommand:c error:NULL]; }
static int device_respond(void *p, unsigned a, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s) { NSError *error = nil; BOOL ok = STALL_CALL("device respond", [host(p)->devices[@(a)] respondToCommand:c status:s error:&error]); return sdk_result(ok, error, "device_respond"); }
static void device_release(void *p, unsigned a) { [host(p)->devices removeObjectForKey:@(a)]; }
static int endpoint_create(void *p, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s) {
    IOUSBHostCIEndpointStateMachine *e = [[IOUSBHostCIEndpointStateMachine alloc] initWithInterface:host(p)->controller command:c error:NULL];
    if (!e || !STALL_CALL("endpoint create respond", [e respondToCommand:c status:s error:NULL])) return 0;
    if (s == IOUSBHostCIMessageStatusSuccess)
        host(p)->endpoints[key((unsigned)e.deviceAddress, (unsigned)e.endpointAddress)] = e;
    return 1;
}
static int endpoint_inspect(void *p, unsigned a, unsigned e, const IOUSBHostCIMessage *c) { return [host(p)->endpoints[key(a,e)] inspectCommand:c error:NULL]; }
static int endpoint_respond(void *p, unsigned a, unsigned e, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s) { NSError *error = nil; BOOL ok = STALL_CALL("endpoint respond", [host(p)->endpoints[key(a,e)] respondToCommand:c status:s error:&error]); return sdk_result(ok, error, "endpoint_respond"); }
static void endpoint_release(void *p, unsigned a, unsigned e) { [host(p)->endpoints removeObjectForKey:key(a,e)]; }
static int endpoint_doorbell(void *p, unsigned a, unsigned e, IOUSBHostCIDoorbell d) { NSError *error = nil; BOOL ok = STALL_CALL("endpoint doorbell", [host(p)->endpoints[key(a,e)] processDoorbell:d error:&error]); return sdk_result(ok, error, "endpoint_doorbell"); }
static IOUSBHostCIEndpointState endpoint_state(void *p, unsigned a, unsigned e) { return host(p)->endpoints[key(a,e)].endpointState; }
static const IOUSBHostCIMessage *endpoint_current(void *p, unsigned a, unsigned e) { return host(p)->endpoints[key(a,e)].currentTransferMessage; }
static int endpoint_complete(void *p, unsigned a, unsigned e, const IOUSBHostCIMessage *c, IOUSBHostCIMessageStatus s, uint32_t n) { NSError *error = nil; BOOL ok = STALL_CALL("transfer completion", [host(p)->endpoints[key(a,e)] enqueueTransferCompletionForMessage:c status:s transferLength:n error:&error]); return sdk_result(ok, error, "endpoint_complete"); }
static void frame_now(void *p, uint64_t *frame, uint64_t *timestamp) {
    (void)p; mach_timebase_info_data_t timebase; (void)mach_timebase_info(&timebase);
    uint64_t now = mach_absolute_time();
    uint64_t ticksPerMillisecond = (UINT64_C(1000000) * timebase.denom) / timebase.numer;
    *frame = now / ticksPerMillisecond; *timestamp = *frame * ticksPerMillisecond;
}
// BigSurfPower restores both CNVi functions under its standby gate. Run its
// sysctl off the USB queue so event transfers and the HCI deadline keep moving.
static void request_runtime_wake(void *ctx, uint64_t generation) {
    (void)ctx;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        const char *name = "kern.bigsurf_power.standby_control";
        char state[1024], command[64];
        size_t length = sizeof(state);
        unsigned long long interval;
        if (sysctlbyname(name, state, &length, NULL, 0) || strncmp(state, "state=standby ", 14))
            return;
        const char *field = strstr(state, " interval=");
        if (!field || sscanf(field, " interval=%llu", &interval) != 1)
            return;

        // A queued wake can run after another display edge. Match the BT
        // generation after reading the interval ID. The exit checks that ID.
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BSBT_SERVICE_CLASS));
        if (!service)
            return;
        NSNumber *epoch = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("Generation"),
                                                                            kCFAllocatorDefault, 0));
        IOObjectRelease(service);
        if (epoch.unsignedLongLongValue != generation)
            return;
        int size = snprintf(command, sizeof(command), "exit %llu", interval);
        if (sysctlbyname(name, NULL, NULL, command, (size_t)size))
            fprintf(stderr, "bigsurf-btusb: runtime wake interval=%llu: %s\n", interval, strerror(errno));
    });
}

/* #793: the registry's root carries the busy state IOKitWaitQuiet() waits on. */
static int registry_busy(void *p) {
    (void)p;
    static io_service_t root = IO_OBJECT_NULL;
    if (!root) root = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPlatformExpertDevice"));
    uint32_t busy = 1;
    return !root || IOServiceGetBusyState(root, &busy) != KERN_SUCCESS || busy != 0;
}
/* launchd starts bluetoothd again on demand, as after its own exit (it ran
 * its start-up and opened the controller after the 11:20 exit on 2026-11-18). */
static int restart_host_stack(void *p) {
    (void)p;
    pid_t pids[4096];
    int count = proc_listallpids(pids, (int)sizeof(pids)); /* a count of pids, not bytes */
    int signalled = 0;
    for (int i = 0; i < count && i < (int)(sizeof(pids) / sizeof(pids[0])); i++) {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        if (pids[i] <= 1 || proc_pidpath(pids[i], path, sizeof(path)) <= 0 || strcmp(path, "/usr/sbin/bluetoothd")) continue;
        if (!kill(pids[i], SIGTERM)) { fprintf(stderr, "bigsurf-btusb: sent SIGTERM to bluetoothd pid %d\n", (int)pids[i]); signalled = 1; }
    }
    return signalled;
}
/* Interest notifications arrive on a framework-owned queue. Publish only a
 * scalar here; the serial controller queue performs all core work. */
static _Atomic(uint32_t) pendingException;
static void controller_interest(void *refcon, io_service_t service, uint32_t type, void *argument) {
    (void)refcon; (void)service;
    if (type == kUSBHostMessageControllerException)
        atomic_store(&pendingException, (uint32_t)(uintptr_t)argument + 1u);
    else if (type == kIOMessageServiceIsTerminated)
        atomic_store(&pendingException, (uint32_t)IOUSBHostCIExceptionTypeTerminated + 1u);
}
static void transport_ready_on_queue(BTUSBHost *h, struct btusb *core, dispatch_queue_t queue) {
    if (h->shuttingDown) return;
    // A bounded core drain yields to controller commands between batches. A
    // queue may remain nonempty without another edge-triggered Mach wakeup.
    if (btusb_transport_ready(core))
        dispatch_async(queue, ^{ transport_ready_on_queue(h, core, queue); });
}
static bsbt_ioreturn (*transportCall)(void *, uint32_t, const void *, size_t, void *, size_t *);
static bsbt_ioreturn stall_transport_call(void *ctx, uint32_t selector, const void *input, size_t inputSize, void *output,
                                          size_t *outputSize) {
    return STALL_CALL("BigSurfBluetooth call", transportCall(ctx, selector, input, inputSize, output, outputSize));
}
static volatile sig_atomic_t stopped;
static void stop_signal(int number) { (void)number; stopped = 1; }

#define FLEX_CONNECT_HELPER "/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-flex-connect"
/* The connector translates the C state-machine boundary to the independently
 * serialized process controller. Calls and completions run on the core queue;
 * teardown waits only after leaving that queue. */
@interface BTUSBFlexConnector : NSObject
@property(nonatomic) dispatch_queue_t coreQueue;
@property(nonatomic) struct btusb *core;
@property(nonatomic, strong) BTUSBFlexProcess *process;
- (BOOL)waitForProcessExit;
@end
@implementation BTUSBFlexConnector
- (void)ensureProcess {
    if (self.process)
        return;
    __weak BTUSBFlexConnector *weakSelf = self;
    self.process = [[BTUSBFlexProcess alloc]
        initWithHelperPath:@FLEX_CONNECT_HELPER callbackQueue:self.coreQueue
        completion:^(unsigned generation, int result) {
            BTUSBFlexConnector *strongSelf = weakSelf;
            if (strongSelf.core)
                btusb_flex_auto_connect_complete(btusb_flex_of(strongSelf.core), generation, result);
        }];
}
- (int)startAddress:(const uint8_t *)address type:(unsigned)type generation:(unsigned)generation
          timeoutMs:(unsigned)timeoutMs {
    [self ensureProcess];
    return [self.process startAddress:address type:type generation:generation timeoutMs:timeoutMs];
}
- (void)cancelGeneration:(unsigned)generation {
    [self.process cancelGeneration:generation];
}
- (BOOL)waitForProcessExit {
    [self.process cancelAll];
    return !self.process || [self.process waitUntilIdleMs:BTUSB_FLEX_CONNECT_PROCESS_GRACE_MS];
}
@end
static int flex_connect_start(void *ctx, const uint8_t address[6], unsigned type, unsigned generation,
                              unsigned timeoutMs) {
    return [(__bridge BTUSBFlexConnector *)ctx startAddress:address type:type generation:generation timeoutMs:timeoutMs];
}
static void flex_connect_cancel(void *ctx, unsigned generation) {
    [(__bridge BTUSBFlexConnector *)ctx cancelGeneration:generation];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        struct btusb_options options;
        int parsed = btusb_parse_options(argc, argv, &options, stderr);
        if (parsed != BSBT_EXIT_OK) return parsed;
        if (options.help) return 0;
        options.notificationDriven = 1;
        BTUSBHost *h = [BTUSBHost new]; h->devices = [NSMutableDictionary new]; h->endpoints = [NSMutableDictionary new];
        struct btusb_ci ci = { (__bridge void *)h, ci_inspect, ci_respond, ci_frame,
            port_inspect, port_respond, port_power, port_connect, port_link, device_create,
            device_inspect, device_respond, device_release, endpoint_create, endpoint_inspect,
            endpoint_respond, endpoint_release, endpoint_doorbell, endpoint_state, endpoint_current,
            endpoint_complete, frame_now, registry_busy, restart_host_stack, request_runtime_wake };
        struct bsbt_io io = bsbt_iokit_boundary(&stopped);
        transportCall = io.call;
        io.call = stall_transport_call;
        dispatch_queue_t queue = dispatch_queue_create("org.bigsurf.btusb", DISPATCH_QUEUE_SERIAL);
        BTUSBFlexConnector *flexConnector = [BTUSBFlexConnector new];
        flexConnector.coreQueue = queue;
        options.flexAutoConnectCtx = (__bridge void *)flexConnector;
        options.flexAutoConnectStart = flex_connect_start;
        options.flexAutoConnectCancel = flex_connect_cancel;
        __block struct btusb *core = NULL;
        __block int result = BSBT_EXIT_TRANSPORT;
        signal(SIGINT, stop_signal); signal(SIGTERM, stop_signal);
        dispatch_sync(queue, ^{
            core = btusb_create(&options, &ci, &io, stderr);
            flexConnector.core = core;
            if (core) result = btusb_start(core);
        });
        if (!core) return BSBT_EXIT_TRANSPORT;
        if (result || stopped) {
            dispatch_sync(queue, ^{ flexConnector.core = NULL; btusb_destroy(core); });
            if (![flexConnector waitForProcessExit]) {
                fputs("bigsurf-btusb: Flex connect helper did not terminate during teardown\n", stderr);
                return BSBT_EXIT_TRANSPORT;
            }
            return stopped ? BSBT_EXIT_OK : result;
        }
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block int exitCode = BSBT_EXIT_OK;
        // A failed creation is retried in-process: exiting would release the
        // kernel binding, and the kernel driver then reloads the firmware.
        for (unsigned attempt = 1; !h->controller; ++attempt) {
            __block unsigned retryMs = 0;
            dispatch_sync(queue, ^{
                const IOUSBHostCIMessage caps = {
                    .control = (IOUSBHostCIMessageTypeControllerCapabilities << IOUSBHostCIMessageControlTypePhase) | IOUSBHostCIMessageControlNoResponse | IOUSBHostCIMessageControlValid | (1 << IOUSBHostCICapabilitiesMessageControlPortCountPhase),
                    .data0 = (1 << IOUSBHostCICapabilitiesMessageData0CommandTimeoutThresholdPhase) | (2 << IOUSBHostCICapabilitiesMessageData0ConnectionLatencyPhase), .data1 = 0 };
                const IOUSBHostCIMessage port = {
                    .control = (IOUSBHostCIMessageTypePortCapabilities << IOUSBHostCIMessageControlTypePhase) | IOUSBHostCIMessageControlNoResponse | IOUSBHostCIMessageControlValid | (1 << IOUSBHostCIPortCapabilitiesMessageControlPortNumberPhase),
                    .data0 = ((500 / 8) << IOUSBHostCIPortCapabilitiesMessageData0MaxPowerPhase), .data1 = 0 };
                NSMutableData *data = [NSMutableData dataWithBytes:&caps length:sizeof(caps)]; [data appendBytes:&port length:sizeof(port)];
                NSError *error = nil;
                h->controller = [[IOUSBHostControllerInterface alloc] initWithCapabilities:data queue:queue interruptRateHz:0 error:&error
                    commandHandler:^(IOUSBHostControllerInterface *c, IOUSBHostCIMessage command) {
                        (void)c; btusb_stall_enter_handler(&stall, "command handler", control_now());
                        btusb_command(core, &command); btusb_stall_leave_handler(&stall); }
                    doorbellHandler:^(IOUSBHostControllerInterface *c, IOUSBHostCIDoorbell *d, uint32_t n) {
                        (void)c; btusb_stall_enter_handler(&stall, "doorbell handler", control_now());
                        btusb_doorbells(core, d, n); btusb_stall_leave_handler(&stall); } interestHandler:controller_interest];
                if (!h->controller) {
                    fprintf(stderr, "bigsurf-btusb: controller creation failed: %s\n", error.localizedDescription.UTF8String ?: "unknown error");
                    retryMs = stopped ? 0 : btusb_controller_create_failed(core, attempt, error.localizedDescription.UTF8String);
                    if (!retryMs) exitCode = stopped ? BSBT_EXIT_OK : BSBT_EXIT_TRANSPORT;
                } else btusb_controller_ready(core, h->controller.uuid.UUIDString.UTF8String);
            });
            if (!h->controller && !retryMs) break;
            for (unsigned waited = 0; !h->controller && waited < retryMs && !stopped; waited += BSBT_WAIT_SLICE_MS)
                usleep(BSBT_WAIT_SLICE_MS * 1000);
            if (stopped && !h->controller) { exitCode = BSBT_EXIT_OK; break; }
        }
        if (h->controller) {
            __block struct flex_control_socket control = {.listener = -1, .client = -1};
            if (options.service && !options.dummy) {
                control.listener = control_open();
                if (control.listener < 0) fprintf(stderr, "bigsurf-btusb: Flex control socket unavailable: %s\n", strerror(errno));
            }
            dispatch_semaphore_t notificationsCancelled = dispatch_semaphore_create(0);
            __block dispatch_source_t transportSource = nil;
            dispatch_sync(queue, ^{
                mach_port_t port = bsbt_iokit_notification_port(&io);
                if (port != MACH_PORT_NULL) {
                    transportSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, queue);
                    dispatch_source_set_event_handler(transportSource, ^{
                        @autoreleasepool {
                            if (h->shuttingDown) return;
                            btusb_stall_enter_handler(&stall, "transport records", control_now());
                            if (bsbt_iokit_drain_notifications(port) < 0)
                                btusb_request_stop(core, BSBT_EXIT_TRANSPORT, "transport notification receive failed");
                            else transport_ready_on_queue(h, core, queue);
                            btusb_stall_leave_handler(&stall);
                        }
                    });
                    dispatch_source_set_cancel_handler(transportSource, ^{
                        // GCD has released its watch before the receive right is closed.
                        btusb_transport_close(core);
                        dispatch_semaphore_signal(notificationsCancelled);
                    });
                    dispatch_resume(transportSource);
                    // Also drain records already present before the watch was installed.
                    transport_ready_on_queue(h, core, queue);
                } else if (!options.dummy) {
                    btusb_request_stop(core, BSBT_EXIT_TRANSPORT, "transport notification port unavailable");
                }
            });
            dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
            dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, BTUSB_TICK_MS * NSEC_PER_MSEC, NSEC_PER_MSEC);
            __block unsigned tickMs = BTUSB_TICK_MS;
            dispatch_source_set_event_handler(timer, ^{
                @autoreleasepool {
                    uint32_t exception = atomic_exchange(&pendingException, 0);
                    if (exception) {
                        btusb_controller_exception(core, exception - 1u);
                        // The SDK requires destruction on fatal controller exceptions;
                        // a terminated service cannot complete the normal disconnect grace.
                        exitCode = BSBT_EXIT_PROTOCOL;
                        dispatch_source_cancel(timer); dispatch_semaphore_signal(done);
                        return;
                    }
                    if (stopped) btusb_request_stop(core, BSBT_EXIT_OK, "signal");
                    btusb_stall_enter_handler(&stall, "tick", control_now());
                    btusb_tick(core);
                    control_tick(&control, core);
                    btusb_stall_leave_handler(&stall);
                    if (btusb_finished(core, &exitCode)) { dispatch_source_cancel(timer); dispatch_semaphore_signal(done); return; }
                    /* Isochronous SCO frames complete on their own 1 ms frame. */
                    unsigned wantMs = btusb_tick_interval_ms(core);
                    if (wantMs != tickMs) {
                        tickMs = wantMs;
                        dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(wantMs * NSEC_PER_MSEC)),
                                                  wantMs * NSEC_PER_MSEC, wantMs == 1 ? 100 * NSEC_PER_USEC : NSEC_PER_MSEC);
                    }
                }
            });
            dispatch_resume(timer);
            /* #790: off the controller queue, so it runs while that queue is blocked. */
            dispatch_queue_t watchQueue = dispatch_queue_create("org.bigsurf.btusb.stall", DISPATCH_QUEUE_SERIAL);
            dispatch_source_t watchdog = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, watchQueue);
            dispatch_source_set_timer(watchdog, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), 250 * NSEC_PER_MSEC,
                                      50 * NSEC_PER_MSEC);
            dispatch_source_set_event_handler(watchdog, ^{
                char line[200];
                if (btusb_stall_check(&stall, control_now(), BTUSB_STALL_REPORT_MS, line, sizeof(line))) stall_report(line);
            });
            dispatch_resume(watchdog);
            struct btusb_flex_hid *flexHID = options.dummy ? NULL : btusb_flex_hid_start(core, queue);
            dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
            dispatch_source_cancel(watchdog);
            btusb_flex_hid_stop(flexHID);
            dispatch_sync(queue, ^{
                h->shuttingDown = YES;
                if (control.client >= 0) close(control.client);
                if (control.listener >= 0) { close(control.listener); unlink(BSBT_FLEX_SOCKET); }
                [h->controller destroy]; h->controller = nil;
                [h->endpoints removeAllObjects]; [h->devices removeAllObjects];
                if (transportSource) dispatch_source_cancel(transportSource);
                else { btusb_transport_close(core); dispatch_semaphore_signal(notificationsCancelled); }
            });
            dispatch_semaphore_wait(notificationsCancelled, DISPATCH_TIME_FOREVER);
            dispatch_source_set_event_handler(timer, ^{});
        }
        dispatch_sync(queue, ^{ flexConnector.core = NULL; btusb_destroy(core); });
        if (![flexConnector waitForProcessExit]) {
            fputs("bigsurf-btusb: Flex connect helper did not terminate during teardown\n", stderr);
            return BSBT_EXIT_TRANSPORT;
        }
        return exitCode;
    }
}
