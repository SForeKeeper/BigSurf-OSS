/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Serial core for the synthetic USB Bluetooth controller. Apple USB host
 * commands feed the endpoint state machines here; HCI packets are serialized
 * to the kernel transport, and controller records are queued back to the host.
 */
#include "BTUSBCore.h"
#include "BTUSBFlex.h"
#include "BTUSBPenObserve.h"
#include "BTUSBSmp.h"
#include "BTUSBStore.h"
#include <unistd.h>
#include <IOKit/IOReturn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct packet {
    unsigned length, offset;
    int zlp;
    uint8_t bytes[BSBT_MAX_PACKET];
};
struct ring {
    struct packet *p;
    unsigned capacity, head, count;
};
enum flex_disconnect_phase {
    FLEX_DISCONNECT_NONE = 0,
    FLEX_DISCONNECT_HELD,
    FLEX_DISCONNECT_READY,
    FLEX_DISCONNECT_RESPONSE,
    FLEX_DISCONNECT_CREDITS,
};
struct endpoint {
    unsigned address, ep;
    int used;
    const IOUSBHostCIMessage *cursor;
    unsigned unitMessages;
    IOUSBHostCIMessageStatus deferredError;
    int shortPacket, aclLoaded;
    const IOUSBHostCIMessage *scheduledIso;
    uint64_t scheduledFrame; /* extend the CI frame byte while a descriptor is pending */
    uint64_t isoFrame; /* frame of the last ASAP isochronous completion */
};
struct btusb {
    struct btusb_options o;
    struct btusb_ci ci;
    struct bsbt_io io;
    FILE *log;
    int opened, bound, ready, powered, connected, stopping, exitCode, device;
    /* #793: host setup watch from controller ready (see BTUSB_HOST_SETUP_WAIT_MS). */
    uint64_t readyAt, quietSince;
    int hostSeen, quietKnown, hostRestarted;
    uint64_t began, stopAt, reconnectAt, generation, token, flight, flightAt, retryAt;
    uint64_t resetGeneration, resetToken, resetAt;
    unsigned observerCommand; /* post-rewrite opcode for the one in-flight USB TX */
    unsigned resetPhase;
    unsigned attempts, config, alt;
    unsigned randomPending, randomPhase, randomTxDone, randomReplyDone, hostRandomSinceReset;
    uint64_t randomAt, randomToken;
    uint8_t randomAddress[6], localVersion[14];
    uint8_t halted[256];
    int reconnecting, reprobeOnOnline, retainedSuspend, parked, wakeRequested, parkedControl;
    uint64_t wakeDeadline, controlDeadline, refusalDeadline, firstLiveFrame;
    uint64_t replacementDeadline, replacedGeneration, interruptedResetDeadline;
    uint64_t submitStatusAt; /* a declined Prepare can leave the same generation Online */
    int serviceRecovery, servicePowerRequested;
    uint64_t serviceAt;
    unsigned serviceAttempts, serviceDelay;
    struct ring command, aclOut, event, aclIn;
    struct endpoint endpoints[BTUSB_MAX_ENDPOINTS];
    uint8_t reply[512], control[BTUSB_MAX_OUT_PACKET], acl[BTUSB_MAX_OUT_PACKET];
    unsigned replyLength, replyOffset, controlLength, controlExpected, aclLength;
    int controlKind, controlStall, controlActive, controlIn;
    struct btusb_flex *flex;
    /* The reason-0x13 Disconnect is one private controller command after the
     * host has received its Command Status. No command on the Flex handle or
     * later Reset after a non-teardown command may overtake it; CREDITS waits
     * when the controller replies with Num_HCI_Command_Packets == 0. */
    uint8_t flexDisconnect[6];
    unsigned flexDisconnectPhase;
    int flexDisconnectLinkLost, controllerNoCredit;
    uint64_t flexDisconnectGeneration, flexDisconnectAt, flexDisconnectResponseAt;
    struct btusb_pen_observer pen;
    int stateDir;
    void (*flexNotify)(void *ctx, unsigned what);
    void *flexNotifyCtx;
    /* SCO (#601). OUT: host bytes from 0x03 reassembled into packets for
     * scoOut. IN: controller payload for the active handle in scoFifo, sent on
     * 0x83 as one packet of 3 * MaxPacketSize - 3 bytes per three frames. */
    struct ring scoOut;
    uint8_t sco[BTUSB_SCO_PACKET], scoFifo[BTUSB_SCO_FIFO], scoGroup[3 * 49];
    unsigned scoLength, scoFifoHead, scoFifoCount, scoGroupLength, scoGroupOffset, scoHandle, scoHeader;
    int scoOutExpired; /* a packet can span USB frames on either side of D3 */
    struct { unsigned handle, linkType, airMode; } scoLinks[BTUSB_SCO_LINKS];
    unsigned scoLinkCount;
    unsigned aclTx, aclRx, scoTx, scoRx, scoSetup, scoAccept, scoInFrames, scoUnderflow;
    unsigned scoInDropped, scoOutDropped, scoBadHandle;
    unsigned aclCompleted, aclFlushed;
    /* Backpressure toward the kernel record queue (Linux btusb leaves the bulk-in
     * and interrupt-in URBs unsubmitted instead). inHeld: the last drain stopped
     * because aclIn or event had no room; inPending: records may remain without
     * another Mach wakeup, so a doorbell or tick drains again. The counters count
     * hold episodes per ring for the traffic line. */
    int inHeld, inPending;
    unsigned aclInFull, eventFull;
    /* Read Clock commands with Which_Clock 0 awaiting their reply, oldest
     * first: the Connection_Handle the host sent (see read_clock_reply). */
    unsigned readClockHandle[4], readClockCount;
    /* Host submissions awaiting their first Status/Complete. No opcode can
     * overlap a private update: enter only at a fully drained command boundary. */
    unsigned hostCommands;
    unsigned flexControlPhase, flexControlTx, flexControlReply, flexControlValue;
    uint64_t flexControlAt, flexControlToken;
    int flexControlStatus;
    char flexControlText[BSBT_FLEX_CONTROL_REPLY];
    unsigned statsLast[15];
    uint64_t statsAt;
};
static uint64_t now(const struct btusb *u) {
    if (u->io.now_ms)
        return u->io.now_ms(u->io.ctx);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static void trace(struct btusb *u, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void trace_timestamp(struct btusb *u) {
    struct timespec t;
    struct tm local;
    char date[32], zone[8];
    if (clock_gettime(CLOCK_REALTIME, &t) || !localtime_r(&t.tv_sec, &local))
        return;
    date[0] = zone[0] = '\0';
    if (!strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local) ||
        !strftime(zone, sizeof(zone), "%z", &local))
        return;
    fprintf(u->log, "%s.%03ld%s ", date, (long)(t.tv_nsec / 1000000L), zone);
}
static void trace(struct btusb *u, const char *fmt, ...) {
    if (!u->log)
        return;
    if (u->o.service)
        trace_timestamp(u);
    va_list a;
    va_start(a, fmt);
    vfprintf(u->log, fmt, a);
    va_end(a);
    fputc('\n', u->log);
    fflush(u->log);
}
/* Deliberately decode only transport/HCI headers: never dump parameters,
 * event return data, ACL payloads, addresses, link keys or pairing secrets. */
static void trace_packet(struct btusb *u, const char *action, unsigned packetType,
                         const uint8_t *b, unsigned n) {
    if (!u->o.verbose) return;
    if (packetType == BSBT_PACKET_COMMAND && n >= 3) {
        unsigned opcode = b[0] | ((unsigned)b[1] << 8);
        trace(u, "HCI %s command opcode=0x%04x ogf=0x%02x ocf=0x%03x plen=%u bytes=%u",
              action, opcode, opcode >> 10, opcode & 0x3ff, b[2], n);
    } else if (packetType == BSBT_PACKET_EVENT && n >= 2) {
        trace(u, "HCI %s event code=0x%02x plen=%u bytes=%u", action, b[0], b[1], n);
        if (b[0] == 0x0e && n >= 5) {
            unsigned opcode = b[3] | ((unsigned)b[4] << 8);
            if (n >= 6)
                trace(u, "HCI %s CommandComplete ncmd=%u opcode=0x%04x status=0x%02x", action, b[2], opcode, b[5]);
            else
                trace(u, "HCI %s CommandComplete ncmd=%u opcode=0x%04x status=absent", action, b[2], opcode);
        } else if (b[0] == 0x0f && n >= 6) {
            trace(u, "HCI %s CommandStatus ncmd=%u opcode=0x%04x status=0x%02x",
                  action, b[3], b[4] | ((unsigned)b[5] << 8), b[2]);
        } else if (b[0] == 0x3e && n >= 3) {
            trace(u, "HCI %s LEMeta subevent=0x%02x", action, b[2]);
        }
    } else if (packetType == BSBT_PACKET_ACL && n >= 4) {
        trace(u, "HCI %s ACL handle=0x%03x length=%u", action,
              (b[0] | ((unsigned)b[1] << 8)) & 0xfff, b[2] | ((unsigned)b[3] << 8));
    }
}
static void trace_event_queue(struct btusb *u, const char *action) {
    if (!u->o.verbose) return;
    for (unsigned i = 0; i < u->event.count; ++i) {
        const struct packet *p = &u->event.p[(u->event.head + i) % u->event.capacity];
        trace_packet(u, action, BSBT_PACKET_EVENT, p->bytes, p->length);
        trace(u, "event %s offset=%u bytes=%u depth=%u position=%u", action,
              p->offset, p->length, u->event.count, i);
    }
}
static int trace_event_posted(struct btusb *u) {
    for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; ++i) {
        struct endpoint *e = &u->endpoints[i];
        if (!e->used || e->ep != BTUSB_EVENT_EP ||
            u->ci.endpoint_state(u->ci.ctx, e->address, e->ep) != IOUSBHostCIEndpointStateActive) continue;
        const IOUSBHostCIMessage *m = e->cursor ? e->cursor : u->ci.endpoint_current(u->ci.ctx, e->address, e->ep);
        return m && (m->control & IOUSBHostCIMessageControlValid);
    }
    return 0;
}
static unsigned type(const IOUSBHostCIMessage *m) {
    return (m->control & IOUSBHostCIMessageControlType) >> IOUSBHostCIMessageControlTypePhase;
}
static int push(struct ring *r, const uint8_t *b, unsigned n) {
    if (r->count == r->capacity || n > BSBT_MAX_PACKET)
        return 0;
    struct packet *p = &r->p[(r->head + r->count) % r->capacity];
    p->length = n;
    p->offset = 0;
    p->zlp = 0;
    memcpy(p->bytes, b, n);
    ++r->count;
    return 1;
}
static void pop(struct ring *r) {
    if (r->count) {
        r->head = (r->head + 1) % r->capacity;
        --r->count;
    }
}
/*
 * SCO over the isochronous endpoints (#601), the device side of Linux btusb.
 * The transport carries SCO as packet type 3 both ways (btintel_pcie
 * BTINTEL_PCIE_HCI_SCO_PKT), so SCO travels over HCI unless the host asks for
 * an offload data path; no vendor command is needed to select it.
 *
 * OUT 0x03: the host splits each SCO packet over frames of at most
 * MaxPacketSize bytes (btusb __fill_isoc_descriptor); the bytes are a stream
 * parsed by header length as btusb_recv_isoc does, and each complete packet
 * for a known SCO handle is queued for the transport (oldest dropped when
 * full). A packet for an unknown handle discards the rest of its frame, since
 * the host starts every packet on a frame.
 *
 * IN 0x83: a USB controller sends one packet of 3 * MaxPacketSize - 3 payload
 * bytes per three frames (Core Vol 4 Part B 2.1.1: 24/48/72 bytes for
 * alternates 1/2/3), and the controller here produces packets of its own
 * size. Its payload is buffered per handle and re-cut to that size, so the
 * IN rate matches the alternate exactly. A group starts only when a full
 * payload is buffered; until then frames complete empty (underflow).
 */
static unsigned sco_mps(const struct btusb *u) { return u->alt < BTUSB_SCO_ALTS ? btusb_sco_mps[u->alt] : 0; }
static unsigned sco_le16(const uint8_t *b) { return b[0] | ((unsigned)b[1] << 8); }
static void sco_stream_reset(struct btusb *u) {
    u->scoLength = u->scoFifoHead = u->scoFifoCount = u->scoGroupLength = u->scoGroupOffset = 0;
    u->scoHandle = BTUSB_SCO_NO_HANDLE;
}
static int sco_link_index(const struct btusb *u, unsigned handle) {
    for (unsigned i = 0; i < u->scoLinkCount; ++i)
        if (u->scoLinks[i].handle == handle) return (int)i;
    return -1;
}
static void sco_fifo_drop(struct btusb *u, unsigned n) {
    if (n > u->scoFifoCount) n = u->scoFifoCount;
    u->scoFifoHead = (u->scoFifoHead + n) % BTUSB_SCO_FIFO;
    u->scoFifoCount -= n;
}
static void sco_controller_packet(struct btusb *u, const uint8_t *b, unsigned n) {
    /* RuntimeCore::inboundLength and bsbt_decode_record already enforce the HCI
     * SCO header length, as btintel_pcie_receive_packet does before HCI. Check
     * only the live-link fact that can change after the kernel queued it. */
    unsigned handle = sco_le16(b) & 0xfff, length = n - 3;
    if (sco_link_index(u, handle) < 0) {
        ++u->scoBadHandle;
        return;
    }
    ++u->scoRx;
    if (!sco_mps(u)) { /* no alternate selected: the host reads no SCO */
        ++u->scoInDropped;
        return;
    }
    if (handle != u->scoHandle) {
        if (u->scoHandle != BTUSB_SCO_NO_HANDLE && u->scoFifoCount) ++u->scoInDropped;
        u->scoFifoHead = u->scoFifoCount = 0;
        u->scoHandle = handle;
    }
    u->scoHeader = sco_le16(b) & 0x3fff; /* handle and Packet_Status_Flag */
    b += 3;
    if (u->scoFifoCount + length > BTUSB_SCO_FIFO) {
        unsigned drop = u->scoFifoCount + length - BTUSB_SCO_FIFO;
        drop += drop & 1u; /* keep 16-bit sample alignment */
        sco_fifo_drop(u, drop);
        ++u->scoInDropped;
    }
    for (unsigned i = 0; i < length; ++i)
        u->scoFifo[(u->scoFifoHead + u->scoFifoCount + i) % BTUSB_SCO_FIFO] = b[i];
    u->scoFifoCount += length;
}
static unsigned sco_in_frame(struct btusb *u, uint8_t *b, unsigned n) {
    unsigned mps = sco_mps(u);
    if (!mps)
        return 0;
    ++u->scoInFrames;
    if (u->scoGroupOffset == u->scoGroupLength) {
        unsigned payload = 3 * mps - 3;
        u->scoGroupOffset = u->scoGroupLength = 0;
        if (u->scoHandle == BTUSB_SCO_NO_HANDLE)
            return 0;
        if (u->scoFifoCount < payload) {
            ++u->scoUnderflow;
            return 0;
        }
        u->scoGroup[0] = (uint8_t)(u->scoHeader & 0xff);
        u->scoGroup[1] = (uint8_t)(u->scoHeader >> 8);
        u->scoGroup[2] = (uint8_t)payload;
        for (unsigned i = 0; i < payload; ++i)
            u->scoGroup[3 + i] = u->scoFifo[(u->scoFifoHead + i) % BTUSB_SCO_FIFO];
        sco_fifo_drop(u, payload);
        u->scoGroupLength = payload + 3;
    }
    unsigned done = u->scoGroupLength - u->scoGroupOffset;
    if (done > mps) done = mps;
    if (done > n) done = n;
    memcpy(b, u->scoGroup + u->scoGroupOffset, done);
    u->scoGroupOffset += done;
    return done;
}
static void sco_host_bytes(struct btusb *u, const uint8_t *b, unsigned n, int expired) {
    while (n) {
        if (!u->scoLength)
            u->scoOutExpired = 0;
        u->scoOutExpired |= expired;
        unsigned want = u->scoLength < 3 ? 3u : 3u + u->sco[2], take = want - u->scoLength;
        if (take > n) take = n;
        memcpy(u->sco + u->scoLength, b, take);
        u->scoLength += take;
        b += take;
        n -= take;
        if (u->scoLength == 3 && sco_link_index(u, sco_le16(u->sco) & 0xfff) < 0) {
            ++u->scoBadHandle;
            u->scoLength = 0;
            return;
        }
        if (u->scoLength < 3 || u->scoLength != 3u + u->sco[2])
            continue;
        if (u->scoOutExpired) {
            ++u->scoOutDropped;
            u->scoLength = 0;
            continue;
        }
        if (u->scoOut.count == u->scoOut.capacity) {
            pop(&u->scoOut);
            ++u->scoOutDropped;
        }
        if (u->sco[2])
            push(&u->scoOut, u->sco, u->scoLength);
        u->scoLength = 0;
    }
}
static void sco_purge_handle(struct btusb *u, unsigned handle) {
    struct ring *r = &u->scoOut;
    unsigned kept = 0;
    for (unsigned i = 0; i < r->count; ++i) {
        struct packet *p = &r->p[(r->head + i) % r->capacity];
        if ((sco_le16(p->bytes) & 0xfff) == handle) continue;
        if (kept != i) {
            struct packet *q = &r->p[(r->head + kept) % r->capacity];
            q->length = p->length;
            q->offset = 0;
            memcpy(q->bytes, p->bytes, p->length);
        }
        ++kept;
    }
    r->count = kept;
    if (u->scoLength >= 2 && (sco_le16(u->sco) & 0xfff) == handle) u->scoLength = 0;
    if (handle == u->scoHandle) {
        u->scoFifoHead = u->scoFifoCount = u->scoGroupLength = u->scoGroupOffset = 0;
        u->scoHandle = BTUSB_SCO_NO_HANDLE;
    }
}
static void sco_clear(struct btusb *u) {
    u->scoOut.count = 0;
    u->scoLinkCount = 0;
    sco_stream_reset(u);
}
static void flex_disconnect_forget(struct btusb *u) {
    u->flexDisconnectPhase = FLEX_DISCONNECT_NONE;
    u->flexDisconnectLinkLost = 0;
    u->flexDisconnectGeneration = u->flexDisconnectAt = u->flexDisconnectResponseAt = 0;
    memset(u->flexDisconnect, 0, sizeof(u->flexDisconnect));
}
static void flex_disconnect_clear(struct btusb *u, enum btusb_flex_disconnect_outcome outcome,
                                  uint64_t elapsedMs) {
    if (u->flexDisconnectPhase && u->flex)
        btusb_flex_disconnect_outcome(u->flex, outcome, elapsedMs, 0);
    flex_disconnect_forget(u);
}
/* Promote at the 100 ms deadline before any later host command is observed.
 * Only HELD is re-validated here: once READY, a queued host Reset's
 * enqueue-time reset_links() must not cancel the already-promoted Disconnect;
 * controller Disconnection Complete cancels READY in btusb_transport_ready. */
