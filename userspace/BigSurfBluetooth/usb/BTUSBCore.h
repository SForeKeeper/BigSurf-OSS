/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bigsurf-btusb core: a synthetic full-speed USB Bluetooth Primary Controller
 * presented through Apple's IOUSBHostControllerInterface (AppleUSBUserHCI),
 * bridged to the BigSurfBluetooth packet user client.
 *
 * The core is plain C and runs on one serial queue. It never calls the
 * framework or IOKit directly: the controller-interface state machines are
 * reached through struct btusb_ci (one entry per Apple method, implemented by
 * BTUSBHostCI.m in production and by a header-faithful fake in host tests),
 * and the kernel transport through struct bsbt_io (BTIOKit.c / scripted fake).
 *
 * Message layouts and constants come from the SDK header
 * IOUSBHost.framework/Headers/IOUSBHostControllerInterfaceDefinitions.h, which
 * is C and is included here so no layout is copied.
 */
#ifndef BIGSURF_BTUSB_CORE_H
#define BIGSURF_BTUSB_CORE_H
#include "BTControl.h"
#include <IOUSBHost/IOUSBHostControllerInterfaceDefinitions.h>
#include <stdint.h>
#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BTUSB_ROOT_PORT 1u
#define BTUSB_MAX_DEVICES 2u            /* addresses 1..2; one port, so one is in use */
#define BTUSB_MAX_ENDPOINTS 8u          /* EP0, 0x81, 0x82, 0x02, 0x83, 0x03 */
#define BTUSB_DEFAULT_VID 0x8087u       /* Read Version USB vid/pid TLV on this chip */
#define BTUSB_DEFAULT_PID 0x0037u
#define BTUSB_DUMMY_VID 0x1209u         /* pid.codes test VID/PID */
#define BTUSB_DUMMY_PID 0x0001u
#define BTUSB_DUMMY_MAX_SECONDS 120u
#define BTUSB_BRIDGE_MAX_SECONDS 600u
#define BTUSB_LIMIT_SECONDS 1800u
#define BTUSB_TEARDOWN_GRACE_MS 3000u   /* wait for DeviceDestroy after disconnect */
#define BTUSB_RECONNECT_DELAY_MS 500u
#define BTUSB_TICK_MS 20u
/* #793: bluetoothd configures a controller only in its own start-up, after
 * IOKitWaitQuiet(); one already past it registers a controller that appears
 * later and never opens it. A service bridge whose controller got no host
 * command this long after it was ready, with the registry quiet this long,
 * restarts bluetoothd once. At boot bluetoothd opens it under 1 s after quiet. */
#define BTUSB_HOST_SETUP_WAIT_MS 15000u
#define BTUSB_HOST_SETUP_QUIET_MS 10000u
#define BTUSB_SERVICE_RETRY_MS 1000u    /* service attach backoff: 1 s doubling */
#define BTUSB_SERVICE_RETRY_MAX_MS 30000u
/* A service attach waits for the kernel driver's firmware start to end
 * (Online or Failed) up to the driver's own firmware deadline
 * (kexts/BigSurfBluetooth/Controller.cpp firmware(): 120 s). */
#define BTUSB_SERVICE_START_WAIT_MS 120000u
/* IOUSBHostControllerInterface creation is retried in-process while the
 * kernel binding is kept: a process exit releases the binding and the kernel
 * driver then resets the controller and reloads its firmware. */
#define BTUSB_HOSTCI_RETRY_MS 1000u
#define BTUSB_HOSTCI_ATTEMPTS 30u

/* Bluetooth Core spec Vol 4 Part B §2.1 full-speed endpoint sizes. */
#define BTUSB_EP0_MPS 64u
#define BTUSB_EVENT_EP 0x81u
#define BTUSB_EVENT_MPS 16u
#define BTUSB_ACL_IN_EP 0x82u
#define BTUSB_ACL_OUT_EP 0x02u
#define BTUSB_ACL_MPS 64u
#define BTUSB_SCO_IN_EP 0x83u
#define BTUSB_SCO_OUT_EP 0x03u
#define BTUSB_SCO_ALTS 6u               /* alt 0..5: 0, 9, 17, 25, 33, 49 bytes */
/* Isochronous MaxPacketSize of each SCO alternate (BTUSBDescriptors.c). */
extern const uint8_t btusb_sco_mps[BTUSB_SCO_ALTS];
#define BTUSB_SCO_PACKET 258u           /* 3-byte SCO header + 255 */
#define BTUSB_SCO_OUT_QUEUE 32u         /* host SCO packets awaiting the transport */
#define BTUSB_SCO_FIFO 1024u            /* controller SCO payload for 0x83 (64 ms at 16 B/ms) */
#define BTUSB_SCO_LINKS 3u
#define BTUSB_SCO_NO_HANDLE 0xffffu
#define BTUSB_SCO_TICK_MS 1u            /* tick period while an SCO alternate is selected */
#define BTUSB_STATS_MS 10000u           /* traffic counter line period */