static void flex_disconnect_prepare(struct btusb *u, uint64_t t) {
    if (u->flexDisconnectPhase != FLEX_DISCONNECT_HELD)
        return;
    if (!btusb_flex_disconnect_current(u->flex, u->flexDisconnectGeneration)) {
        flex_disconnect_clear(u, BTUSB_FLEX_DISCONNECT_CANCELLED, t - u->flexDisconnectAt);
        return;
    }
    if (t - u->flexDisconnectAt >= BTUSB_FLEX_DISCONNECT_HOLD_MS) {
        btusb_flex_disconnect_outcome(u->flex, BTUSB_FLEX_DISCONNECT_DEADLINE_FORWARD,
                                      t - u->flexDisconnectAt, 0);
        u->flexDisconnectPhase = FLEX_DISCONNECT_READY;
    }
}
// A firmware replacement invalidates HCI ownership. While USB is still
// enumerated its configuration, EP0 data stage and already queued event prefix
// belong to the host and can survive an explicit host Reset on the same pipe.
static void clear(struct btusb *u, int keepUSB) {
    if (!keepUSB) {
        trace_event_queue(u, "drop-clear");
        u->event.count = 0;
        u->controlLength = u->replyLength = u->replyOffset = u->controlExpected = 0;
        u->controlKind = u->controlStall = u->controlActive = 0;
        u->config = u->alt = 0;
        memset(u->halted, 0, sizeof(u->halted));
    }
    if (u->flexDisconnectPhase)
        flex_disconnect_clear(u, BTUSB_FLEX_DISCONNECT_CANCELLED, now(u) - u->flexDisconnectAt);
    u->controllerNoCredit = 0;
    u->command.count = u->aclOut.count = u->aclIn.count = 0;
    u->flight = 0;
    u->localVersion[0] = 0;
    u->retainedSuspend = u->parked = u->wakeRequested = u->parkedControl = 0;
    u->wakeDeadline = u->refusalDeadline = u->firstLiveFrame = 0;
    u->observerCommand = 0;
    u->resetPhase = 0;
    u->randomPending = u->randomPhase = u->randomTxDone = u->randomReplyDone = 0;
    u->hostRandomSinceReset = 0;
    u->readClockCount = u->hostCommands = 0;
    if (u->flexControlPhase == 1 || u->flexControlPhase == 2) {
        u->flexControlPhase = 3;
        u->flexControlStatus = BSBT_EXIT_TRANSPORT;
        snprintf(u->flexControlText, sizeof(u->flexControlText), "latency %u selected; update cancelled by transport reset", u->flexControlValue);
    }
    for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS && keepUSB; ++i) {
        struct endpoint *ep = &u->endpoints[i];
        if (ep->used && ((ep->ep == BTUSB_ACL_OUT_EP && (ep->aclLoaded || u->aclLength)) ||
                         (ep->ep == BTUSB_ACL_IN_EP && ep->cursor)))
            ep->deferredError = IOUSBHostCIMessageStatusTransactionError;
        ep->aclLoaded = 0;
    }
    u->aclLength = u->attempts = 0;
    u->controlDeadline = 0;
    sco_clear(u);
}
static void link_port(struct btusb *u, int connected) {
    if (!u->ready)
        return;
    u->connected = connected;
    u->ci.port_set_connected(u->ci.ctx, 1, connected);
    u->ci.port_update_link(u->ci.ctx, 1, connected ? IOUSBHostCILinkStateU0 : IOUSBHostCILinkStateRxDetect,
                           connected ? IOUSBHostCIDeviceSpeedFull : IOUSBHostCIDeviceSpeedNone, 0);
}
void btusb_usage(FILE *out) {
    fputs("usage: bigsurf-btusb [--dummy] [--vid HEX] [--pid HEX] [--max-seconds N]\n"
          "                     [--service] [--verbose] [--compat-scan-filter]\n"
          "                     [--compat-static-random] [--flex-raw-auto-connect] [--help]\n"
          "  --service runs as a launchd daemon: no time limit, implied\n"
          "  --compat-static-random, and bounded retries for transport recovery.\n"
          "  --service and --max-seconds are mutually exclusive.\n",
          out);
}
static int number(const char *s, unsigned base, unsigned max, unsigned *v) {
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, (int)base);
    if (errno || !s[0] || *end || s[0] == '-' || n > max)
        return 0;
    *v = (unsigned)n;
    return 1;
}
int btusb_parse_options(int argc, char **argv, struct btusb_options *o, FILE *err) {
    memset(o, 0, sizeof(*o));
    int vid = 0, pid = 0, maxSecondsGiven = 0;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        unsigned n;
        if (!strcmp(a, "--help")) {
            btusb_usage(stdout);
            o->help = 1;
            return 0;
        } else if (!strcmp(a, "--dummy"))
            o->dummy = 1;
        else if (!strcmp(a, "--service"))
            o->service = 1;
        else if (!strcmp(a, "--compat-static-random"))
            o->compatStaticRandom = 1;
        else if (!strcmp(a, "--compat-scan-filter"))
            o->compatScanFilter = 1;
        else if (!strcmp(a, "--flex-raw-auto-connect"))
            o->flexRawAutoConnect = 1;
        else if ((!strcmp(a, "--verbose") || !strcmp(a, "-v")))
            o->verbose = 1;
        else if (!strcmp(a, "--vid") || !strcmp(a, "--pid") || !strcmp(a, "--max-seconds")) {
            if (++i >= argc)
                goto bad;
            if (!strcmp(a, "--max-seconds")) {
                if (!number(argv[i], 10, BTUSB_LIMIT_SECONDS, &n) || !n)
                    goto bad;
                o->maxSeconds = n;
                maxSecondsGiven = 1;
            } else {
                if (!number(argv[i], 16, 65535, &n) || !n)
                    goto bad;
                if (!strcmp(a, "--vid")) {
                    o->vid = (uint16_t)n;
                    vid = 1;
                } else {
                    o->pid = (uint16_t)n;
                    pid = 1;
                }
            }
        } else
            goto bad;
    }
    if (o->service && maxSecondsGiven)
        goto bad;
    o->idGiven = vid || pid;
    if (!vid)
        o->vid = o->dummy ? BTUSB_DUMMY_VID : BTUSB_DEFAULT_VID;
    if (!pid)
        o->pid = o->dummy ? BTUSB_DUMMY_PID : BTUSB_DEFAULT_PID;
    if (!o->dummy)
        o->stateRoot = BTUSB_STATE_ROOT;
    if (o->service) {
        o->compatStaticRandom = 1;
        o->maxSeconds = 0;
    } else if (!o->maxSeconds)
        o->maxSeconds = o->dummy ? BTUSB_DUMMY_MAX_SECONDS : BTUSB_BRIDGE_MAX_SECONDS;
    if (o->dummy && o->maxSeconds > BTUSB_DUMMY_MAX_SECONDS)
        goto bad;
    return 0;
bad:
    btusb_usage(err);
    return BSBT_EXIT_USAGE;
}
static void random_address_text(const uint8_t *a, char out[18]) {
    (void)snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
                   a[5], a[4], a[3], a[2], a[1], a[0]);
}
/* Core Vol 6 Part B 1.3.2.1: top two bits 11 and the remaining 46 bits are
 * neither all zero nor all one. */
static int static_random_valid(const uint8_t a[6]) {
    if ((a[5] & 0xc0) != 0xc0)
        return 0;
    unsigned nonzero = a[5] & 0x3f, notone = (a[5] & 0x3f) != 0x3f;
    for (unsigned i = 0; i < 5; ++i) {
        nonzero |= a[i];
        notone |= a[i] != 0xff;
    }
    return nonzero && notone;
}
static void static_random_generate(uint8_t a[6]) {
    do {
        arc4random_buf(a, 6);
        a[5] = (uint8_t)((a[5] & 0x3f) | 0xc0);
    } while (!static_random_valid(a));
}
static int enqueue(struct btusb *u, struct ring *r, const uint8_t *b, unsigned n);
static void flex_log(void *ctx, const char *line) { trace(ctx, "%s", line); }
static int flex_host_event(void *ctx, const uint8_t *b, unsigned n) {
    struct btusb *u = ctx;
    return enqueue(u, &u->event, b, n);
}
static int flex_host_acl(void *ctx, const uint8_t *b, unsigned n) {
    struct btusb *u = ctx;
    return enqueue(u, &u->aclIn, b, n);
}
static uint64_t flex_now(void *ctx) { return now(ctx); }
static int flex_peer_acl(void *ctx, const uint8_t *b, unsigned n) {
    struct btusb *u = ctx;
    return enqueue(u, &u->aclOut, b, n);
}
static void flex_notify(void *ctx, unsigned what) {
    struct btusb *u = ctx;
    if (u->flexNotify)
        u->flexNotify(u->flexNotifyCtx, what);
}
static int flex_auto_connect_start(void *ctx, const uint8_t address[6], unsigned type, unsigned generation,
                                   unsigned timeoutMs) {
    struct btusb *u = ctx;
    return u->o.flexAutoConnectStart
        ? u->o.flexAutoConnectStart(u->o.flexAutoConnectCtx, address, type, generation, timeoutMs) : -1;
}
static void flex_auto_connect_cancel(void *ctx, unsigned generation) {
    struct btusb *u = ctx;
    if (u->o.flexAutoConnectCancel)
        u->o.flexAutoConnectCancel(u->o.flexAutoConnectCtx, generation);
}
struct btusb_flex *btusb_flex_of(struct btusb *u) { return u->flex; }
void btusb_log(struct btusb *u, const char *line) { trace(u, "%s", line); }
void btusb_set_flex_notify(struct btusb *u, void (*notify)(void *ctx, unsigned what), void *ctx) {
    u->flexNotify = notify;
    u->flexNotifyCtx = ctx;
}
struct btusb *btusb_create(const struct btusb_options *o, const struct btusb_ci *ci, const struct bsbt_io *io,
                           FILE *log) {
    if (!o || !ci)
        return NULL;
    struct btusb *u = calloc(1, sizeof(*u));
    if (!u)
        return NULL;
    u->o = *o;
    u->ci = *ci;
    if (io)
        u->io = *io;
    u->log = log;
    struct ring *rs[] = {&u->command, &u->aclOut, &u->event, &u->aclIn, &u->scoOut};
    unsigned sizes[] = {BTUSB_COMMAND_QUEUE, BTUSB_ACL_OUT_QUEUE, BTUSB_EVENT_QUEUE, BTUSB_ACL_IN_QUEUE,
                        BTUSB_SCO_OUT_QUEUE};
    u->scoHandle = BTUSB_SCO_NO_HANDLE;
    for (unsigned i = 0; i < 5; i++) {
        rs[i]->capacity = sizes[i];
        rs[i]->p = calloc(sizes[i], sizeof(struct packet));
        if (!rs[i]->p) {
            btusb_destroy(u);
            return NULL;
        }
    }
    if (u->o.service)
        trace(u, "service mode: no time limit; --compat-static-random enabled");
    trace(u, "Flex automatic-connect route: %s", u->o.flexRawAutoConnect ? "raw-HCI fallback" : "CoreBluetooth helper");
    btusb_pen_init(&u->pen, u, flex_log);
    u->stateDir = -1;
    if (u->o.stateRoot && !u->o.dummy) {
        u->stateDir = btusb_store_open(u->o.stateRoot);
        if (u->stateDir < 0)
            trace(u, "bridge state directory %s/%s unavailable; nothing persists", u->o.stateRoot, BTUSB_STATE_SUBDIR);
    }
    if (u->o.compatStaticRandom) {
        const char *how = NULL;
        if (u->stateDir < 0 || btusb_store_random_address(u->stateDir, u->randomAddress, &how)) {
            static_random_generate(u->randomAddress);
            how = "ephemeral";
        }
        char text[18];
        random_address_text(u->randomAddress, text);
        trace(u, "HCI compat static random address %s (%s)", text, how);
    }
    if (!u->o.dummy) {
        struct btusb_flex_env env = {
            .ctx = u, .log = flex_log, .host_event = flex_host_event, .host_acl = flex_host_acl,
            .now_ms = flex_now, .notify = flex_notify, .peer_acl = flex_peer_acl,
            .auto_connect_start = u->o.flexAutoConnectStart ? flex_auto_connect_start : NULL,
            .auto_connect_cancel = u->o.flexAutoConnectCancel ? flex_auto_connect_cancel : NULL,
            .rawAutoConnect = u->o.flexRawAutoConnect,
        };
        u->flex = btusb_flex_create(&env, u->stateDir);
        if (!u->flex) {
            btusb_destroy(u);
            return NULL;
        }
        if (u->o.compatStaticRandom)
            btusb_flex_set_injected_random(u->flex, u->randomAddress);
    }
    return u;
}
void btusb_transport_close(struct btusb *u) {
    if (u->opened && u->io.close)
        u->io.close(u->io.ctx);
    u->opened = u->bound = 0;
    clear(u, 0);
}
void btusb_destroy(struct btusb *u) {
    if (!u)
        return;
    btusb_transport_close(u);
    btusb_flex_destroy(u->flex);
    if (u->stateDir >= 0)
        close(u->stateDir);
    free(u->command.p);
    free(u->aclOut.p);
    free(u->event.p);
    free(u->aclIn.p);
    free(u->scoOut.p);
    free(u);
}
static int status(struct btusb *u, struct bsbt_status_view *s) {
    uint8_t b[BSBT_STATUS_SIZE];
    size_t n = sizeof(b);
    return u->io.call(u->io.ctx, BSBT_SELECTOR_STATUS, NULL, 0, b, &n) == 0 && n == sizeof(b) &&
           bsbt_decode_status(b, n, s) == 0;
}
/* The kernel driver's firmware step in progress (its LastStage property, set
 * by Controller.cpp startHardware/firmware), or "?" when unreadable. */
static void kernel_stage(struct btusb *u, char *out, size_t size) {
    snprintf(out, size, "?");
    if (!u->io.read_properties)
        return;
    static const char *const keys[] = {"LastStage"};
    struct bsbt_prop p;
    size_t count = 0;
    if (!u->io.read_properties(u->io.ctx, keys, 1, &p, 1, &count) && count == 1 && p.kind == BSBT_PROP_STRING)
        snprintf(out, size, "%s", p.string);
}
static unsigned long long since_start(struct btusb *u) { return (unsigned long long)(now(u) - u->began); }
/* One line per failed attach: the step, the controller status and the time
 * since the bridge started. */
static void start_failed(struct btusb *u, const char *step, const struct bsbt_status_view *s) {
    char stage[BSBT_PROP_STRING_MAX];
    kernel_stage(u, stage, sizeof(stage));
    if (s)
        trace(u, "attach step %s failed: state=%s generation=%llu lastError=0x%08x stage=%s elapsed=%llu ms", step,
              bsbt_state_name(s->state), (unsigned long long)s->generation, s->lastError, stage, since_start(u));
    else
        trace(u, "attach step %s failed: status unavailable stage=%s elapsed=%llu ms", step, stage, since_start(u));
}
static int start_once(struct btusb *u) {
    if (u->o.dummy)
        return 0;
    struct bsbt_status_view s;
    const struct bsbt_status_view *known = NULL;
    const char *step = "open";
    if (!u->io.open || u->io.open(u->io.ctx, BSBT_ABI_VERSION))
        goto fail;
    u->opened = 1;
    step = "map-queue";
    if (u->io.map_queue(u->io.ctx))
        goto fail;
    step = "status";
    if (!status(u, &s))
        goto fail;
    known = &s; /* every later step refreshes s or clears known */
    step = "native-adapter-bound";
    if (s.nativeAdapterBound)
        goto fail;
    if (s.state != BSBT_STATE_ONLINE) {
        uint32_t on = 1;
        step = "power-request";
        if (u->io.call(u->io.ctx, BSBT_SELECTOR_POWER, &on, sizeof(on), NULL, NULL))
            goto fail;
        /* The kernel driver loads firmware in its own worker and publishes
         * Online or Failed when that ends; its only overall bound is the
         * firmware deadline. Linux likewise blocks hci_dev_open in
         * hdev->setup until btintel_pcie_setup returns. A service waits for
         * that end instead of abandoning the load after one backoff slice. */
        unsigned budget = u->o.service ? BTUSB_SERVICE_START_WAIT_MS : BSBT_MAX_TIMEOUT_MS;
        uint64_t deadline = now(u) + budget;
        unsigned polls = 0;
        char stage[BSBT_PROP_STRING_MAX], seen[BSBT_PROP_STRING_MAX] = "";
        uint32_t seenState = UINT32_MAX;
        /* Power is asynchronous: an old Failed snapshot may remain visible
         * until the worker starts the newly requested attempt. */
        int restartObserved = s.state != BSBT_STATE_FAILED;
        step = "wait-online";
        while (s.state != BSBT_STATE_ONLINE) {
            if (u->o.service) {
                kernel_stage(u, stage, sizeof(stage));
                if (s.state != seenState || strcmp(stage, seen)) {
                    trace(u, "controller start state=%s stage=%s generation=%llu elapsed=%llu ms",
                          bsbt_state_name(s.state), stage, (unsigned long long)s.generation, since_start(u));
                    seenState = s.state;
                    memcpy(seen, stage, sizeof(seen));
                }
            }
            if (u->io.interrupted && u->io.interrupted(u->io.ctx))
                goto interrupted;
            if (++polls > budget / BSBT_WAIT_SLICE_MS || now(u) >= deadline)
                goto fail;
            u->io.wait(u->io.ctx, BSBT_WAIT_SLICE_MS);
            if (!status(u, &s)) {
                step = "status";
                known = NULL;
                goto fail;
            }
            step = "native-adapter-bound";
            if (s.nativeAdapterBound)
                goto fail;
            step = "wait-online";
            if (s.state != BSBT_STATE_FAILED)
                restartObserved = 1;
            else if (restartObserved) {
                trace(u, "startup firmware Failed lastError=0x%08x", s.lastError);
                step = "firmware-start";
                goto fail;
            }
        }
        if (u->o.service)
            trace(u, "controller start state=Online generation=%llu elapsed=%llu ms", (unsigned long long)s.generation,
                  since_start(u));
    }
    step = "bind";
    for (unsigned a = 0; a < BSBT_BIND_ATTEMPTS; a++) {
        if (u->io.interrupted && u->io.interrupted(u->io.ctx))
            goto interrupted;
        if (!status(u, &s)) {
            step = "status";
            known = NULL;
            goto fail;
        }
        if (s.state != BSBT_STATE_ONLINE || s.nativeAdapterBound)
            goto fail;
        int r = u->io.call(u->io.ctx, BSBT_SELECTOR_BIND, NULL, 0, NULL, NULL);
        if (!r) {
            u->bound = 1;
            break;
        }
        if (r != kIOReturnBusy) {
            trace(u, "bind returned 0x%08x", (unsigned)r);
            goto fail;
        }
        u->io.wait(u->io.ctx, 100);
    }
    if (!u->bound)
        goto fail;
    step = "post-bind-status";
    if (!status(u, &s)) {
        known = NULL;
        goto fail;
    }
    if (s.state != BSBT_STATE_ONLINE || s.nativeAdapterBound)
        goto fail;
    u->generation = s.generation;
    trace(u, "bound generation=%llu", (unsigned long long)u->generation);
    /* Bind publishes an Online record. Consume startup notifications before
     * USB enumeration can submit Reset, whose sequence must stay strict. */
    btusb_transport_ready(u);
    if (u->stopping || (u->reconnecting && !u->serviceRecovery)) {
        int code = u->stopping ? u->exitCode : BSBT_EXIT_TRANSPORT;
        btusb_transport_close(u);
        return code;
    }
    return 0;
interrupted:
    btusb_transport_close(u);
    btusb_request_stop(u, BSBT_EXIT_OK, "signal during startup");
    return BSBT_EXIT_OK;
fail:
    start_failed(u, step, known);
    btusb_transport_close(u);
    return BSBT_EXIT_TRANSPORT;
}
int btusb_start(struct btusb *u) {
    if (!u->io.euid || u->io.euid(u->io.ctx))
        return BSBT_EXIT_NOT_ROOT;
    u->began = now(u);
    if (u->io.interrupted && u->io.interrupted(u->io.ctx))
        goto interrupted;
    if (!u->o.service)
        return start_once(u);
    unsigned delay = BTUSB_SERVICE_RETRY_MS, attempt = 1;
    for (;;) {
        trace(u, "service attach attempt %u", attempt);
        int r = start_once(u);
        if (!r) {
            trace(u, "service attach succeeded on attempt %u elapsed=%llu ms", attempt, since_start(u));
            return 0;
        }
        if (r == BSBT_EXIT_NOT_ROOT)
            return r;
        if (u->stopping)
            return u->exitCode;
        if (u->io.interrupted && u->io.interrupted(u->io.ctx))
            goto interrupted;
        trace(u, "service attach attempt %u failed (exit %d); retrying in %u ms", attempt, r, delay);
        uint64_t until = now(u) + delay;
        while (now(u) < until) {
            if (u->io.interrupted && u->io.interrupted(u->io.ctx))
                goto interrupted;
            uint64_t left = until - now(u);
            unsigned slice = left < BSBT_WAIT_SLICE_MS ? (unsigned)left : BSBT_WAIT_SLICE_MS;
            if (u->io.wait)
                u->io.wait(u->io.ctx, slice);
        }
        delay = delay >= BTUSB_SERVICE_RETRY_MAX_MS / 2 ? BTUSB_SERVICE_RETRY_MAX_MS : delay * 2;
        ++attempt;
    }
interrupted:
    btusb_transport_close(u);
    btusb_request_stop(u, BSBT_EXIT_OK, "signal during startup");
    return BSBT_EXIT_OK;
}
unsigned btusb_controller_create_failed(struct btusb *u, unsigned attempt, const char *error) {
    btusb_transport_ready(u);
    if (u->stopping || attempt >= BTUSB_HOSTCI_ATTEMPTS) {
        trace(u, "controller creation attempt %u failed: %s elapsed=%llu ms; giving up", attempt,
              error ? error : "unknown error", since_start(u));
        return 0;
    }
    trace(u, "controller creation attempt %u failed: %s elapsed=%llu ms; retrying in %u ms", attempt,
          error ? error : "unknown error", since_start(u), BTUSB_HOSTCI_RETRY_MS);
    return BTUSB_HOSTCI_RETRY_MS;
}
void btusb_controller_ready(struct btusb *u, const char *uuid) {
    u->ready = 1;
    u->readyAt = now(u);
    u->hostSeen = u->quietKnown = u->hostRestarted = 0;
    trace(u, "controller ready uuid=%s elapsed=%llu ms", uuid ? uuid : "?", since_start(u));
}
void btusb_request_stop(struct btusb *u, int code, const char *reason) {
    if (u->stopping)
        return;
    trace(u, "stop: %s", reason);
    u->stopping = 1;
    u->exitCode = code;
    u->stopAt = now(u);
    link_port(u, 0);
    clear(u, 0);
}
void btusb_controller_exception(struct btusb *u, uint32_t e) {
    trace(u, "controller exception=%u", e);
    btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "controller exception");
}
int btusb_finished(struct btusb *u, int *code) {
    if (!u->stopping || (u->device && now(u) - u->stopAt < BTUSB_TEARDOWN_GRACE_MS))
        return 0;
    if (code)
        *code = u->exitCode;
    return 1;
}
/* Transport teardown invalidates queued USB work. Online in the replacement
 * generation starts the reconnect delay after the host destroys the old device. */
static void wait_for_online(struct btusb *u) {
    if (u->reconnecting && u->reprobeOnOnline)
        return;
    if (u->connected && !u->reprobeOnOnline)
        link_port(u, 0);
    u->reconnecting = 1;
    u->reconnectAt = u->submitStatusAt = 0;
    // A host Reset supersedes the old configuration, but any later accepted
    // work still has its own completion. Replay only the solitary Reset.
    u->interruptedResetDeadline = u->reprobeOnOnline && u->resetPhase && u->hostCommands <= 1 &&
                                  !u->command.count && !u->aclOut.count && !u->scoOut.count
                                ? u->resetAt + BSBT_DEFAULT_RESET_TIMEOUT_MS : 0;
    clear(u, u->reprobeOnOnline);
    if (u->reprobeOnOnline) {
        u->replacementDeadline = now(u) + BTUSB_SERVICE_START_WAIT_MS;
        u->replacedGeneration = u->generation;
        if (u->hostSeen) {
            const uint8_t pause[] = {0x0e, 3, 0, 0, 0};
            enqueue(u, &u->event, pause, sizeof(pause));
        }
    }
}
static void generation(struct btusb *u, uint64_t g) {
    if (g == u->generation)
        return;
    trace(u, "generation %llu -> %llu", (unsigned long long)u->generation, (unsigned long long)g);
    u->generation = g;
    wait_for_online(u);
    if (u->flex)
        btusb_flex_controller_reset(u->flex);
    btusb_pen_reset(&u->pen);
}
/* On the controller queue, consume the successful power notifications from
 * suspendHardware/resumeHardware. D0 replaces the DMA rings after draining TX,
 * but the firmware, HCI links and pending USB reads survive as in btusb_resume.
 * A cold reload publishes an aborted Recovering record before starting again. */
static int retained_power_record(struct btusb *u, const struct bsbt_record_view *r) {
    if (r->kind != BSBT_RECORD_STATE_CHANGED || r->status || u->reconnecting)
        return 0;
    if (r->generation == u->generation && r->type == BSBT_STATE_SUSPENDING) {
        u->retainedSuspend = 1;
        // btusb_send_frame defers command and ACL URBs. An isochronous
        // packet belongs to its frame, even if its last bytes arrive in D0.
        u->scoOutExpired = 1;
        u->scoOutDropped += u->scoOut.count;
        u->scoOut.count = 0;
        // btusb_stop_traffic cancels the microphone URBs. A partially read
        // three-frame group and buffered PCM belong to the old interval.
        if (u->scoFifoCount || u->scoGroupOffset < u->scoGroupLength)
            ++u->scoInDropped;
        u->scoFifoHead = u->scoFifoCount = u->scoGroupOffset = u->scoGroupLength = 0;
        u->submitStatusAt = u->refusalDeadline = 0;
        trace(u, "retaining USB on suspend generation=%llu", (unsigned long long)r->generation);
        return 1;
    }
    if (!u->retainedSuspend)
        return 0;
    if (r->generation == u->generation && r->type == BSBT_STATE_SUSPENDED) {
        // Core Vol 4 Part E 4.4 lets opcode zero withdraw host command
        // credits. The kernel publishes Suspended after the final real reply.
        if (!u->parked) {
            const uint8_t pause[] = {0x0e, 3, 0, 0, 0};
            enqueue(u, &u->event, pause, sizeof(pause));
            u->parked = 1;
        }
        return 1;
    }
    if (r->generation == u->generation && r->type == BSBT_STATE_RECOVERING)
        return 1;
    if (r->type != BSBT_STATE_ONLINE || u->generation == UINT64_MAX ||
        r->generation != u->generation + 1)
        return 0;
    u->generation = r->generation;
    if (u->parked && !u->controllerNoCredit && !u->command.count) {
        const uint8_t resume[] = {0x0e, 3, 1, 0, 0};
        enqueue(u, &u->event, resume, sizeof(resume));
    }
    u->retainedSuspend = u->parked = u->wakeRequested = 0;
    u->wakeDeadline = 0;
    if (u->ci.frame_now) {
        uint64_t timestamp;
        u->ci.frame_now(u->ci.ctx, &u->firstLiveFrame, &timestamp);
    }
    u->attempts = 0;
    u->retryAt = 0;
    uint64_t resumedAt = now(u);
    u->readyAt = resumedAt;
    u->quietKnown = 0;
    if (u->randomPhase == 1)
        u->randomAt = resumedAt;
    if ((u->flexDisconnectPhase == FLEX_DISCONNECT_READY || u->flexDisconnectPhase == FLEX_DISCONNECT_HELD) &&
        resumedAt - u->flexDisconnectAt >= BTUSB_FLEX_DISCONNECT_HOLD_MS)
        u->flexDisconnectAt = resumedAt - BTUSB_FLEX_DISCONNECT_HOLD_MS;
    if (u->flexDisconnectPhase == FLEX_DISCONNECT_CREDITS)
        u->flexDisconnectResponseAt = resumedAt;
    trace(u, "retained USB online generation=%llu", (unsigned long long)r->generation);
    return 1;
}
static unsigned le16(const uint8_t *b);
static void flex_control_finish(struct btusb *u, int status, const char *text) {
    u->flexControlPhase = 3;
    u->flexControlStatus = status;
    snprintf(u->flexControlText, sizeof(u->flexControlText), "latency %u selected; %s", u->flexControlValue, text);
    trace(u, "flex runtime %s", u->flexControlText);
}
static void flex_control_completed(struct btusb *u) {
    if (u->flexControlPhase == 2 && u->flexControlTx && u->flexControlReply)
        flex_control_finish(u, u->flexControlStatus, u->flexControlStatus == 0
            ? "controller accepted Connection Update; actual parameters follow in LE Update Complete"
            : u->flexControlStatus == BSBT_EXIT_HCI ? "controller rejected Connection Update (status in daemon log)"
            : "Flex disconnected after submission");
}
int btusb_flex_control_result(struct btusb *u, char *reply, size_t capacity, int *status) {
    if (u->flexControlPhase == 1 || u->flexControlPhase == 2) return 1;
    *status = u->flexControlStatus;
    snprintf(reply, capacity, "%s", u->flexControlText);
    u->flexControlPhase = 0;
    return 0;
}
int btusb_flex_control(struct btusb *u, unsigned operation, unsigned value, char *reply, size_t capacity, int *status) {
    *status = BSBT_EXIT_USAGE;
    if (!u->flex || u->stopping) {
        *status = BSBT_EXIT_TRANSPORT;
        snprintf(reply, capacity, "Flex bridge unavailable; no policy changed");
        return 0;
    }
    if (u->flexControlPhase) {
        *status = BSBT_EXIT_TRANSPORT;
        snprintf(reply, capacity, "Flex control busy; no policy changed");
        return 0;
    }
    if (operation == BSBT_FLEX_CONTROL_STATUS && value == 0) {
        *status = 0;
        btusb_flex_link_readout(u->flex, reply, capacity);
        return 0;
    }
    if (operation == BSBT_FLEX_CONTROL_HONOR_PEER && !btusb_flex_honor_peer(u->flex, value)) {
        *status = 0;
        snprintf(reply, capacity, "honor-peer-params %s selected for daemon lifetime", value ? "on" : "off");
        trace(u, "flex runtime %s", reply);
        return 0;
    }
    if (operation != BSBT_FLEX_CONTROL_LATENCY || btusb_flex_select_latency(u->flex, value)) {
        snprintf(reply, capacity, "invalid Flex control operation/value; no policy changed");
        return 0;
    }
    u->flexControlValue = value;
    uint8_t command[17];
    if (!u->bound || u->reconnecting || u->retainedSuspend || u->resetPhase || !u->connected ||
        u->flexDisconnectPhase || !btusb_flex_latency_command(u->flex, command)) {
        *status = 0;
        snprintf(reply, capacity, "latency %u selected for next Flex connection; disconnected, no HCI command sent", value);
        trace(u, "flex runtime %s", reply);
        return 0;
    }
    u->flexControlPhase = 1;
    u->flexControlStatus = 0;
    u->flexControlTx = u->flexControlReply = 0;
    u->flexControlAt = now(u);
    trace(u, "flex runtime latency %u selected; current-link update queued", value);
    return 1;
}
static int host_random_queued(struct btusb *u) {
    for (unsigned i = 0; i < u->command.count; ++i) {
        const struct packet *p = &u->command.p[(u->command.head + i) % u->command.capacity];
        if (p->length >= 3 && p->bytes[0] == 0x05 && p->bytes[1] == 0x20)
            return 1;
    }
    return 0;
}
static void submit(struct btusb *u) {
    uint64_t submitAt = now(u);
    if (u->retainedSuspend && (u->command.count || u->parkedControl) && !u->stopping) {
        // A command can cross the zero-credit event. Like btusb_waker,
        // request runtime resume once and keep the command for the real radio.
        if (!u->wakeDeadline)
            u->wakeDeadline = submitAt + BSBT_DEFAULT_TIMEOUT_MS;
        if (u->parked && !u->wakeRequested) {
            u->wakeRequested = 1;
            if (u->ci.request_runtime_wake)
                u->ci.request_runtime_wake(u->ci.ctx, u->generation);
        }
    }
    if (!u->bound || u->stopping || u->reconnecting || u->retainedSuspend || u->submitStatusAt ||
        u->flight || u->resetPhase || submitAt < u->retryAt)
        return;
    flex_disconnect_prepare(u, submitAt);
    if (u->flexDisconnectPhase == FLEX_DISCONNECT_RESPONSE ||
        u->flexDisconnectPhase == FLEX_DISCONNECT_CREDITS)
        return;
    if (u->flexDisconnectPhase == FLEX_DISCONNECT_HELD && !u->command.count)
        return;
    int flexDisconnect = u->flexDisconnectPhase == FLEX_DISCONNECT_READY;
    if (flexDisconnect && (u->hostCommands || u->controllerNoCredit ||
                           u->randomPhase || u->flexControlPhase))
        return;
    if (!flexDisconnect && !u->flexDisconnectPhase && u->randomPhase == 3) {
        u->randomPhase = 0;
        u->randomPending = 0;
    }
    if (!flexDisconnect && !u->flexDisconnectPhase && u->o.compatStaticRandom &&
        u->randomPending && !u->randomPhase) {
        if (host_random_queued(u)) {
            u->randomPending = 0;
            trace(u, "HCI compat host 0x2005 wins; injection suppressed until next reset");
        } else {
            u->randomPhase = 1;
            u->randomTxDone = u->randomReplyDone = 0;
            u->randomToken = 0;
            u->randomAt = submitAt;
            trace(u, "HCI compat inject 0x2005");
        }
    }
    if (!flexDisconnect && (u->randomPhase == 2 || u->flexControlPhase == 2))
        return;
    /* SCO goes before ACL: it is timed and carries no controller credits. */
    struct ring *r = u->command.count ? &u->command : u->scoOut.count ? &u->scoOut : &u->aclOut;
    if (u->flexDisconnectPhase == FLEX_DISCONNECT_HELD && r != &u->command)
        return;
    uint8_t flexCommand[17];
    int flexInject = !flexDisconnect && !u->flexDisconnectPhase && u->flexControlPhase == 1 &&
                     !u->command.count && !u->hostCommands &&
                     !u->randomPhase && !u->randomPending;
    if (flexInject && !btusb_flex_latency_command(u->flex, flexCommand)) {
        flex_control_finish(u, BSBT_EXIT_TRANSPORT, "update cancelled by disconnect; no HCI command sent");
        flexInject = 0;
    }
    int inject = u->randomPhase == 1 || flexInject;
    if (!flexDisconnect && !inject && !r->count)
        return;
    struct packet *p = flexDisconnect || inject ? NULL : &r->p[r->head];
    uint8_t randomCommand[9] = {0x05, 0x20, 6};
    if (u->randomPhase == 1)
        memcpy(randomCommand + 3, u->randomAddress, 6);
    const uint8_t *payload = flexDisconnect ? u->flexDisconnect : flexInject ? flexCommand : inject ? randomCommand : p->bytes;
    unsigned length = flexDisconnect ? sizeof(u->flexDisconnect) : flexInject ? sizeof(flexCommand) : inject ? sizeof(randomCommand) : p->length;
    unsigned packetType = flexDisconnect || inject || r == &u->command ? BSBT_PACKET_COMMAND
                          : r == &u->scoOut           ? BSBT_PACKET_SCO
                                                      : BSBT_PACKET_ACL;
    if (packetType == BSBT_PACKET_COMMAND && u->controllerNoCredit)
        return;
    uint8_t bytes[4096];
    size_t n;
    uint64_t t = ++u->token;
    if (!t || bsbt_encode_submit(bytes, sizeof(bytes), &n, packetType, u->generation, t, payload, length)) {
        btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "invalid outbound packet");
        return;
    }
    trace_packet(u, "submit", packetType, payload, length);
    int rc = u->io.call(u->io.ctx, BSBT_SELECTOR_SUBMIT, bytes, n, NULL, NULL);
    if (u->o.verbose)
        trace(u, "submit token=%llu generation=%llu result=0x%08x commandDepth=%u aclDepth=%u",
              (unsigned long long)t, (unsigned long long)u->generation, (unsigned)rc, u->command.count, u->aclOut.count);
    if (!rc) {
        u->refusalDeadline = 0;
        u->observerCommand = packetType == BSBT_PACKET_COMMAND ? le16(payload) : 0;
        if (u->flex && u->observerCommand)
            btusb_flex_command_submitted(u->flex,payload,length);
        u->flight = t;
        u->flightAt = now(u);
        if (!flexDisconnect && !inject && r == &u->command && p->length == 3 && p->bytes[0] == 0x03 && p->bytes[1] == 0x0c &&
            p->bytes[2] == 0) {
            u->resetPhase = 1;
            u->resetToken = t;
            u->resetGeneration = u->generation;
            u->resetAt = u->interruptedResetDeadline
                       ? u->interruptedResetDeadline - BSBT_DEFAULT_RESET_TIMEOUT_MS : u->flightAt;
            u->interruptedResetDeadline = 0;
            u->hostRandomSinceReset = 0;
            trace(u, "own Reset submitted token=%llu generation=%llu", (unsigned long long)t,
                  (unsigned long long)u->generation);
        }
        u->attempts = 0;
        if (!flexDisconnect && !inject && r == &u->scoOut)
            ++u->scoTx;
        else if (!flexDisconnect && !inject && r == &u->aclOut)
            ++u->aclTx;
        if (!flexDisconnect && !inject && r == &u->command && p->length >= 3 && p->bytes[1] == 0x20 &&
            (p->bytes[0] == 0x19 || p->bytes[0] == 0x1a)) {
            btusb_smp_wipe(p->bytes, p->length);
            btusb_smp_wipe(bytes, n);
        }
        if (flexDisconnect) {
            u->flexDisconnectPhase = FLEX_DISCONNECT_RESPONSE;
            u->flexDisconnectResponseAt = u->flightAt;
            btusb_flex_disconnect_forwarded(u->flex, u->flexDisconnectGeneration);
        } else if (flexInject) {
            u->flexControlPhase = 2;
            u->flexControlToken = t;
            trace(u, "flex runtime update submitted handle=0x%03x latency=%u", le16(flexCommand + 3), u->flexControlValue);
        } else if (inject) {
            u->randomPhase = 2;
            u->randomToken = t;
        } else {
            if (r == &u->command) ++u->hostCommands;
            pop(r);
        }
    } else if (rc == kIOReturnNotReady || rc == kIOReturnAborted) {
        // The gate can close before the client receives Suspending or TOP
        // Prepare. Only a state record can distinguish retained firmware from
        // teardown. Keep the unaccepted packet until that record or a retry.
        if (!u->refusalDeadline)
            u->refusalDeadline = submitAt + BSBT_DEFAULT_TIMEOUT_MS;
        u->submitStatusAt = submitAt + BTUSB_RECONNECT_DELAY_MS;
    } else if ((rc == kIOReturnBusy || rc == kIOReturnNoResources) && ++u->attempts < BSBT_SUBMIT_ATTEMPTS)
        u->retryAt = now(u) + BSBT_RETRY_DELAY_MS;
    else
        btusb_request_stop(u, BSBT_EXIT_TRANSPORT, "submit failed or retry budget exhausted");
}
/* Event keeps BTUSB_EVENT_RESERVE slots for bridge-made events (command
 * refusals, reset-boundary replays) while inbound records are held. */