/*
 * The submit selector is called with IOConnectCallStructMethod; inputs over
 * 4096 bytes (io_struct_inband_t) go out-of-line, which UserClient.cpp
 * rejects. So one outbound packet is at most 4096 - SubmitHeader.
 */
#define BTUSB_MAX_OUT_PACKET (4096u - BSBT_SUBMIT_HEADER_SIZE)
#define BTUSB_COMMAND_QUEUE 8u
#define BTUSB_ACL_OUT_QUEUE 16u
#define BTUSB_EVENT_QUEUE 256u
#define BTUSB_EVENT_RESERVE 8u          /* event slots kept for bridge-made events */
/* ~2.3 s of Flex BLE notifications at the 110/s seen in a multi-finger gesture. */
#define BTUSB_ACL_IN_QUEUE 256u
#define BTUSB_MAX_UNIT 64u              /* messages in one transfer unit */

/*
 * Controller-interface boundary. Each function is one method of Apple's
 * state-machine classes (IOUSBHostCI{Controller,Port,Device,Endpoint}StateMachine
 * .h); "respond" returns 1 when the response was sent. Devices are keyed by
 * USB address, endpoints by (address, endpoint address).
 */
struct btusb_ci {
    void *ctx;
    int (*controller_inspect)(void *ctx, const IOUSBHostCIMessage *command);
    int (*controller_respond)(void *ctx, const IOUSBHostCIMessage *command, IOUSBHostCIMessageStatus status);
    int (*controller_respond_frame)(void *ctx, const IOUSBHostCIMessage *command, IOUSBHostCIMessageStatus status,
                                    uint64_t frame, uint64_t timestamp);
    /* Port: getPortStateMachineForCommand / ForPort. */
    int (*port_inspect)(void *ctx, const IOUSBHostCIMessage *command);
    int (*port_respond)(void *ctx, const IOUSBHostCIMessage *command, IOUSBHostCIMessageStatus status);
    void (*port_set_powered)(void *ctx, unsigned port, int powered);
    void (*port_set_connected)(void *ctx, unsigned port, int connected);
    int (*port_update_link)(void *ctx, unsigned port, IOUSBHostCILinkState state, IOUSBHostCIDeviceSpeed speed,
                            int inhibitChange);
    /* initWithInterface:command: then respondToCommand:status:deviceAddress:. */
    int (*device_create)(void *ctx, const IOUSBHostCIMessage *command, IOUSBHostCIMessageStatus status, unsigned address);
    int (*device_inspect)(void *ctx, unsigned address, const IOUSBHostCIMessage *command);
    int (*device_respond)(void *ctx, unsigned address, const IOUSBHostCIMessage *command, IOUSBHostCIMessageStatus status);
    void (*device_release)(void *ctx, unsigned address);
    /* initWithInterface:command: then respondToCommand:status:. */
    int (*endpoint_create)(void *ctx, const IOUSBHostCIMessage *command, IOUSBHostCIMessageStatus status);
    int (*endpoint_inspect)(void *ctx, unsigned address, unsigned endpoint, const IOUSBHostCIMessage *command);
    int (*endpoint_respond)(void *ctx, unsigned address, unsigned endpoint, const IOUSBHostCIMessage *command,
                            IOUSBHostCIMessageStatus status);
    void (*endpoint_release)(void *ctx, unsigned address, unsigned endpoint);
    int (*endpoint_doorbell)(void *ctx, unsigned address, unsigned endpoint, IOUSBHostCIDoorbell doorbell);
    IOUSBHostCIEndpointState (*endpoint_state)(void *ctx, unsigned address, unsigned endpoint);
    /* SDK cursor may still point at a NoResponse prefix. Core walks that
     * prefix locally; endpoint_complete receives only a response-enabled
     * message, which the SDK reaches by skipping the prefix and Link entries.
     * Completion length belongs to that message, not the preceding messages. */
    const IOUSBHostCIMessage *(*endpoint_current)(void *ctx, unsigned address, unsigned endpoint);
    int (*endpoint_complete)(void *ctx, unsigned address, unsigned endpoint, const IOUSBHostCIMessage *message,
                             IOUSBHostCIMessageStatus status, uint32_t length);
    /* Current 1 ms frame number and its mach_absolute_time. */
    void (*frame_now)(void *ctx, uint64_t *frame, uint64_t *timestamp);
    /* #793 (optional): 1 while the I/O Registry is busy, so IOKitWaitQuiet()
     * would still wait; restart bluetoothd, 1 when it was signalled. */
    int (*registry_busy)(void *ctx);
    int (*restart_host_stack)(void *ctx);
    /* Schedule the power owner's interval-scoped exit. The core observes D0
     * through the normal packet queue, including a wake already in progress. */
    void (*request_runtime_wake)(void *ctx, uint64_t generation);
};