static int in_room(const struct btusb *u) {
    return u->aclIn.count < u->aclIn.capacity && u->event.count + BTUSB_EVENT_RESERVE < u->event.capacity;
}
static int enqueue(struct btusb *u, struct ring *r, const uint8_t *b, unsigned n) {
    if (!push(r, b, n)) {
        trace_packet(u, "drop-overflow", r == &u->event ? BSBT_PACKET_EVENT :
                     r == &u->aclIn || r == &u->aclOut ? BSBT_PACKET_ACL : BSBT_PACKET_COMMAND, b, n);
        btusb_request_stop(u, BSBT_EXIT_TRANSPORT, "packet queue overflow");
        return 0;
    }
    if (u->o.verbose && r == &u->event) {
        trace_packet(u, "hold", BSBT_PACKET_EVENT, b, n);
        trace(u, "event hold depth=%u posted=%d", r->count, trace_event_posted(u));
    }
    return 1;
}
static unsigned le16(const uint8_t *b) { return b[0] | ((unsigned)b[1] << 8); }
static uint32_t le32(const uint8_t *b) {
    return b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}
static int valid_endpoint(struct btusb *u, unsigned ep) {
    return ep == 0 || (!u->o.dummy && (ep == 0x81 || ep == 0x82 || ep == 2 || ep == 0x83 || ep == 3));
}
static void setup(struct btusb *u, uint64_t s) {
    unsigned bm = s & 255, req = (s >> 8) & 255, value = (s >> 16) & 65535, index = (s >> 32) & 65535, n = s >> 48;
    u->replyLength = u->replyOffset = u->controlLength = 0;
    u->controlExpected = n;
    u->controlKind = 0;
    u->controlStall = 0;
    u->controlActive = 1;
    u->controlIn = (bm & 0x80) != 0;
    if (u->o.verbose)
        trace(u, "setup bmRequestType=0x%02x bRequest=0x%02x wValue=0x%04x wIndex=0x%04x wLength=%u",
              bm, req, value, index, n);
    if ((bm == 0x20 || bm == 0x21) && req == 0 && value == 0 && index == 0 && !u->o.dummy && n >= 3 && n <= 258) {
        u->controlKind = 1;
        return;
    }
    if ((bm & 0x60) != 0) {
        u->controlStall = 1;
        return;
    }
    if (req == 6 && bm == 0x80 &&
        (((value >> 8) == 3 && (index == 0 || index == 0x409)) ||
         (((value >> 8) == 1 || (value >> 8) == 2) && index == 0 && (value & 255) == 0))) {
        unsigned d = value >> 8;
        u->replyLength = (unsigned)(d == 1   ? btusb_device_descriptor(&u->o, u->reply, sizeof(u->reply))
                                    : d == 2 ? btusb_config_descriptor(&u->o, u->reply, sizeof(u->reply))
                                    : d == 3 ? btusb_string_descriptor(&u->o, value & 255, u->reply, sizeof(u->reply))
                                             : 0);
        if (!u->replyLength)
            u->controlStall = 1;
    } else if (req == 0 && (bm == 0x80 || bm == 0x81 || bm == 0x82) && value == 0 && n == 2 &&
               ((bm == 0x80 && index == 0) || (bm == 0x81 && index < (u->o.dummy ? 1u : 2u)) ||
                (bm == 0x82 && valid_endpoint(u, index)))) {
        u->reply[0] = bm == 0x82 ? u->halted[index] : 0;
        u->reply[1] = 0;
        u->replyLength = 2;
    } else if (req == 8 && bm == 0x80 && value == 0 && index == 0 && n == 1) {
        u->reply[0] = (uint8_t)u->config;
        u->replyLength = 1;
    } else if (req == 9 && bm == 0 && value <= 1 && index == 0 && n == 0) {
        u->config = value;
        u->alt = 0;
        sco_stream_reset(u);
        u->scoOut.count = 0;
    } else if (req == 5 && bm == 0 && value <= 127 && index == 0 && n == 0) {
    } else if (req == 10 && bm == 0x81 && value == 0 && index < (!u->o.dummy ? 2u : 1u) && n == 1) {
        u->reply[0] = (uint8_t)(index ? u->alt : 0);
        u->replyLength = 1;
    } else if (req == 11 && bm == 1 && n == 0 &&
               ((index == 0 && value == 0) || (!u->o.dummy && index == 1 && value < BTUSB_SCO_ALTS))) {
        if (index == 1 && u->alt != value) {
            trace(u, "SCO alternate %u -> %u mps=%u links=%u", u->alt, value, btusb_sco_mps[value], u->scoLinkCount);
            u->alt = value;
            sco_stream_reset(u);
            if (!value)
                u->scoOut.count = 0;
        }
    } else if (req == 1 && bm == 2 && value == 0 && n == 0 && index != 0 && valid_endpoint(u, index)) {
        u->halted[index] = 0;
    } /* clear ENDPOINT_HALT */
    else
        u->controlStall = 1;
    if (u->replyLength > n)
        u->replyLength = n;
}
/* Bounded diagnostics, before compatibility changes. Opcode numbers below
 * use the standard HCI layouts (local pinned Linux hci.h corroborates PIN,
 * passkey, OOB, LTK and IRK fields). Redact ambiguous security commands too.
 * New opcode ranges and unknown vendor layouts require explicit review. */
static int redact_command_parameters(unsigned opcode, unsigned plen) {
    static const uint16_t sensitive[] = {
        0x040b, 0x040c, 0x040d, /* link key/PIN replies */
        0x042e, 0x0430, 0x0431, 0x0433, 0x0445, /* passkey/OOB */
        0x0c11, /* Write Stored Link Key */
        0x2017, 0x2019, 0x201a, /* AES key, encryption LTK, LTK reply */
        0x2025, 0x2026, 0x2027, /* P-256/DHKey and resolving-list IRKs */
    };
    for (size_t i = 0; i < sizeof(sensitive) / sizeof(sensitive[0]); ++i)
        if (opcode == sensitive[i]) return 1;
    /* The sole vendor exception is the explicitly requested 8-byte address
     * diagnostic. No inference about other vendor commands' contents. */
    if ((opcode >> 10) == 0x3f) return opcode != 0xfd3c || plen != 8;
    if ((opcode >= 0x0401 && opcode <= 0x0445) ||
        (opcode >= 0x0801 && opcode <= 0x0811) ||
        (opcode >= 0x0c01 && opcode <= 0x0c83) ||
        (opcode >= 0x1001 && opcode <= 0x100f) ||
        (opcode >= 0x1401 && opcode <= 0x140c) ||
        (opcode >= 0x2001 && opcode <= 0x204e)) return 0;
    /* Includes DHKey v2 and BIG commands carrying Broadcast_Code. */
    return 1;
}
static void trace_control_parameters(struct btusb *u) {
    if (!u->log) return;
    unsigned opcode = le16(u->control), plen = u->control[2];
    if (redact_command_parameters(opcode, plen)) {
        trace(u, "HCI params 0x%04x plen=%u redacted", opcode, plen);
        return;
    }
    char parameters[3 * 32 + 1];
    unsigned shown = plen > 32 ? 32 : plen;
    parameters[0] = '\0';
    for (unsigned j = 0; j < shown; ++j)
        (void)snprintf(parameters + 3 * j, 4, " %02x", u->control[3 + j]);
    if (shown < plen)
        trace(u, "HCI params 0x%04x%s (truncated plen=%u shown=32)", opcode, parameters, plen);
    else
        trace(u, "HCI params 0x%04x%s", opcode, parameters);
}
static const char *sco_voice_codec(unsigned setting) {
    return (setting & 0x0003u) == 0 ? "CVSD" : "non-CVSD";
}
/* macOS opens the USB isochronous interface from bluetoothd
 * OI_HciIfc_EnableSCO_USB only after an audio client opens HFP (25G241). This
 * observer records that host decision but never opens SCO, changes routing or
 * rewrites a codec. The legacy layouts match Linux hci_conn.c
 * hci_setup_sync_conn and hci_event.c hci_sync_conn_request_evt at the commit
 * pinned in refs.lock; Linux names 0x0060 BT_VOICE_CVSD_16BIT. Enhanced setup
 * carries separate air and host coding formats and explicit data paths. */
static void observe_sco_command(struct btusb *u) {
    unsigned opcode = le16(u->control), plen = u->control[2];
    if (opcode == 0x0c26) { /* Write Voice Setting */
        if (plen == 2) {
            unsigned voice = le16(u->control + 3);
            trace(u, "HCI SCO voice setting=0x%04x codec=%s", voice, sco_voice_codec(voice));
        } else
            trace(u, "HCI SCO voice setting malformed plen=%u expected=2", plen);
        return;
    }
    if (opcode == 0x0428) { /* Setup Synchronous Connection */
        if (plen == 17) {
            unsigned voice = le16(u->control + 15);
            ++u->scoSetup;
            trace(u, "HCI SCO setup opcode=0x0428 handle=0x%03x tx=%u rx=%u max-latency=%u "
                  "voice=0x%04x codec=%s retrans=%u packet-type=0x%04x", le16(u->control + 3) & 0xfff,
                  le32(u->control + 5), le32(u->control + 9), le16(u->control + 13), voice,
                  sco_voice_codec(voice), u->control[17], le16(u->control + 18));
        } else
            trace(u, "HCI SCO setup opcode=0x0428 malformed plen=%u expected=17", plen);
        return;
    }
    if (opcode == 0x0429) { /* Accept Synchronous Connection Request */
        if (plen == 21) {
            unsigned voice = le16(u->control + 19);
            ++u->scoAccept;
            trace(u, "HCI SCO accept opcode=0x0429 tx=%u rx=%u max-latency=%u voice=0x%04x "
                  "codec=%s retrans=%u packet-type=0x%04x", le32(u->control + 9),
                  le32(u->control + 13), le16(u->control + 17), voice, sco_voice_codec(voice),
                  u->control[21], le16(u->control + 22));
        } else
            trace(u, "HCI SCO accept opcode=0x0429 malformed plen=%u expected=21", plen);
        return;
    }
    if (opcode == 0x043d || opcode == 0x043e) {
        int setup = opcode == 0x043d;
        unsigned expected = setup ? 59 : 63;
        const char *name = setup ? "setup" : "accept";
        if (plen != expected) {
            trace(u, "HCI SCO %s opcode=0x%04x malformed plen=%u expected=%u", name, opcode, plen, expected);
            return;
        }
        if (setup) ++u->scoSetup;
        else ++u->scoAccept;
        trace(u, "HCI SCO %s opcode=0x%04x plen=%u", name, opcode, plen);
        /* Core Vol 4 Part E 7.1.45/46 share the fields after the handle or
         * peer address. Linux hci_enhanced_setup_sync uses air format 2 in
         * both directions for CVSD. Data path 0 carries audio on HCI. */
        const uint8_t *p = u->control + 3 + (setup ? 2 : 6);
        const char *codec = p[8] == 2 && p[13] == 2 ? "CVSD" : "other";
        if (setup)
            trace(u, "HCI SCO enhanced setup handle=0x%03x codec=%s", le16(u->control + 3) & 0xfff, codec);
        trace(u, "HCI SCO enhanced %s codec=%s air-tx/rx=%u/%u host-in/out=%u/%u "
              "bits-in/out=%u/%u path-in/out=%u/%u", name, codec, p[8], p[13],
              p[30], p[35], le16(p + 40), le16(p + 42), p[48], p[49]);
    }
}
/* Opt-in scan-filter diagnostic. Legacy 7.8.10 layout is type(1),
 * interval(2), window(2), own address(1), filter policy(1): policy index 6,
 * NOT 5. Extended 7.8.64 starts own address, filter policy, scanning PHYs,
 * followed by five bytes for each selected PHY. Never change address type.
 * Framing is validated first; the real controller supplies every reply. */
static const struct {
    uint16_t opcode;
    uint8_t plen, parameter, from, to;
    const char *field;
} command_compat_rules[] = {
    {0x200b, 7, 6, 0x01, 0x00, "scanning_filter_policy"},
    {0x2041, 8, 1, 0x01, 0x00, "scanning_filter_policy"},
    {0x2041, 13, 1, 0x01, 0x00, "scanning_filter_policy"},
};
static void command_compat(struct btusb *u) {
    if (!u->o.compatScanFilter) return;
    if (le16(u->control) == 0x2041) {
        if (u->control[2] < 3) return;
        unsigned phys = u->control[5];
        if (!((u->control[2] == 8 && (phys == 1 || phys == 4)) ||
              (u->control[2] == 13 && phys == 5))) return;
    }
    for (size_t i = 0; i < sizeof(command_compat_rules) / sizeof(command_compat_rules[0]); ++i) {
        if (le16(u->control) != command_compat_rules[i].opcode ||
            u->control[2] != command_compat_rules[i].plen ||
            command_compat_rules[i].parameter >= command_compat_rules[i].plen)
            continue;
        uint8_t *value = &u->control[3u + command_compat_rules[i].parameter];
        if (*value != command_compat_rules[i].from)
            continue;
        *value = command_compat_rules[i].to;
        trace(u, "HCI compat 0x%04x %s 0x%02x->0x%02x", command_compat_rules[i].opcode,
              command_compat_rules[i].field, command_compat_rules[i].from, command_compat_rules[i].to);
        break; /* Never cascade rewrites. */
    }
}
/* bluetoothd sets LE_Event_Mask 0x1f (no Data Length Change, no PHY Update
 * Complete), yet when its local and remote LE features both show 2M PHY it
 * waits for a PHY Update Complete before the link is "ready", and defers SMP
 * until then (bluetoothd: "Got Security request before link is ready ...",
 * "Remote Features ... 2M [remote 1, local 1] PHYReady:no"). A 2M-capable
 * peer such as the Surface Flex Keyboard therefore never pairs. Hide LE 2M
 * PHY (bit 8) and LE Coded PHY (bit 11). Data Length Extension stays: the
 * bluetoothd waits first for Data Length Change when both peers support DLE,
 * then for PHY Update Complete when applicable. The Flex touchpad's 63-byte
 * reports at 125 Hz do not fit 27-byte PDUs (the touchpad stalled). */
#define BTUSB_LE_FEATURES_HIDDEN_0 0x00u
#define BTUSB_LE_FEATURES_HIDDEN_1 0x09u
int btusb_compat_le_features(uint8_t *b, unsigned n) {
    if (n != 14 || b[0] != 0x0e || b[1] != 12 || le16(b + 3) != 0x2003 || b[5] != 0)
        return 0;
    unsigned before0 = b[6], before1 = b[7];
    b[6] = (uint8_t)(b[6] & ~BTUSB_LE_FEATURES_HIDDEN_0);
    b[7] = (uint8_t)(b[7] & ~BTUSB_LE_FEATURES_HIDDEN_1);
    return b[6] != before0 || b[7] != before1;
}
static int flex_disconnect_same(const struct btusb *u, const uint8_t *b, unsigned n) {
    return (u->flexDisconnectPhase == FLEX_DISCONNECT_HELD ||
            u->flexDisconnectPhase == FLEX_DISCONNECT_READY ||
            u->flexDisconnectPhase == FLEX_DISCONNECT_RESPONSE) &&
           n == sizeof(u->flexDisconnect) && !memcmp(b, u->flexDisconnect, n);
}
/* Disconnect is an asynchronous HCI command: Core Vol 4 Part E 7.1.6 and
 * 7.7.15 require Command Status, not Command Complete. The returned credit lets
 * bluetoothd continue teardown and send Reset while the command is held. */
static int flex_disconnect_status(struct btusb *u) {
    static const uint8_t event[6] = {0x0f, 4, 0, 1, 0x06, 0x04};
    return enqueue(u, &u->event, event, sizeof(event));
}
/* bluetoothd on macOS 26 build 25G241 can disable LE scan (0x200c 00 01) or
 * disconnect another device between Disconnect(Flex, 0x13) and Reset, waiting
 * for each command's reply. Let only non-Flex teardown commands run during the
 * hold; anything else promotes Disconnect first so Reset stays adjacent. */
static int flex_disconnect_teardown_passthrough(const struct btusb *u, unsigned opcode,
                                                const uint8_t *cmd, unsigned len) {
    if (len < 3 || cmd[2] + 3u != len)
        return 0;
    unsigned plen = cmd[2];
    const uint8_t *p = cmd + 3;
    unsigned heldHandle = le16(u->flexDisconnect + 3) & 0xfff;
    switch (opcode) {
    case 0x0406:
        return plen == 3 && (le16(p) & 0xfff) != heldHandle;
    case 0x0c1a:
    case 0x200a:
        return plen == 1 && p[0] == 0;
    case 0x200c:
        return plen == 2 && p[0] == 0;
    case 0x200e:
        return plen == 0;
    case 0x2039:
        return plen >= 2 && p[0] == 0;
    case 0x2042:
        return plen == 6 && p[0] == 0;
    default:
        return 0;
    }
}
static void command_packet(struct btusb *u) {
    if (u->controlLength != u->controlExpected || u->controlLength < 3 || u->control[2] + 3u != u->controlLength) {
        u->controlStall = 1;
        return;
    }
    trace_packet(u, "host-command", BSBT_PACKET_COMMAND, u->control, u->controlLength);
    trace_control_parameters(u);
    observe_sco_command(u);
    u->hostSeen = 1;
    uint64_t t = now(u);
    flex_disconnect_prepare(u, t);
    if (u->o.compatStaticRandom && le16(u->control) == 0x2005 && u->control[2] == 6) {
        char text[18];
        random_address_text(u->control + 3, text);
        u->hostRandomSinceReset = 1;
        if (u->randomPending) {
            u->randomPending = 0;
            if (u->randomPhase == 1)
                u->randomPhase = 0;
        }
        trace(u, "HCI compat host 0x2005 address %s", text);
    }
    if (le16(u->control) == 0x0c35) {
        uint8_t e[] = {0x0e, 4, 1, 0x35, 0x0c, 0x01};
        enqueue(u, &u->event, e, sizeof(e));
        trace(u, "refused HCI Host Number Of Completed Packets 0x0c35");
    } else {
        unsigned opcode = le16(u->control);
        if (opcode == 0x0406 && !u->controllerNoCredit &&
            flex_disconnect_same(u, u->control, u->controlLength)) {
            btusb_flex_disconnect_outcome(u->flex, BTUSB_FLEX_DISCONNECT_DUPLICATE,
                                          t - u->flexDisconnectAt, 0);
            (void)flex_disconnect_status(u);
            return;
        }
        if (u->flexDisconnectPhase == FLEX_DISCONNECT_HELD) {
            if (opcode == 0x0c03 && u->controlLength == 3 && u->control[2] == 0) {
                btusb_flex_disconnect_outcome(u->flex, BTUSB_FLEX_DISCONNECT_RESET_DROP,
                                              t - u->flexDisconnectAt, 0);
                flex_disconnect_forget(u);
            } else if (!flex_disconnect_teardown_passthrough(u, opcode, u->control, u->controlLength)) {
                btusb_flex_disconnect_outcome(u->flex, BTUSB_FLEX_DISCONNECT_EARLY_FORWARD,
                                              t - u->flexDisconnectAt, opcode);
                u->flexDisconnectPhase = FLEX_DISCONNECT_READY;
            }
        }
        if (opcode == 0x2001 && u->control[2] == 8 && !(u->control[3] & 0x40)) {
            unsigned before = u->control[3];
            u->control[3] |= 0x40;
            trace(u, "HCI compat 0x2001 event_mask %02x %02x %02x %02x %02x %02x %02x %02x -> %02x %02x %02x %02x %02x %02x %02x %02x", before, u->control[4], u->control[5], u->control[6], u->control[7], u->control[8], u->control[9], u->control[10], u->control[3], u->control[4], u->control[5], u->control[6], u->control[7], u->control[8], u->control[9], u->control[10]);
        }
        command_compat(u);
        if (opcode == 0x0c03)
            u->readClockCount = 0; /* HCI Reset answers no earlier command */
        if (opcode == 0x1407 && u->control[2] == 3) {
            if (u->readClockCount == 4) {
                memmove(u->readClockHandle, u->readClockHandle + 1, 3 * sizeof(u->readClockHandle[0]));
                --u->readClockCount;
            }
            /* Which_Clock 1 replies carry the handle the controller used; only
             * Which_Clock 0 (handle ignored) is answered for the host's handle. */
            u->readClockHandle[u->readClockCount++] = u->control[5] ? ~0u : le16(u->control + 3) & 0xfff;
        }
        if (u->flex)
            btusb_flex_host_command(u->flex, u->control, u->controlLength);
        uint64_t linkGeneration = 0;
        if (u->bound && !u->stopping && !u->reconnecting && !u->resetPhase &&
            !u->flexDisconnectPhase && !u->hostCommands && !u->command.count &&
            !u->randomPhase && !u->randomPending && !u->flexControlPhase &&
            !u->controllerNoCredit &&
            btusb_flex_defer_disconnect(u->flex, u->control, u->controlLength, &linkGeneration)) {
            memcpy(u->flexDisconnect, u->control, sizeof(u->flexDisconnect));
            u->flexDisconnectPhase = FLEX_DISCONNECT_HELD;
            u->flexDisconnectLinkLost = 0;
            u->flexDisconnectGeneration = linkGeneration;
            u->flexDisconnectAt = t;
            u->flexDisconnectResponseAt = 0;
            btusb_flex_disconnect_outcome(u->flex, BTUSB_FLEX_DISCONNECT_DEFERRED, 0, 0);
            (void)flex_disconnect_status(u);
            return;
        }
        enqueue(u, &u->command, u->control, u->controlLength);
        if (opcode == 0x2019 || opcode == 0x201a)
            btusb_smp_wipe(u->control, u->controlLength);
    }
}
/* An isochronous message completes in its own 1 ms frame, not before: the
 * frame number in its control word is the low 8 bits of the frame clock that
 * frame_now reports to the kernel. ASAP messages take one frame each. */
static int iso_due(struct btusb *u, struct endpoint *e, const IOUSBHostCIMessage *m, int *expired) {
    uint64_t frame = 0, timestamp = 0;
    if (!u->ci.frame_now)
        return 1;
    u->ci.frame_now(u->ci.ctx, &frame, &timestamp);
    if (m->control & IOUSBHostCIIsochronousTransferControlASAP) {
        if (frame + 1 <= e->isoFrame)
            return 0;
        e->isoFrame = frame + 1;
        return 1;
    }
    unsigned want = (unsigned)((m->control & IOUSBHostCIIsochronousTransferControlFrameNumber) >>
                               IOUSBHostCIIsochronousTransferControlFrameNumberPhase);
    if (e->scheduledIso != m) {
        int delta = (int8_t)(uint8_t)(want - (unsigned)(frame & 0xff));
        e->scheduledFrame = delta < 0 && frame < (unsigned)-delta ? 0 : frame + delta;
        e->scheduledIso = m;
    }
    if (e->scheduledFrame > frame)
        return 0;
    *expired |= e->scheduledFrame < u->firstLiveFrame;
    e->scheduledIso = NULL;
    return 1;
}
static void service(struct btusb *u, struct endpoint *e) {
    if (!e->used || !u->ci.endpoint_state || u->stopping ||
        (u->reconnecting && !(u->reprobeOnOnline && (e->ep == 0 || e->ep == BTUSB_EVENT_EP))) ||
        (u->resetPhase && e->ep == BTUSB_ACL_IN_EP))
        return;
    for (unsigned step = 0; step < BTUSB_MAX_UNIT; step++) {
        if (u->ci.endpoint_state(u->ci.ctx, e->address, e->ep) != IOUSBHostCIEndpointStateActive)
            return;
        const IOUSBHostCIMessage *m = e->cursor ? e->cursor : u->ci.endpoint_current(u->ci.ctx, e->address, e->ep);
        if (!m || !(m->control & IOUSBHostCIMessageControlValid))
            return;
        unsigned t = type(m), n = m->data0 & IOUSBHostCINormalTransferData0Length, done = 0;
        if (++e->unitMessages > BTUSB_MAX_UNIT) {
            btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "transfer unit exceeds message bound");
            return;
        }
        if (t == IOUSBHostCIMessageTypeLink) {
            uintptr_t target = (uintptr_t)m->data1;
            if (!target || target % _Alignof(uint64_t) != 0 || target < 4096 || target == (uintptr_t)m) {
                btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "invalid transfer link");
                return;
            }
            e->cursor = (const IOUSBHostCIMessage *)target;
            continue;
        }
        int expired = u->retainedSuspend;
        IOUSBHostCIMessageStatus st = IOUSBHostCIMessageStatusSuccess;
        if (e->deferredError != IOUSBHostCIMessageStatusReserved) {
            st = e->deferredError;
        } else if (e->ep != 0 && u->halted[e->ep]) {
            st = IOUSBHostCIMessageStatusStallError;
        } else if (t == IOUSBHostCIMessageTypeSetupTransfer && e->ep == 0) {
            setup(u, m->data1);
            if (u->controlStall)
                st = IOUSBHostCIMessageStatusStallError;
        } else if (t == IOUSBHostCIMessageTypeStatusTransfer && e->ep == 0) {
            if (!u->controlActive)
                u->controlStall = 1;
            if (u->controlKind && !u->controlStall) {
                if (u->parkedControl && now(u) >= u->controlDeadline) {
                    st = IOUSBHostCIMessageStatusTransactionError;
                } else if (u->retainedSuspend && u->controlExpected == 3 && u->controlLength == 3 && !u->control[2] &&
                    le16(u->control) == 0x1001 && u->localVersion[0]) {
                    // Firmware identity survives retained D3hot. The reply
                    // carries zero credits until the power owner restores D0.
                    enqueue(u, &u->event, u->localVersion, sizeof(u->localVersion));
                    u->hostSeen = 1;
                } else if ((u->retainedSuspend || u->reprobeOnOnline) && u->controlExpected == u->controlLength &&
                           u->controlLength >= 3 && u->control[2] + 3u == u->controlLength) {
                    if (u->retainedSuspend)
                        u->hostSeen = 1;
                    if (!u->parkedControl) {
                        u->parkedControl = 1;
                        // Vol 4 Part E 4.4 recommends a one-second HCI
                        // response timer. Keep the USB status pending only
                        // inside that window, even if the power owner is busy.
                        u->controlDeadline = now(u) + 1000;
                        trace(u, "USB command awaiting firmware opcode=0x%04x", le16(u->control));
                    }
                    --e->unitMessages;
                    return;
                } else
                    command_packet(u);
            }
            if (u->controlStall)
                st = IOUSBHostCIMessageStatusStallError;
            u->parkedControl = 0;
            u->controlDeadline = 0;
            u->controlKind = u->controlActive = 0;
        } else if (e->ep == BTUSB_SCO_IN_EP || e->ep == BTUSB_SCO_OUT_EP) {
            if (t != IOUSBHostCIMessageTypeIsochronousTransfer)
                st = IOUSBHostCIMessageStatusStallError;
            else if (!iso_due(u, e, m, &expired)) {
                --e->unitMessages;
                return;
            } else if (n && !m->data1)
                st = IOUSBHostCIMessageStatusBadArgument;
            else if (e->ep == BTUSB_SCO_IN_EP)
                done = expired ? 0 : sco_in_frame(u, (uint8_t *)(uintptr_t)m->data1, n);
            else {
                sco_host_bytes(u, (const uint8_t *)(uintptr_t)m->data1, n, expired);
                done = n;
            }
        } else if (t != IOUSBHostCIMessageTypeNormalTransfer)
            st = IOUSBHostCIMessageStatusStallError;
        else if (n && !m->data1)
            st = IOUSBHostCIMessageStatusBadArgument;
        else if (e->ep == 0) {
            if (u->controlStall || !u->controlActive || (!u->controlIn && !u->controlKind && n))
                st = IOUSBHostCIMessageStatusStallError;
            else if (u->controlKind) {
                if (n > u->controlExpected - u->controlLength)
                    st = IOUSBHostCIMessageStatusStallError;
                else {
                    if (n)
                        memcpy(u->control + u->controlLength, (void *)(uintptr_t)m->data1, n);
                    u->controlLength += n;
                    done = n;
                }
            } else {
                done = u->replyLength - u->replyOffset;
                if (done > n)
                    done = n;
                if (done)
                    memcpy((void *)(uintptr_t)m->data1, u->reply + u->replyOffset, done);
                u->replyOffset += done;
            }
        } else if (e->ep == BTUSB_EVENT_EP || e->ep == BTUSB_ACL_IN_EP) {
            struct ring *r = e->ep == BTUSB_EVENT_EP ? &u->event : &u->aclIn;
            if (n == 0)
                goto transferred;
            if (e->shortPacket)
                goto transferred;
            if (!r->count) {
                --e->unitMessages;
                return;
            }
            struct packet *p = &r->p[r->head];
            unsigned offset = p->offset;
            done = p->length - p->offset;
            unsigned mps = e->ep == BTUSB_EVENT_EP ? BTUSB_EVENT_MPS : BTUSB_ACL_MPS;
            if (done > n)
                done = n;
            if (done)
                memcpy((void *)(uintptr_t)m->data1, p->bytes + p->offset, done);
            p->offset += done;
            if (u->o.verbose && e->ep == BTUSB_EVENT_EP) {
                trace_packet(u, "service", BSBT_PACKET_EVENT, p->bytes, p->length);
                trace(u, "event service offset=%u done=%u remaining=%u split=%d zlp=%d depth=%u",
                      offset, done, p->length - p->offset, p->offset < p->length, p->zlp, r->count);
            }
            if (done < n)
                e->shortPacket = 1;
            if (p->offset == p->length) {
                /* NormalTransfer describes a buffer, not a USB packet. Its
                 * completion covers all full-size USB packets plus a short
                 * packet/ZLP. An exact buffer fill leaves a required ZLP for
                 * the next request; spare buffer capacity consumes it here. */
                if (p->zlp || p->length % mps != 0 || done < n) {
                    /* A final short USB packet ends the unit even when it
                     * exactly fills this NoResponse descriptor. */
                    e->shortPacket = 1;
                    pop(r);
                } else {
                    p->zlp = 1;
                    if (u->o.verbose && e->ep == BTUSB_EVENT_EP)
                        trace(u, "event service requires ZLP depth=%u", r->count);
                }
            }
        } else if (e->ep == BTUSB_ACL_OUT_EP) {
            if (u->retainedSuspend) {
                --e->unitMessages;
                return;
            }
            if (!e->aclLoaded && n > sizeof(u->acl) - u->aclLength)
                st = IOUSBHostCIMessageStatusStallError;
            else {
                if (!e->aclLoaded) {
                    if (n)
                        memcpy(u->acl + u->aclLength, (void *)(uintptr_t)m->data1, n);
                    u->aclLength += n;
                    e->aclLoaded = 1;
                }
                done = n;
                while (u->aclLength >= 4) {
                    unsigned total = 4 + le16(u->acl + 2);
                    if (total > BTUSB_MAX_OUT_PACKET) {
                        st = IOUSBHostCIMessageStatusStallError;
                        break;
                    }
                    if (u->aclLength < total)
                        break;
                    // A single bulk descriptor can contain several ACL packets.
                    // Keep its unconsumed suffix until a TX frees a ring slot.
                    if (u->aclOut.count == u->aclOut.capacity) {
                        --e->unitMessages;
                        return;
                    }
                    int queued;
                    if (u->flex && btusb_flex_acl_is_smp(u->acl, total)) {
                        uint8_t smp[64];
                        unsigned length = total <= sizeof(smp) ? total : 0;
                        if (length) {
                            memcpy(smp, u->acl, length);
                            length = btusb_flex_host_acl(u->flex, smp, length, sizeof(smp));
                        }
                        queued = length == BTUSB_FLEX_ACL_HELD ? 1 /* the bridge sends it later */
                                 : length ? enqueue(u, &u->aclOut, smp, length) : enqueue(u, &u->aclOut, u->acl, total);
                        btusb_smp_wipe(smp, sizeof(smp));
                    } else {
                        if (u->flex)
                            btusb_flex_host_data(u->flex, u->acl, total);
                        queued = enqueue(u, &u->aclOut, u->acl, total);
                    }
                    if (!queued)
                        return;
                    u->aclLength -= total;
                    memmove(u->acl, u->acl + total, u->aclLength);
                }
                e->aclLoaded = 0;
            }
        } else
            st = IOUSBHostCIMessageStatusStallError;
    transferred:
        if (e->ep == BTUSB_ACL_OUT_EP)
            e->aclLoaded = 0;
        if (u->stopping)
            return;
        if (st == IOUSBHostCIMessageStatusStallError && e->ep != BTUSB_SCO_IN_EP && e->ep != BTUSB_SCO_OUT_EP)
            u->halted[e->ep] = 1;
        if (u->o.verbose && t != IOUSBHostCIMessageTypeIsochronousTransfer)
            trace(u, "transfer %s address=%u endpoint=0x%02x requested=%u completed=%u status=%u",
                  btusb_message_type_name(t), e->address, e->ep, n, done, (unsigned)st);
        /* The SDK completion helper itself skips NoResponse entries before
         * matching its argument. Process their payloads exactly once locally,
         * then pass only a response-enabled boundary to that helper. */
        if (m->control & IOUSBHostCIMessageControlNoResponse) {
            if (st != IOUSBHostCIMessageStatusSuccess)
                e->deferredError = st;
            e->cursor = m + 1;
            continue;
        }
        if (!u->ci.endpoint_complete(u->ci.ctx, e->address, e->ep, m, st, done)) {
            btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "transfer completion failed");
            return;
        }
        e->cursor = NULL;
        e->unitMessages = 0;
        e->deferredError = IOUSBHostCIMessageStatusReserved;
        e->shortPacket = 0;
        if (st != IOUSBHostCIMessageStatusSuccess)
            return;
    }
}
static void services(struct btusb *u) {
    for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; i++)
        service(u, &u->endpoints[i]);
    submit(u);
}
void btusb_doorbells(struct btusb *u, const IOUSBHostCIDoorbell *bells, uint32_t count) {
    for (uint32_t j = 0; j < count; j++) {
        unsigned a = (bells[j] & IOUSBHostCIDoorbellDeviceAddress) >> IOUSBHostCIDoorbellDeviceAddressPhase,
                 ep = (bells[j] & IOUSBHostCIDoorbellEndpointAddress) >> IOUSBHostCIDoorbellEndpointAddressPhase;
        for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; i++) {
            struct endpoint *e = &u->endpoints[i];
            if (e->used && e->address == a && e->ep == ep && u->ci.endpoint_doorbell(u->ci.ctx, a, ep, bells[j]))
                service(u, e);
        }
    }
    submit(u);
    /* The host drained a held ring: resume the kernel queue now, not at a tick. */
    if (u->inHeld && in_room(u))
        btusb_transport_ready(u);
}
/* Counters a Surface run reads for A2DP (ACL) and HFP (SCO): one line every
 * BTUSB_STATS_MS while they change, and one when an SCO link goes down. */