struct btusb_options {
    int dummy, verbose, idGiven;
    int compatStaticRandom; /* inject LE Set Random Address after every own Reset */
    int compatScanFilter; /* opt-in diagnostic; never changes Own_Address_Type */
    int notificationDriven; /* production queue notifications; tests may retain tick polling */
    int service; /* launchd daemon: no time limit, retrying attach, timestamped log */
    int flexRawAutoConnect; /* explicit fallback; signed CoreBluetooth helper is the default */
    int help; /* --help printed usage; caller exits successfully */
    uint16_t vid, pid;
    unsigned maxSeconds;
    /* Persistent state root (BTUSB_STATE_ROOT in bridge mode); NULL in tests. */
    const char *stateRoot;
    /* Production wrapper boundary. The helper runs off the core queue and its
     * exit is reported with btusb_flex_auto_connect_complete. */
    void *flexAutoConnectCtx;
    int (*flexAutoConnectStart)(void *ctx, const uint8_t address[6], unsigned type, unsigned generation,
                                unsigned timeoutMs);
    void (*flexAutoConnectCancel)(void *ctx, unsigned generation);
};

struct btusb;

int btusb_parse_options(int argc, char **argv, struct btusb_options *options, FILE *err);
void btusb_usage(FILE *out);

/* ci or io may be NULL only where noted; log receives every trace line. */
struct btusb *btusb_create(const struct btusb_options *options, const struct btusb_ci *ci, const struct bsbt_io *io,
                           FILE *log);
void btusb_destroy(struct btusb *u);
/* Root check; bridge opens/maps, powers on if needed, waits Online and binds. Returns BSBT_EXIT_*. */
int btusb_start(struct btusb *u);
/* IOUSBHostControllerInterface creation attempt `attempt` (from 1) failed with
 * `error`. Drains the bound transport and returns the delay in ms before the
 * next attempt, or 0 to give up (stopping, or BTUSB_HOSTCI_ATTEMPTS used). */
unsigned btusb_controller_create_failed(struct btusb *u, unsigned attempt, const char *error);
/* ci becomes usable (IOUSBHostControllerInterface created). */
void btusb_controller_ready(struct btusb *u, const char *uuid);
void btusb_command(struct btusb *u, const IOUSBHostCIMessage *command);
void btusb_doorbells(struct btusb *u, const IOUSBHostCIDoorbell *doorbells, uint32_t count);
/* Drain/services one bounded batch. Returns 1 if budget exhausted: schedule another batch. */
int btusb_transport_ready(struct btusb *u);
void btusb_tick(struct btusb *u);
/* Period the wrapper should tick at: BTUSB_SCO_TICK_MS while the host has an
 * SCO alternate selected (isochronous frames complete on their 1 ms frame),
 * BTUSB_TICK_MS otherwise. */
unsigned btusb_tick_interval_ms(const struct btusb *u);
void btusb_request_stop(struct btusb *u, int exitCode, const char *reason);
void btusb_controller_exception(struct btusb *u, uint32_t exceptionType);
/* 1 once teardown may finish (device destroyed or grace elapsed); sets *exitCode. */
int btusb_finished(struct btusb *u, int *exitCode);
/* Closes the kernel client (ends the transport generation). Idempotent. */
void btusb_transport_close(struct btusb *u);

/* Flex keyboard support (BTUSBFlex.h); NULL in dummy mode. Core queue only. */
struct btusb_flex *btusb_flex_of(struct btusb *u);
/* Called on the core queue when the flex module reports BTUSB_FLEX_NOTIFY_*. */
void btusb_set_flex_notify(struct btusb *u, void (*notify)(void *ctx, unsigned what), void *ctx);

/* One line through the core's (timestamped) log. Core queue only. */
void btusb_log(struct btusb *u, const char *line);
/* Narrow daemon control on the existing serial queue. start returns 1 while
 * an update is pending, 0 with a final reply. result returns 1 until final.
 * *status is a BSBT_EXIT_* value; one caller at a time. */
int btusb_flex_control(struct btusb *u, unsigned operation, unsigned value, char *reply, size_t capacity, int *status);
int btusb_flex_control_result(struct btusb *u, char *reply, size_t capacity, int *status);
/* Rewrites an LE Read Local Supported Features Command Complete in place
 * (DLE/2M/Coded cleared); 1 if it changed anything. */
int btusb_compat_le_features(uint8_t *b, unsigned n);

/* Descriptors, exposed for tests. Returns length or 0. */
size_t btusb_device_descriptor(const struct btusb_options *o, uint8_t *out, size_t capacity);
size_t btusb_config_descriptor(const struct btusb_options *o, uint8_t *out, size_t capacity);
size_t btusb_string_descriptor(const struct btusb_options *o, unsigned index, uint8_t *out, size_t capacity);
const char *btusb_message_type_name(unsigned type);

#ifdef __cplusplus
}
#endif
#endif