static void stats_line(struct btusb *u, int force) {
    unsigned v[15] = {u->aclTx, u->aclRx, u->scoTx, u->scoRx, u->scoSetup, u->scoAccept,
                      u->scoInFrames, u->scoUnderflow, u->scoInDropped, u->scoOutDropped,
                      u->scoBadHandle, u->aclCompleted, u->aclFlushed, u->aclInFull, u->eventFull};
    uint64_t t = now(u);
    if (!force && t - u->statsAt < BTUSB_STATS_MS)
        return;
    u->statsAt = t;
    if (!force && !memcmp(v, u->statsLast, sizeof(v)))
        return;
    memcpy(u->statsLast, v, sizeof(v));
    trace(u, "traffic acl tx=%u rx=%u sco tx=%u rx=%u setup=%u accept=%u in-frames=%u underflow=%u "
          "in-dropped=%u out-dropped=%u bad-handle=%u alt=%u links=%u acl-done=%u flushed=%u acl-in-full=%u "
          "event-full=%u", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10],
          u->alt, u->scoLinkCount, v[11], v[12], v[13], v[14]);
}
/* BR/EDR link readout for audio runs (#601): who dropped a link and with which
 * HCI reason, whether ACL credits came back (Number Of Completed Packets) or
 * the controller flushed, sniff and role changes, and the Read Clock value that
 * bluetoothd uses for A2DP timesync. Events pass through unchanged. */
static void controller_event_link(struct btusb *u, const uint8_t *b, unsigned n) {
    if (n < 2 || n != 2u + b[1])
        return;
    switch (b[0]) {
    case 0x03: /* Connection Complete */
        if (n == 13)
            trace(u, "HCI link up handle=0x%03x status=0x%02x type=%u", le16(b + 3) & 0xfff, b[2], b[11]);
        break;
    case 0x05: /* Disconnection Complete */
        if (n == 6)
            trace(u, "HCI link down handle=0x%03x status=0x%02x reason=0x%02x", le16(b + 3) & 0xfff, b[2], b[5]);
        break;
    case 0x10: /* Hardware Error */
        if (n == 3)
            trace(u, "HCI hardware error code=0x%02x", b[2]);
        break;
    case 0x11: /* Flush Occurred */
        if (n == 4) {
            ++u->aclFlushed;
            trace(u, "HCI flush occurred handle=0x%03x", le16(b + 2) & 0xfff);
        }
        break;
    case 0x12: /* Role Change */
        if (n == 10)
            trace(u, "HCI role change status=0x%02x role=%u", b[2], b[9]);
        break;
    case 0x13: /* Number Of Completed Packets */
        if (n >= 3 && n == 3u + 4u * b[2])
            for (unsigned i = 0; i < b[2]; ++i)
                u->aclCompleted += le16(b + 5 + 4 * i);
        break;
    case 0x14: /* Mode Change */
        if (n == 8)
            trace(u, "HCI mode change handle=0x%03x status=0x%02x mode=%u interval=%u", le16(b + 3) & 0xfff, b[2],
                  b[5], le16(b + 6));
        break;
    case 0x1a: /* Data Buffer Overflow */
        if (n == 3)
            trace(u, "HCI data buffer overflow link_type=%u", b[2]);
        break;
    case 0x0e: /* Command Complete: Read Clock */
        if (n == 14 && le16(b + 3) == 0x1407)
            trace(u, "HCI read clock status=0x%02x handle=0x%03x clock=0x%02x%02x%02x%02x accuracy=%u", b[5],
                  le16(b + 6) & 0xfff, b[11], b[10], b[9], b[8], le16(b + 12));
        break;
    }
}
/* Read Clock with Which_Clock 0 asks for the local clock and the controller
 * ignores Connection_Handle (Core Vol 4 Part E 7.5.6; Linux hci_cc_read_clock
 * ignores the returned handle for it). bluetoothd sends it at every A2DP stream
 * start with the audio link's handle and looks up the link by the handle in
 * the reply (readClockCB -> handle lookup -> getBdaddrFromHandle); a reply
 * with another handle ends in "Failed to read BT clock" (#601). A successful
 * reply gets the handle the host sent; status, clock and accuracy stay the
 * controller's. Returns 1 when the rewritten reply is in out. */
static int read_clock_reply(struct btusb *u, const uint8_t *b, unsigned n, uint8_t out[14]) {
    if (n < 6 || b[0] != 0x0e || b[1] + 2u != n || le16(b + 3) != 0x1407 || !u->readClockCount)
        return 0;
    unsigned sent = u->readClockHandle[0];
    memmove(u->readClockHandle, u->readClockHandle + 1, (--u->readClockCount) * sizeof(u->readClockHandle[0]));
    if (n != 14 || b[5] || sent == ~0u || (le16(b + 6) & 0xfff) == sent)
        return 0;
    trace(u, "HCI compat 0x1407 read clock handle 0x%03x -> 0x%03x (local clock)", le16(b + 6) & 0xfff, sent);
    memcpy(out, b, 14);
    out[6] = (uint8_t)sent;
    out[7] = (uint8_t)((b[7] & 0xf0) | (sent >> 8));
    return 1;
}
/* Buffer sizes (host flow-control limits) and SCO link setup/teardown. */
static void controller_event_sco(struct btusb *u, const uint8_t *b, unsigned n) {
    if (n == 13 && b[0] == 0x0e && b[1] == 11 && le16(b + 3) == 0x1005 && !b[5]) {
        trace(u, "HCI buffer size acl=%u:%u sco=%u:%u (ACL OUT queue %u)", le16(b + 6), le16(b + 9), b[8],
              le16(b + 11), BTUSB_ACL_OUT_QUEUE);
        return;
    }
    if (n == 12 && b[0] == 0x0e && b[1] == 10 && le16(b + 3) == 0x2060 && !b[5]) {
        trace(u, "HCI LE buffer size acl=%u:%u iso=%u:%u", le16(b + 6), b[8], le16(b + 9), b[11]);
        return;
    }
    unsigned handle, linkType, airMode = 0xff;
    if (n == 19 && b[0] == 0x2c && b[1] == 17 && !b[2]) { /* Synchronous Connection Complete */
        handle = le16(b + 3) & 0xfff;
        linkType = b[11];
        airMode = b[18];
    } else if (n == 13 && b[0] == 0x03 && b[1] == 11 && !b[2] && b[11] == 0) { /* Connection Complete, SCO */
        handle = le16(b + 3) & 0xfff;
        linkType = 0;
    } else if (n == 6 && b[0] == 0x05 && b[1] == 4 && !b[2]) { /* Disconnection Complete */
        handle = le16(b + 3) & 0xfff;
        int i = sco_link_index(u, handle);
        if (i < 0)
            return;
        u->scoLinks[i] = u->scoLinks[--u->scoLinkCount];
        sco_purge_handle(u, handle);
        trace(u, "SCO link down handle=0x%03x reason=0x%02x links=%u", handle, b[5], u->scoLinkCount);
        stats_line(u, 1);
        return;
    } else
        return;
    if (sco_link_index(u, handle) >= 0 || u->scoLinkCount == BTUSB_SCO_LINKS) {
        trace(u, "SCO link handle=0x%03x not tracked links=%u", handle, u->scoLinkCount);
        return;
    }
    u->scoLinks[u->scoLinkCount].handle = handle;
    u->scoLinks[u->scoLinkCount].linkType = linkType;
    u->scoLinks[u->scoLinkCount++].airMode = airMode;
    trace(u, "SCO link up handle=0x%03x type=%s air_mode=%u alt=%u links=%u", handle,
          linkType == 2 ? "eSCO" : "SCO", airMode, u->alt, u->scoLinkCount);
}
static int own_reset_record(struct btusb *u, const struct bsbt_record_view *r) {
    if (!u->resetPhase)
        return 0;
    if (r->generation < u->resetGeneration) {
        if (r->kind == BSBT_RECORD_PACKET)
            trace_packet(u, "drop-reset-old", r->type, r->data, r->length);
        return 1;
    }
    /* A command response already recorded before RECOVERING belongs ahead of
     * the Reset completion, even if Reset was submitted before it was read. */
    if (r->kind == BSBT_RECORD_PACKET && r->generation == u->resetGeneration) {
        if (u->resetPhase == 1 && r->type == BSBT_PACKET_EVENT) {
            trace_packet(u, "preserve-before-reset", r->type, r->data, r->length);
            enqueue(u, &u->event, r->data, r->length);
        } else
            trace_packet(u, "drop-reset-boundary", r->type, r->data, r->length);
        return 1;
    }
    if (u->resetPhase == 1 && r->kind == BSBT_RECORD_STATE_CHANGED && r->generation == u->resetGeneration &&
        r->type == BSBT_STATE_RECOVERING && r->status == 0) {
        u->resetPhase = 2;
        trace(u, "own Reset preserve events=%u flush aclIn=%u partialAclBytes=%u", u->event.count, u->aclIn.count, u->aclLength);
        trace_event_queue(u, "preserve-reset");
        /* A processed NoResponse prefix cannot be combined with a packet
         * from the new generation. Report its stopped unit at the eventual
         * response boundary without accessing any later payload buffer. */
        for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; i++) {
            struct endpoint *e = &u->endpoints[i];
            if (e->used && ((e->ep == BTUSB_ACL_IN_EP && e->cursor) ||
                            (e->ep == BTUSB_ACL_OUT_EP && u->aclLength))) {
                e->deferredError = IOUSBHostCIMessageStatusTransactionError;
                trace(u, "own Reset abort partial USB unit endpoint=0x%02x", e->ep);
            }
        }
        u->aclIn.count = 0;
        u->aclLength = 0;
        sco_clear(u); /* Reset ends every SCO link without Disconnection Complete. */
        trace(u, "own Reset recovering generation=%llu", (unsigned long long)r->generation);
        return 1;
    }
    if (u->resetPhase == 2 && r->kind == BSBT_RECORD_TX_COMPLETE && r->generation == u->resetGeneration &&
        r->token == u->resetToken && r->status == 0) {
        u->flight = 0;
        u->resetPhase = 3;
        return 1;
    }
    if (u->resetPhase == 3 && r->kind == BSBT_RECORD_STATE_CHANGED && u->resetGeneration != UINT64_MAX &&
        r->generation == u->resetGeneration + 1 && r->type == BSBT_STATE_ONLINE && r->status == 0) {
        u->generation = r->generation;
        u->resetPhase = 4;
        return 1;
    }
    if (u->resetPhase == 4 && r->kind == BSBT_RECORD_PACKET && r->generation == u->generation &&
        r->type == BSBT_PACKET_EVENT && r->length == 6 && r->data[0] == 0x0e && r->data[1] == 4 && r->data[3] == 0x03 &&
        r->data[4] == 0x0c && r->data[5] == 0) {
        u->resetPhase = 0;
        u->controllerNoCredit = (r->data[2] == 0);
        u->randomPending = u->o.compatStaticRandom && !u->hostRandomSinceReset && !host_random_queued(u);
        u->randomPhase = 0;
        u->randomTxDone = u->randomReplyDone = 0;
        u->randomToken = 0;
        u->randomAt = now(u);
        trace(u, "own Reset complete generation=%llu", (unsigned long long)u->generation);
        enqueue(u, &u->event, r->data, r->length);
        return 1;
    }
    btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "own Reset sequence mismatch");
    return 1;
}
static void service_recovery_begin(struct btusb *u, const struct bsbt_record_view *r) {
    trace(u, "service recovery: transport state=%s generation=%llu lastError=0x%08x", bsbt_state_name(r->type),
          (unsigned long long)r->generation, r->status);
    link_port(u, 0);
    clear(u, 0);
    if (u->flex)
        btusb_flex_controller_reset(u->flex);
    btusb_pen_reset(&u->pen);
    u->submitStatusAt = 0;
    u->reprobeOnOnline = 0;
    u->serviceRecovery = 1;
    u->servicePowerRequested = 0;
    u->serviceAttempts = 0;
    u->serviceDelay = BTUSB_SERVICE_RETRY_MS;
    u->serviceAt = now(u);
    u->reconnecting = 1;
    u->reconnectAt = 0;
}
static void service_schedule_retry(struct btusb *u, const char *reason) {
    ++u->serviceAttempts;
    trace(u, "service recovery attempt %u failed: %s; retrying in %u ms", u->serviceAttempts, reason,
          u->serviceDelay);
    u->serviceAt = now(u) + u->serviceDelay;
    u->serviceDelay =
        u->serviceDelay >= BTUSB_SERVICE_RETRY_MAX_MS / 2 ? BTUSB_SERVICE_RETRY_MAX_MS : u->serviceDelay * 2;
}
static void service_recovery_step(struct btusb *u) {
    uint64_t t = now(u);
    if (!u->serviceRecovery || t < u->serviceAt)
        return;
    struct bsbt_status_view s;
    if (!status(u, &s)) {
        service_schedule_retry(u, "status unavailable");
        return;
    }
    if (s.nativeAdapterBound) {
        service_schedule_retry(u, "native adapter bound");
        return;
    }
    if (s.state != BSBT_STATE_ONLINE) {
        if (!u->servicePowerRequested || s.state == BSBT_STATE_FAILED || s.state == BSBT_STATE_STOPPED) {
            uint32_t on = 1;
            if (u->io.call(u->io.ctx, BSBT_SELECTOR_POWER, &on, sizeof(on), NULL, NULL)) {
                service_schedule_retry(u, "power request failed");
                return;
            }
            u->servicePowerRequested = 1;
            trace(u, "service recovery: requested power on (state=%s lastError=0x%08x)", bsbt_state_name(s.state),
                  s.lastError);
        }
        service_schedule_retry(u, "transport not Online");
        return;
    }
    /* A firmware failure does not release the kernel consumer, so this same
     * client can still own the binding. Re-bind either succeeds (the kernel
     * dropped it) or reports Busy/ExclusiveAccess for the retained binding. */
    int r = u->io.call(u->io.ctx, BSBT_SELECTOR_BIND, NULL, 0, NULL, NULL);
    if (r && !(u->bound && (r == kIOReturnBusy || r == kIOReturnExclusiveAccess))) {
        service_schedule_retry(u, r == kIOReturnBusy || r == kIOReturnExclusiveAccess ? "bind busy or exclusive"
                                                                                    : "bind failed");
        return;
    }
    if (!r)
        u->bound = 1;
    struct bsbt_status_view after;
    if (!status(u, &after) || after.state != BSBT_STATE_ONLINE || after.nativeAdapterBound) {
        service_schedule_retry(u, "post-bind transport not Online");
        return;
    }
    u->generation = after.generation;
    u->serviceRecovery = 0;
    u->servicePowerRequested = 0;
    u->reconnecting = 1;
    u->reconnectAt = t + BTUSB_RECONNECT_DELAY_MS;
    trace(u, "service recovery: rebound generation=%llu after %u failed attempt(s); reconnecting",
          (unsigned long long)u->generation, u->serviceAttempts);
    btusb_transport_ready(u);
}
/* Consume the controller's real Command Status for a forwarded Flex Disconnect
 * (bluetoothd already received synthetic status 0x00, ncmd=1). Pinned Linux
 * hci_cs_disconnect and handle_cmd_cnt_and_timer keep real status and ncmd
 * effective: a nonzero status without prior Disconnection Complete tears down
 * the USB binding, and ncmd==0 holds command submission until credits return. */
static int flex_disconnect_response(struct btusb *u, const struct bsbt_record_view *r) {
    if ((u->flexDisconnectPhase != FLEX_DISCONNECT_RESPONSE &&
         u->flexDisconnectPhase != FLEX_DISCONNECT_CREDITS) ||
        r->kind != BSBT_RECORD_PACKET || r->type != BSBT_PACKET_EVENT ||
        r->generation != u->generation)
        return 0;
    if (u->flexDisconnectPhase == FLEX_DISCONNECT_CREDITS) {
        if (!((r->length >= 5 && r->data[0] == 0x0e && r->data[1] + 2u == r->length) ||
              (r->length == 6 && r->data[0] == 0x0f && r->data[1] == 4)))
            return 0;
        unsigned ncmd = r->data[0] == 0x0e ? r->data[2] : r->data[3];
        unsigned opcode = r->data[0] == 0x0e ? le16(r->data + 3) : le16(r->data + 4);
        if (!ncmd)
            return opcode == 0x0000;
        flex_disconnect_forget(u);
        return opcode == 0x0000;
    }
    if (r->length < 5)
        return 0;
    unsigned opcode = r->data[0] == 0x0f && r->length >= 6 ? le16(r->data + 4)
                    : r->data[0] == 0x0e ? le16(r->data + 3) : 0;
    if (opcode != 0x0406)
        return 0;
    if (r->length != 6 || r->data[0] != 0x0f || r->data[1] != 4) {
        flex_disconnect_forget(u);
        btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "invalid deferred Disconnect response");
        return 1;
    }
    unsigned hciStatus = r->data[2], ncmd = r->data[3];
    trace(u, "flex keyboard deferred Disconnect controller status=0x%02x ncmd=%u", hciStatus, ncmd);
    if (hciStatus && !(hciStatus == 0x02 && u->flexDisconnectLinkLost)) {
        flex_disconnect_forget(u);
        btusb_request_stop(u, BSBT_EXIT_HCI, "deferred Disconnect rejected by controller");
        return 1;
    }
    if (!ncmd)
        u->flexDisconnectPhase = FLEX_DISCONNECT_CREDITS;
    else
        flex_disconnect_forget(u);
    return 1;
}
static int service_drain(struct btusb *u) {
    unsigned i;
    for (i = 0; i < 512; i++) {
        uint8_t b[BSBT_MAX_RECORD];
        uint32_t n = sizeof(b);
        int rc = u->io.dequeue(u->io.ctx, b, &n);
        if (!rc)
            break;
        if (rc < 0) {
            trace(u, "service recovery: queue read failed; polling status");
            return 0;
        }
    }
    return i == 512;
}
int btusb_transport_ready(struct btusb *u) {
    if (!u->bound || u->stopping)
        return 0;
    if (u->serviceRecovery)
        return service_drain(u);
    u->inPending = 0;
    unsigned i;
    for (i = 0; i < 512; i++) {
        /* A record becomes at most one aclIn or event packet. With no room, leave
         * it in the kernel queue: serve posted host buffers first, then hold until
         * a doorbell or tick finds room. Flow control holds the rest upstream. */
        if (!in_room(u)) {
            services(u);
            if (u->stopping)
                return 0;
            if (!in_room(u)) {
                if (!u->inHeld) {
                    int acl = u->aclIn.count == u->aclIn.capacity;
                    if (acl) ++u->aclInFull;
                    else ++u->eventFull;
                    trace(u, "inbound held: %s ring full (acl-in=%u event=%u)", acl ? "acl-in" : "event",
                          u->aclIn.count, u->event.count);
                }
                u->inHeld = u->inPending = 1;
                return 0;
            }
        }
        u->inHeld = 0;
        uint8_t b[BSBT_MAX_RECORD];
        uint32_t n = sizeof(b);
        int rc = u->io.dequeue(u->io.ctx, b, &n);
        if (!rc)
            break;
        if (rc < 0) {
            btusb_request_stop(u, BSBT_EXIT_TRANSPORT, "queue read failed");
            return 0;
        }
        struct bsbt_record_view r;
        if (bsbt_decode_record(b, n, &r)) {
            btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "malformed kernel record");
            return 0;
        }
        if (u->o.verbose) {
            trace(u, "record kind=%u type=%u generation=%llu token=%llu length=%u status=0x%08x eventDepth=%u",
                  r.kind, r.type, (unsigned long long)r.generation, (unsigned long long)r.token,
                  r.length, r.status, u->event.count);
            if (r.kind == BSBT_RECORD_PACKET) trace_packet(u, "receive", r.type, r.data, r.length);
            if (!trace_event_posted(u))
                trace(u, "record no-event-transfer kind=%u generation=%llu eventDepth=%u resetPhase=%u",
                      r.kind, (unsigned long long)r.generation, u->event.count, u->resetPhase);
        }
        if (r.kind == BSBT_RECORD_STATE_CHANGED && r.generation >= u->generation &&
            (r.type == BSBT_STATE_FAILED || r.type == BSBT_STATE_STOPPED)) {
            trace(u, "transport state=%s generation=%llu lastError=0x%08x", bsbt_state_name(r.type),
                  (unsigned long long)r.generation, r.status);
            if (u->o.service) {
                service_recovery_begin(u, &r);
                return 0;
            }
            btusb_request_stop(u, BSBT_EXIT_TRANSPORT, "firmware Failed or Stopped");
            return 0;
        }
        /* Passive evidence sees original controller bytes once, before private
         * consumption, compatibility filtering or reset-boundary forwarding.
         * Submission is labelled as such; TX Complete confirms/fails it without
         * delaying or replaying any controller event. */
        if (u->flex && r.kind == BSBT_RECORD_TX_COMPLETE && r.token == u->flight &&
            r.generation == u->generation && u->observerCommand) {
            btusb_flex_command_tx(u->flex,u->observerCommand,!r.status);
            u->observerCommand = 0;
        }
        /* Prepare cancels outstanding TX before publishing Recovering. The
         * Flex observer above must see the failure before clear drops its opcode. */
        if (r.kind == BSBT_RECORD_TX_COMPLETE && r.status == (uint32_t)kIOReturnAborted &&
            r.generation == u->generation && u->flight && r.token == u->flight) {
            // stopHardware cancels the old token before publishing the new
            // generation. Keep USB enumerated until firmware is ready to probe.
            u->reprobeOnOnline = u->connected;
            wait_for_online(u);
            continue;
        }
        if (u->flex && r.kind == BSBT_RECORD_PACKET && r.type == BSBT_PACKET_EVENT &&
            (r.generation == u->generation || (u->resetPhase && r.generation == u->generation+1)))
            btusb_flex_observe_event(u->flex,r.data,r.length);
        if (r.kind == BSBT_RECORD_PACKET && r.type == BSBT_PACKET_EVENT && r.generation == u->generation) {
            if (r.length >= 5 && r.data[0] == 0x0e && r.data[1] + 2u == r.length)
                u->controllerNoCredit = (r.data[2] == 0);
            else if (r.length == 6 && r.data[0] == 0x0f && r.data[1] == 4)
                u->controllerNoCredit = (r.data[3] == 0);
        }
        if (flex_disconnect_response(u, &r)) {
            if (u->stopping)
                return 0;
            continue;
        }
        /* Account for host responses even when the reset boundary preserves them. */
        if (r.kind == BSBT_RECORD_PACKET && r.type == BSBT_PACKET_EVENT &&
            r.generation == u->generation &&
            ((r.length >= 5 && r.data[0] == 0x0e && r.data[3] == 0x05 && r.data[4] == 0x20) ||
             (r.length >= 6 && r.data[0] == 0x0f && r.data[4] == 0x05 && r.data[5] == 0x20))) {
            if (u->randomPhase == 2) {
                if (u->randomReplyDone || r.length != 6 || r.data[1] != 4) {
                    btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "invalid injected command response");
                    return 0;
                }
                unsigned status = r.data[0] == 0x0e ? r.data[5] : r.data[2];
                trace(u, "HCI compat injected 0x2005 status=0x%02x", status);
                if (r.data[0] == 0x0e || status)
                    u->randomReplyDone = 1;
                if (u->randomTxDone && u->randomReplyDone)
                    u->randomPhase = 3;
                continue;
            }
            if (u->randomPhase == 3) {
                btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "unexpected injected command response");
                return 0;
            }
        }
        if (r.kind == BSBT_RECORD_PACKET && r.type == BSBT_PACKET_EVENT && r.generation == u->generation &&
            ((r.length >= 5 && r.data[0] == 0x0e) || (r.length >= 6 && r.data[0] == 0x0f))) {
            unsigned opcode = r.data[0] == 0x0e ? le16(r.data + 3) : le16(r.data + 4);
            if (u->flexControlPhase == 2 && opcode == 0x2013) {
                if (u->flexControlReply || r.length != 6 || r.data[1] != 4) {
                    flex_control_finish(u, BSBT_EXIT_PROTOCOL, "invalid private update response; transport stopped");
                    btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "invalid private update response");
                    return 0;
                }
                unsigned status = r.data[0] == 0x0e ? r.data[5] : r.data[2];
                trace(u, "flex runtime Connection Update response status=0x%02x", status);
                if (status) u->flexControlStatus = BSBT_EXIT_HCI;
                u->flexControlReply = 1;
                flex_control_completed(u);
                continue; /* this status/credit belongs to the bridge, not bluetoothd */
            }
            if (u->hostCommands) --u->hostCommands;
        }
        if (r.kind == BSBT_RECORD_STATE_CHANGED && r.type == BSBT_STATE_RECOVERING &&
            r.status == (uint32_t)kIOReturnAborted && r.generation > u->generation) {
            u->reprobeOnOnline = u->connected;
            // Prepare can preempt a host Reset after its TX descriptor retired.
            wait_for_online(u);
        }
        if (own_reset_record(u, &r)) {
            if (u->stopping)
                return 0;
            continue;
        }
        if (r.generation < u->generation) {
            if (r.kind == BSBT_RECORD_PACKET) trace_packet(u, "drop-old-generation", r.type, r.data, r.length);
            continue;
        }
        if (retained_power_record(u, &r))
            continue;
        if (r.generation > u->generation)
            generation(u, r.generation);
        if (r.kind == BSBT_RECORD_STATE_CHANGED) {
            if (r.type != BSBT_STATE_ONLINE) {
                wait_for_online(u);
            } else if (u->reconnecting) {
                if (u->reprobeOnOnline) {
                    if (r.generation <= u->replacedGeneration)
                        continue;
                    u->reprobeOnOnline = 0;
                    u->replacementDeadline = 0;
                    int hostReset = u->parkedControl && now(u) < u->controlDeadline &&
                                    u->controlLength == 3 && le16(u->control) == 0x0c03 && !u->control[2];
                    int retryReset = u->interruptedResetDeadline && now(u) < u->interruptedResetDeadline;
                    if (!u->hostSeen || hostReset || retryReset) {
                        // A new host has no controller state. An existing
                        // host explicitly requesting Reset will initialize
                        // the radio after its real Reset completion.
                        if (retryReset) {
                            const uint8_t reset[] = {0x03, 0x0c, 0};
                            enqueue(u, &u->command, reset, sizeof(reset));
                        } else
                            u->interruptedResetDeadline = 0;
                        u->reconnecting = 0;
                        u->readyAt = now(u);
                        u->quietKnown = 0;
                        trace(u, "replacement firmware online on existing USB port");
                        continue;
                    }
                    // btintel_pcie_perform_pldr reprobes after the reset. An
                    // initialized host otherwise retains lost handles/settings.
                    wait_for_online(u);
                }
                u->reconnectAt = now(u) + BTUSB_RECONNECT_DELAY_MS;
            }
        } else if (r.kind == BSBT_RECORD_TX_COMPLETE) {
            if (r.token == u->flight) {
                u->flight = 0;
                if (u->flexControlPhase == 2 && r.token == u->flexControlToken) {
                    u->flexControlTx = 1;
                    if (r.status) flex_control_finish(u, BSBT_EXIT_TRANSPORT, "update TX failed; transport stopped");
                    else flex_control_completed(u);
                }
                if (u->randomPhase == 2 && r.token == u->randomToken)
                    u->randomTxDone = 1;
                if (u->randomPhase == 2 && u->randomTxDone && u->randomReplyDone)
                    u->randomPhase = 3;
                if (r.status) {
                    btusb_request_stop(u, BSBT_EXIT_TRANSPORT, "TX completion failure");
                    return 0;
                }
            }
        } else if (r.kind == BSBT_RECORD_PACKET && u->reconnecting) {
            trace_packet(u, "drop-reconnecting", r.type, r.data, r.length);
        } else if (r.kind == BSBT_RECORD_PACKET && !u->reconnecting) {
            if (r.type == BSBT_PACKET_EVENT) {
                const uint8_t *event = r.data;
                if (r.length == sizeof(u->localVersion) && event[0] == 0x0e && event[1] == 12 &&
                    le16(event + 3) == 0x1001 && !event[5]) {
                    memcpy(u->localVersion, event, sizeof(u->localVersion));
                    u->localVersion[2] = 0;
                }
                uint8_t features[14];
                if (r.length == sizeof(features)) {
                    memcpy(features, r.data, sizeof(features));
                    if (btusb_compat_le_features(features, sizeof(features))) {
                        trace(u, "HCI compat 0x2003 LE features %02x %02x -> %02x %02x (2M/Coded hidden)", r.data[6],
                              r.data[7], features[6], features[7]);
                        event = features;
                    }
                }
                controller_event_link(u, event, r.length);
                if (read_clock_reply(u, r.data, r.length, features))
                    event = features;
                controller_event_sco(u, event, r.length);
                if (u->flex) {
                    btusb_flex_controller_event(u->flex, event, r.length);
                    /* Invalidate at the disconnect record, not at a later tick:
                     * the controller may reuse this handle in the same drain. */
                    int discMatch = event[0] == 0x05 && r.length == 6 && !event[2] &&
                                    (le16(event + 3) & 0xfff) == (le16(u->flexDisconnect + 3) & 0xfff);
                    if ((u->flexDisconnectPhase == FLEX_DISCONNECT_HELD ||
                         u->flexDisconnectPhase == FLEX_DISCONNECT_READY) &&
                        (!btusb_flex_disconnect_current(u->flex, u->flexDisconnectGeneration) || discMatch)) {
                        flex_disconnect_clear(u, BTUSB_FLEX_DISCONNECT_CANCELLED,
                                              now(u) - u->flexDisconnectAt);
                    } else if (u->flexDisconnectPhase == FLEX_DISCONNECT_RESPONSE &&
                               (!btusb_flex_disconnect_current(u->flex, u->flexDisconnectGeneration) || discMatch)) {
                        u->flexDisconnectLinkLost = 1;
                    }
                    uint8_t check[17];
                    if ((u->flexControlPhase == 1 || u->flexControlPhase == 2) &&
                        !btusb_flex_latency_command(u->flex, check)) {
                        if (u->flexControlPhase == 1)
                            flex_control_finish(u, BSBT_EXIT_TRANSPORT, "update cancelled by disconnect; no HCI command sent");
                        else u->flexControlStatus = BSBT_EXIT_TRANSPORT;
                    }
                }
                /* This observer is const-only: pen discovery and reconnect
                 * telemetry cannot change the event bluetoothd receives. */
                btusb_pen_event(&u->pen, event, r.length);
                if (!enqueue(u, &u->event, event, r.length))
                    return 0;
            } else if (r.type == BSBT_PACKET_ACL) {
                int queued;
                if (u->flex && btusb_flex_acl_is_smp(r.data, r.length) && r.length <= 64) {
                    uint8_t smp[64];
                    memcpy(smp, r.data, r.length);
                    unsigned length = btusb_flex_controller_acl(u->flex, smp, r.length, sizeof(smp));
                    queued = enqueue(u, &u->aclIn, smp, length ? length : r.length);
                    btusb_smp_wipe(smp, sizeof(smp));
                } else {
                    if (u->flex)
                        btusb_flex_controller_data(u->flex, r.data, r.length);
                    queued = enqueue(u, &u->aclIn, r.data, r.length);
                }
                if (!queued)
                    return 0;
                ++u->aclRx;
            } else if (r.type == BSBT_PACKET_SCO && r.length >= 3) {
                if (u->retainedSuspend)
                    ++u->scoInDropped;
                else
                    sco_controller_packet(u, r.data, r.length);
            }
        }
    }
    services(u);
    u->inPending = i == 512 && !u->stopping;
    return u->inPending;
}
static void host_setup_watch(struct btusb *u, uint64_t t) {
    if (!u->o.service || !u->ready || u->reconnecting || u->retainedSuspend || u->hostSeen || u->hostRestarted || !u->ci.registry_busy ||
        !u->ci.restart_host_stack)
        return;
    if (u->ci.registry_busy(u->ci.ctx)) {
        u->quietKnown = 0;
        return;
    }
    if (!u->quietKnown) {
        u->quietKnown = 1;
        u->quietSince = t;
    }
    if (t - u->readyAt < BTUSB_HOST_SETUP_WAIT_MS || t - u->quietSince < BTUSB_HOST_SETUP_QUIET_MS)
        return;
    u->hostRestarted = 1;
    trace(u, "host setup: no HCI command from bluetoothd %llu ms after controller ready, registry quiet %llu ms; "
             "restarting bluetoothd (#793)", (unsigned long long)(t - u->readyAt), (unsigned long long)(t - u->quietSince));
    if (!u->ci.restart_host_stack(u->ci.ctx))
        trace(u, "host setup: bluetoothd restart failed");
}
void btusb_tick(struct btusb *u) {
    uint64_t t = now(u);
    if (u->stopping)
        return;
    if (u->io.interrupted && u->io.interrupted(u->io.ctx)) {
        btusb_request_stop(u, 0, "signal");
        return;
    }
    if (u->serviceRecovery)
        service_recovery_step(u);
    if (!u->o.service) {
        unsigned limit = u->o.maxSeconds ? u->o.maxSeconds : (u->o.dummy ? 120 : 600);
        if (limit > 1800)
            limit = 1800;
        if (u->o.dummy && limit > BTUSB_DUMMY_MAX_SECONDS)
            limit = BTUSB_DUMMY_MAX_SECONDS;
        if (t - u->began >= (uint64_t)limit * 1000) {
            btusb_request_stop(u, 0, "time limit");
            return;
        }
    }
    if (((u->randomPhase == 1 && !u->retainedSuspend) || u->randomPhase == 2) && t - u->randomAt >= BSBT_DEFAULT_TIMEOUT_MS) {
        btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "random address injection timeout");
        return;
    }
    if (u->resetPhase && t - u->resetAt >= BSBT_DEFAULT_RESET_TIMEOUT_MS) {
        btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "own Reset sequence timeout");
        return;
    }
    if ((u->flexDisconnectPhase == FLEX_DISCONNECT_RESPONSE ||
         (u->flexDisconnectPhase == FLEX_DISCONNECT_CREDITS && !u->retainedSuspend)) &&
        t - u->flexDisconnectResponseAt >= BSBT_DEFAULT_TIMEOUT_MS) {
        flex_disconnect_forget(u);
        btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "deferred Disconnect response timeout");
        return;
    }
    if (u->flexDisconnectPhase == FLEX_DISCONNECT_READY && !u->retainedSuspend &&
        t - u->flexDisconnectAt >= BTUSB_FLEX_DISCONNECT_HOLD_MS + BSBT_DEFAULT_TIMEOUT_MS) {
        flex_disconnect_forget(u);
        btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "deferred Disconnect submit timeout");
        return;
    }
    if (u->flight && !u->resetPhase && t - u->flightAt > BSBT_DEFAULT_TIMEOUT_MS) {
        btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "TX completion timeout");
        return;
    }
    if (u->submitStatusAt && t >= u->submitStatusAt) {
        // Admission can be refused without a state notification. An Online
        // read in the original generation permits retry of the refused TX. A
        // generation change is delivered in queue order by transport_ready.
        struct bsbt_status_view s;
        if (status(u, &s) && s.generation == u->generation && s.state == BSBT_STATE_ONLINE) {
            u->submitStatusAt = 0;
        } else
            u->submitStatusAt = t + BTUSB_RECONNECT_DELAY_MS;
    }
    if (u->reconnecting && u->reconnectAt && t >= u->reconnectAt && !u->device && u->powered) {
        u->reconnecting = 0;
        u->readyAt = t;
        u->hostSeen = u->quietKnown = u->hostRestarted = 0;
        link_port(u, 1);
    }
    if ((u->flexControlPhase == 1 || u->flexControlPhase == 2) &&
        t - u->flexControlAt >= BSBT_FLEX_CONTROL_TIMEOUT_MS) {
        int sent = u->flexControlPhase == 2;
        flex_control_finish(u, BSBT_EXIT_TIMEOUT, sent ? "update response timed out; transport stopped" : "update queue timed out; no HCI command sent");
        /* Once submitted, never release a late private status to bluetoothd.
         * End the binding instead; normal service recovery owns the next generation. */
        if (sent) btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "private update response timeout");
    }
    if (!u->o.notificationDriven || u->inPending ||
        (u->refusalDeadline && t >= u->refusalDeadline) || (u->parkedControl && t >= u->controlDeadline) ||
        (u->reprobeOnOnline && t >= u->replacementDeadline) || (u->wakeDeadline && u->command.count && t >= u->wakeDeadline))
        btusb_transport_ready(u);
    if ((u->refusalDeadline && now(u) >= u->refusalDeadline) ||
        (u->replacementDeadline && u->reprobeOnOnline && now(u) >= u->replacementDeadline) ||
        (u->wakeDeadline && u->command.count && now(u) >= u->wakeDeadline)) {
        btusb_request_stop(u, BSBT_EXIT_TIMEOUT, "controller admission or runtime wake timed out");
        return;
    }
    host_setup_watch(u, now(u));
    if (u->flex)
        btusb_flex_tick(u->flex, !u->bound || u->reconnecting || u->retainedSuspend || u->resetPhase || !u->connected);
    stats_line(u, 0);
    services(u);
}
unsigned btusb_tick_interval_ms(const struct btusb *u) {
    unsigned interval = u->alt && !u->stopping ? BTUSB_SCO_TICK_MS : BTUSB_TICK_MS;
    if (!u->stopping && u->flexDisconnectPhase == FLEX_DISCONNECT_HELD) {
        uint64_t elapsed = now(u) - u->flexDisconnectAt;
        unsigned remaining = elapsed < BTUSB_FLEX_DISCONNECT_HOLD_MS
                           ? (unsigned)(BTUSB_FLEX_DISCONNECT_HOLD_MS - elapsed) : 1;
        if (remaining < interval)
            interval = remaining;
    }
    return interval;
}
void btusb_command(struct btusb *u, const IOUSBHostCIMessage *m) {
    unsigned t = type(m),
             a = (m->data0 & IOUSBHostCICommandMessageData0DeviceAddress) >>
                 IOUSBHostCICommandMessageData0DeviceAddressPhase,
             ep = (m->data0 & IOUSBHostCICommandMessageData0EndpointAddress) >>
                  IOUSBHostCICommandMessageData0EndpointAddressPhase;
    IOUSBHostCIMessageStatus ok = IOUSBHostCIMessageStatusSuccess;
    int sent = 0;
    trace(u, "command %s address=%u endpoint=0x%02x", btusb_message_type_name(t), a, ep);
    if (t >= IOUSBHostCIMessageTypeControllerPowerOn && t <= IOUSBHostCIMessageTypeControllerFrameNumber) {
        if (!u->ci.controller_inspect(u->ci.ctx, m))
            goto bad;
        if (t == IOUSBHostCIMessageTypeControllerFrameNumber) {
            uint64_t f = 0, stamp = 0;
            u->ci.frame_now(u->ci.ctx, &f, &stamp);
            sent = u->ci.controller_respond_frame(u->ci.ctx, m, ok, f, stamp);
        } else
            sent = u->ci.controller_respond(u->ci.ctx, m, ok);
    } else if (t >= IOUSBHostCIMessageTypePortPowerOn && t <= IOUSBHostCIMessageTypePortStatus) {
        if ((m->data0 & IOUSBHostCICommandMessageData0RootPort) != 1 || !u->ci.port_inspect(u->ci.ctx, m))
            goto bad;
        if (t == IOUSBHostCIMessageTypePortPowerOn) {
            u->powered = 1;
            u->ci.port_set_powered(u->ci.ctx, 1, 1);
            if (!u->stopping && !u->reconnecting)
                link_port(u, 1);
        } else if (t == IOUSBHostCIMessageTypePortPowerOff) {
            link_port(u, 0);
            u->powered = 0;
            u->ci.port_set_powered(u->ci.ctx, 1, 0);
        } else if (t == IOUSBHostCIMessageTypePortReset || t == IOUSBHostCIMessageTypePortResume)
            u->ci.port_update_link(u->ci.ctx, 1, IOUSBHostCILinkStateU0, IOUSBHostCIDeviceSpeedFull, 0);
        else if (t == IOUSBHostCIMessageTypePortSuspend)
            u->ci.port_update_link(u->ci.ctx, 1, IOUSBHostCILinkStateU3, IOUSBHostCIDeviceSpeedFull, 0);
        else if (t == IOUSBHostCIMessageTypePortDisable)
            u->ci.port_update_link(u->ci.ctx, 1, IOUSBHostCILinkStateDisabled, IOUSBHostCIDeviceSpeedFull, 0);
        sent = u->ci.port_respond(u->ci.ctx, m, ok);
    } else if (t == IOUSBHostCIMessageTypeDeviceCreate) {
        if (u->device || u->stopping || (u->reconnecting && !u->reprobeOnOnline) ||
            (m->data0 & IOUSBHostCIDeviceCreateCommandData0RootPort) != 1 ||
            (m->data0 & IOUSBHostCIDeviceCreateCommandData0Route))
            goto bad;
        sent = u->ci.device_create(u->ci.ctx, m, ok, 1);
        if (sent)
            u->device = 1;
    } else if (t >= IOUSBHostCIMessageTypeDeviceDestroy && t <= IOUSBHostCIMessageTypeDeviceUpdate) {
        if (!u->device || a != (unsigned)u->device || !u->ci.device_inspect(u->ci.ctx, a, m))
            goto bad;
        sent = u->ci.device_respond(u->ci.ctx, a, m, ok);
        if (sent && t == IOUSBHostCIMessageTypeDeviceDestroy) {
            for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; i++)
                if (u->endpoints[i].used) {
                    u->ci.endpoint_release(u->ci.ctx, a, u->endpoints[i].ep);
                    u->endpoints[i].used = 0;
                }
            u->ci.device_release(u->ci.ctx, a);
            u->device = 0;
            u->config = u->alt = 0;
        }
    } else if (t == IOUSBHostCIMessageTypeEndpointCreate) {
        if (a != (unsigned)u->device || !u->device ||
            !(ep == 0 || (!u->o.dummy && (ep == 0x81 || ep == 0x82 || ep == 2 || ep == 0x83 || ep == 3))))
            goto bad;
        struct endpoint *freeSlot = NULL;
        for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; i++) {
            if (u->endpoints[i].used && u->endpoints[i].address == a && u->endpoints[i].ep == ep)
                goto bad;
            if (!u->endpoints[i].used)
                freeSlot = &u->endpoints[i];
        }
        if (!freeSlot)
            goto bad;
        sent = u->ci.endpoint_create(u->ci.ctx, m, ok);
        if (sent) {
            memset(freeSlot, 0, sizeof(*freeSlot));
            freeSlot->used = 1;
            freeSlot->address = a;
            freeSlot->ep = ep;
        }
    } else if (t >= IOUSBHostCIMessageTypeEndpointDestroy && t <= IOUSBHostCIMessageTypeEndpointSetNextTransfer &&
               t != IOUSBHostCIMessageTypeEndpoint_reserved_) {
        struct endpoint *e = NULL;
        for (unsigned i = 0; i < BTUSB_MAX_ENDPOINTS; i++)
            if (u->endpoints[i].used && u->endpoints[i].address == a && u->endpoints[i].ep == ep)
                e = &u->endpoints[i];
        if (!e || !u->ci.endpoint_inspect(u->ci.ctx, a, ep, m))
            goto bad;
        /* Every copied message has completed synchronously. A pending IN
         * owns no buffer; Pause preserves our NoResponse cursor without
         * fabricating a completion for bytes that have not arrived. */
        sent = u->ci.endpoint_respond(u->ci.ctx, a, ep, m, ok);
        if (sent && (t == IOUSBHostCIMessageTypeEndpointDestroy || t == IOUSBHostCIMessageTypeEndpointReset ||
                     t == IOUSBHostCIMessageTypeEndpointSetNextTransfer)) {
            if (ep == 0)
                u->parkedControl = 0;
            if (e->aclLoaded) {
                e->aclLoaded = 0;
                u->aclLength = 0;
            }
        }
        if (sent && t == IOUSBHostCIMessageTypeEndpointDestroy) {
            u->ci.endpoint_release(u->ci.ctx, a, ep);
            e->used = 0;
        }
        if (t == IOUSBHostCIMessageTypeEndpointReset || t == IOUSBHostCIMessageTypeEndpointSetNextTransfer) {
            e->cursor = NULL;
            e->unitMessages = 0;
            e->scheduledIso = NULL;
            e->shortPacket = 0;
            e->deferredError = IOUSBHostCIMessageStatusReserved;
        }
        if (t == IOUSBHostCIMessageTypeEndpointReset && ep == 0)
            u->halted[ep] = 0;
        if (t == IOUSBHostCIMessageTypeEndpointReset && ep == 0)
            u->controlKind = u->controlStall = u->controlActive = 0;
        if (t == IOUSBHostCIMessageTypeEndpointReset && ep == 2)
            u->aclLength = 0;
    } else
        goto bad;
    if (!sent)
        btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "state machine response failed");
    return;
bad:
    btusb_request_stop(u, BSBT_EXIT_PROTOCOL, "invalid controller command");
}
const char *btusb_message_type_name(unsigned t) {
    switch (t) {
#define NAME(n)                                                                                                        \
    case IOUSBHostCIMessageType##n:                                                                                    \
        return #n
        NAME(ControllerPowerOn);
        NAME(ControllerPowerOff);
        NAME(ControllerStart);
        NAME(ControllerPause);
        NAME(ControllerFrameNumber);
        NAME(PortPowerOn);
        NAME(PortPowerOff);
        NAME(PortResume);
        NAME(PortSuspend);
        NAME(PortReset);
        NAME(PortDisable);
        NAME(PortStatus);
        NAME(DeviceCreate);
        NAME(DeviceDestroy);
        NAME(DeviceStart);
        NAME(DevicePause);
        NAME(DeviceUpdate);
        NAME(EndpointCreate);
        NAME(EndpointDestroy);
        NAME(EndpointPause);
        NAME(EndpointUpdate);
        NAME(EndpointReset);
        NAME(EndpointSetNextTransfer);
        NAME(SetupTransfer);
        NAME(NormalTransfer);
        NAME(StatusTransfer);
        NAME(IsochronousTransfer);
        NAME(Link);
#undef NAME
    default:
        return "Unknown";
    }
}
