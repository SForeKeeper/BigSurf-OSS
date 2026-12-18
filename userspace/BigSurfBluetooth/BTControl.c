/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bigsurf-btctl: administrator client for the BigSurfBluetooth packet user
 * client (kexts/BigSurfBluetooth/UserClient.cpp, ABI 1).
 *
 * Kernel contract followed here (Controller.cpp, BigSurfBluetooth.cpp):
 *  - IOServiceOpen type 1 requires an administrator task.
 *  - Selector 0 (Status) and 3 (power) work on an unbound client. Closing an
 *    unbound client has no transport effect.
 *  - Selector 1 binds the single packet producer. Closing a bound client
 *    unbinds it, which fails the Online generation (kIOReturnAborted) and
 *    tears the controller down; `power on` restarts firmware afterwards.
 *  - Selector 2 submits SubmitHeader+packet for the current generation with a
 *    nonzero token greater than any earlier token of that generation.
 *    MaxInFlight is 1: this client never has more than one submission open.
 *  - The exact HCI_Reset packet 03 0c 00 takes the serialized reset path:
 *    StateChanged(Recovering,g), TXComplete(g,token), StateChanged(Online,g+1),
 *    Packet(g+1, the controller's actual Command Complete).
 *  - Ordinary commands: TXComplete reports DMA consumption only; the HCI
 *    response is the matching Command Complete/Status event. The kernel faults
 *    the generation 2 s after submission if none arrives.
 */
#include "BTControl.h"
#include "BTReports.h"
#include <IOKit/IOReturn.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define HCI_RESET 0x0c03u
#define HCI_READ_LOCAL_VERSION 0x1001u
#define HCI_HOST_NUM_COMPLETED 0x0c35u
#define INTEL_MANUFACTURER 0x0002u
/* Radio smoke-test opcodes (Linux include/net/bluetooth/hci.h). */
#define HCI_INQUIRY 0x0401u
#define HCI_INQUIRY_CANCEL 0x0402u
#define HCI_SET_EVENT_MASK 0x0c01u
#define HCI_WRITE_INQUIRY_MODE 0x0c45u
#define HCI_READ_BD_ADDR 0x1009u
#define HCI_LE_SET_EVENT_MASK 0x2001u
#define HCI_LE_SET_ADV_PARAM 0x2006u
#define HCI_LE_SET_ADV_DATA 0x2008u
#define HCI_LE_SET_ADV_ENABLE 0x200au
#define HCI_LE_SET_SCAN_PARAM 0x200bu
#define HCI_LE_SET_SCAN_ENABLE 0x200cu
#define HCI_LE_SET_EXT_ADV_PARAMS 0x2036u
#define HCI_LE_SET_EXT_ADV_DATA 0x2037u
#define HCI_LE_SET_EXT_ADV_ENABLE 0x2039u
#define HCI_LE_SET_EXT_SCAN_PARAMS 0x2041u
#define HCI_LE_SET_EXT_SCAN_ENABLE 0x2042u
#define HCI_ERROR_COMMAND_DISALLOWED 0x0cu

struct pending {
    int active, reset;
    uint16_t opcode;
    uint64_t token, txGeneration, startGeneration;
    int txDone, advanced, responded, commandStatus;
    uint8_t event[257];
    size_t eventSize;
};

struct session {
    const struct bsbt_io *io;
    FILE *out, *err;
    int opened, mapped, bound, verbose, dump;
    /* Radio windows: scan collects discovery events; armed means a disable
     * command is owed; window ends early on an interrupt or Inquiry Complete. */
    struct bsbt_scan *scan;
    int armed, window, interruptSeen, ignoreInterrupt, unanswered;
    uint16_t cleanupOpcode;
    uint8_t cleanupParams[8];
    size_t cleanupLength;
    const char *cleanupName;
    uint64_t generation, nextToken;
    uint32_t state;
    struct bsbt_status_view status;
    uint8_t record[BSBT_MAX_RECORD];
};

struct options {
    const char *command;
    unsigned timeoutMs;
    int timeoutGiven, vendor, verbose, all, registryOnly;
    uint16_t opcode;
    uint8_t params[255];
    size_t paramLength;
    unsigned seconds;
    int secondsGiven, powerOn, passive;
    char name[BSBT_ADV_NAME_MAX + 1];
    size_t nameLength;
};

const char *bsbt_ioreturn_name(bsbt_ioreturn result) {
    switch (result) {
    case kIOReturnSuccess: return "kIOReturnSuccess";
    case kIOReturnError: return "kIOReturnError";
    case kIOReturnNoMemory: return "kIOReturnNoMemory";
    case kIOReturnNoResources: return "kIOReturnNoResources";
    case kIOReturnNoDevice: return "kIOReturnNoDevice";
    case kIOReturnNotPrivileged: return "kIOReturnNotPrivileged";
    case kIOReturnBadArgument: return "kIOReturnBadArgument";
    case kIOReturnExclusiveAccess: return "kIOReturnExclusiveAccess";
    case kIOReturnUnsupported: return "kIOReturnUnsupported";
    case kIOReturnIOError: return "kIOReturnIOError";
    case kIOReturnNotOpen: return "kIOReturnNotOpen";
    case kIOReturnBusy: return "kIOReturnBusy";
    case kIOReturnTimeout: return "kIOReturnTimeout";
    case kIOReturnOffline: return "kIOReturnOffline";
    case kIOReturnNotReady: return "kIOReturnNotReady";
    case kIOReturnNoSpace: return "kIOReturnNoSpace";
    case kIOReturnAborted: return "kIOReturnAborted";
    case kIOReturnNotFound: return "kIOReturnNotFound";
    case kIOReturnBadMessageID: return "kIOReturnBadMessageID";
    default: return "IOReturn";
    }
}

const char *bsbt_hci_version_name(uint8_t version) {
    static const char *const names[] = {"1.0b", "1.1", "1.2", "2.0+EDR", "2.1+EDR", "3.0+HS", "4.0", "4.1",
                                        "4.2", "5.0", "5.1", "5.2", "5.3", "5.4", "6.0", "6.1"};
    return version < sizeof(names) / sizeof(names[0]) ? names[version] : "unknown";
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Hex digit pairs, optionally separated by ':' between bytes. Appends. */
int bsbt_parse_hex_bytes(const char *text, uint8_t *out, size_t capacity, size_t *length) {
    if (!text || !out || !length || !*text) return -1;
    size_t n = *length;
    const char *p = text;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    if (!*p) return -1;
    while (*p) {
        const int hi = hexval(p[0]);
        const int lo = hi < 0 ? -1 : hexval(p[1]);
        if (hi < 0 || lo < 0) return -1;
        if (n >= capacity) return -1;
        out[n++] = (uint8_t)(hi << 4 | lo);
        p += 2;
        if (*p == ':') {
            ++p;
            if (!*p) return -1;
        }
    }
    *length = n;
    return 0;
}

static int parse_unsigned(const char *text, unsigned minimum, unsigned maximum, unsigned *value) {
    if (!text || !*text || *text == '-' || *text == '+') return -1;
    char *end = NULL;
    const unsigned long parsed = strtoul(text, &end, 10);
    if (!end || *end || parsed < minimum || parsed > maximum) return -1;
    *value = (unsigned)parsed;
    return 0;
}

static int parse_opcode(const char *text, uint16_t *opcode) {
    if (!text) return -1;
    const char *p = text;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    size_t digits = strlen(p);
    if (!digits || digits > 4) return -1;
    unsigned value = 0;
    for (; *p; ++p) {
        const int v = hexval(*p);
        if (v < 0) return -1;
        value = value << 4 | (unsigned)v;
    }
    *opcode = (uint16_t)value;
    return 0;
}

static void hexdump(FILE *out, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; ++i) fprintf(out, "%02x", data[i]);
}

static void usage(FILE *out) {
    fputs("Usage: bigsurf-btctl <command> [options]   (root only)\n"
          "  status [--all] [--registry-only]   registry properties + unbound Status (no binding)\n"
          "  reset [--timeout-ms N]             bind, HCI_Reset (0x0c03), wait for Command Complete\n"
          "  version [--timeout-ms N]           bind, HCI_Read_Local_Version_Information (0x1001)\n"
          "  accept [--timeout-ms N]            bind once: reset, then version (#64 acceptance)\n"
          "  cmd <opcode> [hex params...] [--vendor] [--timeout-ms N]\n"
          "                                     bind, one raw HCI command, wait for its response\n"
          "  events <seconds>                   bind and dump every record for 1..600 s\n"
          "  le-scan [--seconds N] [--passive]  bind, reset, LE scan 1..30 s (default 10), list peers\n"
          "  inquiry [--seconds N]              bind, reset, BR/EDR General Inquiry 1..30 s (default 10)\n"
          "  le-advertise [--seconds N] [--name NAME]\n"
          "                                     bind, reset, print BD_ADDR, ADV_NONCONN_IND 1..60 s\n"
          "                                     (default 20, name 1..26 printable ASCII, default BigSurf-BT)\n"
          "  power on|off                       unbound transport power request (selector 3)\n"
          "  flex-status                         passive connected/encrypted-bonded predicates\n"
          "  flex-latency 0|4                    daemon policy + one current Flex link update\n"
          "  flex-honor-peer-params on|off       daemon policy for accepted peer requests\n"
          "Options: -v/--verbose prints every queue record. Timeouts: 2500..30000 ms.\n"
          "Closing a bound client ends the transport generation (kernel ABI): the controller\n"
          "is torn down and `power on` reloads firmware.\n", out);
}

static int parse_options(int argc, char **argv, struct options *o, FILE *err) {
    memset(o, 0, sizeof(*o));
    if (argc < 2) return -1;
    o->command = argv[1];
    const char *c = o->command;
    const int scanCmd = !strcmp(c, "le-scan"), inquiryCmd = !strcmp(c, "inquiry"), advCmd = !strcmp(c, "le-advertise");
    const int radio = scanCmd || inquiryCmd || advCmd;
    if (strcmp(c, "status") && strcmp(c, "reset") && strcmp(c, "version") && strcmp(c, "accept") &&
        strcmp(c, "cmd") && strcmp(c, "events") && strcmp(c, "power") && !radio) {
        fprintf(err, "unknown command: %s\n", c);
        return -1;
    }
    int positional = 0;
    for (int i = 2; i < argc; ++i) {
        const char *a = argv[i];
        if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) { o->verbose = 1; continue; }
        if (!strcmp(a, "--timeout-ms")) {
            if (!strcmp(c, "status") || !strcmp(c, "events") || !strcmp(c, "power") || o->timeoutGiven || i + 1 >= argc ||
                parse_unsigned(argv[++i], BSBT_MIN_TIMEOUT_MS, BSBT_MAX_TIMEOUT_MS, &o->timeoutMs)) {
                fprintf(err, "--timeout-ms needs %u..%u (kernel response deadline is %u ms)\n",
                        BSBT_MIN_TIMEOUT_MS, BSBT_MAX_TIMEOUT_MS, BSBT_KERNEL_COMMAND_DEADLINE_MS);
                return -1;
            }
            o->timeoutGiven = 1;
            continue;
        }
        if (!strcmp(a, "--vendor") && !strcmp(c, "cmd")) { o->vendor = 1; continue; }
        if (!strcmp(a, "--seconds") && radio) {
            const unsigned maximum = scanCmd ? BSBT_LE_SCAN_MAX_SECONDS : inquiryCmd ? BSBT_INQUIRY_MAX_SECONDS
                                                                          : BSBT_ADVERTISE_MAX_SECONDS;
            if (o->secondsGiven || i + 1 >= argc || parse_unsigned(argv[++i], 1, maximum, &o->seconds)) {
                fprintf(err, "%s --seconds needs 1..%u\n", c, maximum);
                return -1;
            }
            o->secondsGiven = 1;
            continue;
        }
        if (!strcmp(a, "--passive") && scanCmd) { o->passive = 1; continue; }
        if (!strcmp(a, "--name") && advCmd) {
            const char *name = i + 1 < argc ? argv[++i] : NULL;
            size_t n = name ? strlen(name) : 0;
            int printable = n > 0;
            for (size_t k = 0; k < n; ++k) printable &= name[k] >= 0x20 && name[k] < 0x7f;
            if (o->nameLength || !printable || n > BSBT_ADV_NAME_MAX) {
                fprintf(err, "--name needs 1..%u printable ASCII characters (31-byte advertising data)\n", BSBT_ADV_NAME_MAX);
                return -1;
            }
            memcpy(o->name, name, n + 1);
            o->nameLength = n;
            continue;
        }
        if (!strcmp(a, "--all") && !strcmp(c, "status")) { o->all = 1; continue; }
        if (!strcmp(a, "--registry-only") && !strcmp(c, "status")) { o->registryOnly = 1; continue; }
        if (a[0] == '-' && a[1] == '-') { fprintf(err, "unknown option: %s\n", a); return -1; }
        if (!strcmp(c, "cmd")) {
            if (!positional) {
                if (parse_opcode(a, &o->opcode)) { fprintf(err, "invalid opcode: %s\n", a); return -1; }
            } else if (bsbt_parse_hex_bytes(a, o->params, sizeof(o->params), &o->paramLength)) {
                fprintf(err, "invalid or too long hex parameters (max 255 bytes): %s\n", a);
                return -1;
            }
            ++positional;
            continue;
        }
        if (!strcmp(c, "events") && !positional) {
            if (parse_unsigned(a, 1, BSBT_MAX_EVENT_SECONDS, &o->seconds)) {
                fprintf(err, "events needs 1..%u seconds\n", BSBT_MAX_EVENT_SECONDS);
                return -1;
            }
            ++positional;
            continue;
        }
        if (!strcmp(c, "power") && !positional && (!strcmp(a, "on") || !strcmp(a, "off"))) {
            o->powerOn = !strcmp(a, "on");
            ++positional;
            continue;
        }
        fprintf(err, "unexpected argument: %s\n", a);
        return -1;
    }
    if (!strcmp(c, "cmd")) {
        if (!positional) { fputs("cmd needs an opcode\n", err); return -1; }
        const uint16_t op = o->opcode;
        if (!op) { fputs("opcode 0x0000 (NOP) is not a command\n", err); return -1; }
        if (op == HCI_RESET && o->paramLength) { fputs("HCI_Reset takes no parameters\n", err); return -1; }
        if (op == HCI_HOST_NUM_COMPLETED) {
            fputs("0x0c35 has no Command Complete; the kernel would fault its 2 s deadline\n", err);
            return -1;
        }
        if (op == 0xfc01 || op == 0xfc09 || op == 0xfc0e) {
            fputs("Intel reset/secure-send/boot-parameter commands bypass the transport lifecycle; refused\n", err);
            return -1;
        }
        if ((op >> 10) == 0x3f && !o->vendor) { fputs("vendor (OGF 0x3f) commands need --vendor\n", err); return -1; }
    }
    if (!strcmp(c, "events") && !positional) { fputs("events needs a duration in seconds\n", err); return -1; }
    if (!strcmp(c, "power") && !positional) { fputs("power needs on or off\n", err); return -1; }
    if (radio && !o->secondsGiven)
        o->seconds = scanCmd ? BSBT_LE_SCAN_DEFAULT_SECONDS : inquiryCmd ? BSBT_INQUIRY_DEFAULT_SECONDS
                                                             : BSBT_ADVERTISE_DEFAULT_SECONDS;
    if (advCmd && !o->nameLength) {
        memcpy(o->name, BSBT_ADV_DEFAULT_NAME, sizeof(BSBT_ADV_DEFAULT_NAME));
        o->nameLength = sizeof(BSBT_ADV_DEFAULT_NAME) - 1;
    }
    if (!o->timeoutGiven)
        o->timeoutMs = (!strcmp(c, "reset") || !strcmp(c, "accept") || (!strcmp(c, "cmd") && o->opcode == HCI_RESET))
                           ? BSBT_DEFAULT_RESET_TIMEOUT_MS : BSBT_DEFAULT_TIMEOUT_MS;
    return 0;
}

/* ---- session ---- */

static void session_close(struct session *s) {
    if (!s->opened) return;
    const int wasBound = s->bound;
    s->io->close(s->io->ctx);
    s->opened = s->mapped = s->bound = 0;
    if (wasBound)
        fputs("closed: kernel unbound the producer; healthy controller firmware remains online\n", s->out);
}

static int read_status(struct session *s, struct bsbt_status_view *view) {
    uint8_t bytes[BSBT_STATUS_SIZE];
    size_t size = sizeof(bytes);
    const bsbt_ioreturn r = s->io->call(s->io->ctx, BSBT_SELECTOR_STATUS, NULL, 0, bytes, &size);
    if (r != kIOReturnSuccess) {
        fprintf(s->err, "status selector: %s (0x%08x)\n", bsbt_ioreturn_name(r), (unsigned)r);
        return BSBT_EXIT_TRANSPORT;
    }
    const int d = size == sizeof(bytes) ? bsbt_decode_status(bytes, size, view) : BSBT_ABI_SHORT;
    if (d != BSBT_ABI_OK) {
        fprintf(s->err, "status reply rejected: %s (size %zu)\n", bsbt_abi_error(d), size);
        return BSBT_EXIT_PROTOCOL;
    }
    return BSBT_EXIT_OK;
}

static void print_status(struct session *s, const struct bsbt_status_view *v) {
    fprintf(s->out, "client.abi=%u client.state=%s client.generation=%" PRIu64 " client.writableSlots=%u "
            "client.commandCredits=%u client.nativeAdapterBound=%u client.lastError=0x%08x\n",
            v->abiVersion, bsbt_state_name(v->state), v->generation, v->writableSlots, v->commandCredits,
            v->nativeAdapterBound, v->lastError);
}

static void print_record(struct session *s, const struct bsbt_record_view *r) {
    FILE *out = s->out;
    if (r->kind == BSBT_RECORD_PACKET) {
        static const char *const types[] = {"?", "command", "acl", "sco", "event", "iso"};
        fprintf(out, "record kind=packet gen=%" PRIu64 " type=%s len=%u data=", r->generation,
                r->type <= 5 ? types[r->type] : "?", r->length);
        hexdump(out, r->data, r->length);
        fputc('\n', out);
    } else if (r->kind == BSBT_RECORD_TX_COMPLETE) {
        fprintf(out, "record kind=tx-complete gen=%" PRIu64 " token=%" PRIu64 " status=0x%08x\n",
                r->generation, r->token, r->status);
    } else {
        fprintf(out, "record kind=state gen=%" PRIu64 " state=%s lastError=0x%08x\n", r->generation,
                bsbt_state_name(r->type), r->status);
    }
}

static int pending_done(const struct pending *p) {
    return p && p->active && p->txDone && p->responded && (!p->reset || p->advanced);
}

static int handle_state(struct session *s, struct pending *p, const struct bsbt_record_view *r) {
    const uint32_t st = r->type;
    const uint64_t g = r->generation;
    if (st != BSBT_STATE_ONLINE && st != BSBT_STATE_RECOVERING) {
        fprintf(s->err, "transport left Online: state=%s generation=%" PRIu64 " lastError=%s (0x%08x)\n",
                bsbt_state_name(st), g, bsbt_ioreturn_name((bsbt_ioreturn)r->status), r->status);
        s->state = st;
        return BSBT_EXIT_TRANSPORT;
    }
    if (g < s->generation) {
        fprintf(s->err, "generation went backwards: %" PRIu64 " < %" PRIu64 "\n", g, s->generation);
        return BSBT_EXIT_PROTOCOL;
    }
    if (p && p->active && p->reset) {
        if (g == s->generation && (st == BSBT_STATE_RECOVERING || st == BSBT_STATE_ONLINE)) {
            if (st == BSBT_STATE_ONLINE && !p->advanced && g == p->startGeneration && s->state == BSBT_STATE_RECOVERING) {
                fputs("reset: transport returned Online without advancing its generation\n", s->err);
                return BSBT_EXIT_PROTOCOL;
            }
            s->state = st;
            return BSBT_EXIT_OK;
        }
        if (g == s->generation + 1 && st == BSBT_STATE_ONLINE && !p->advanced && p->txDone) {
            s->generation = g;
            s->state = st;
            p->advanced = 1;
            return BSBT_EXIT_OK;
        }
        fprintf(s->err, "reset: unexpected state record %s generation %" PRIu64 " (current %" PRIu64 ", tx %s)\n",
                bsbt_state_name(st), g, s->generation, p->txDone ? "done" : "pending");
        return BSBT_EXIT_PROTOCOL;
    }
    if (st != BSBT_STATE_ONLINE) {
        fprintf(s->err, "transport entered %s without a reset from this client\n", bsbt_state_name(st));
        return BSBT_EXIT_PROTOCOL;
    }
    if (g != s->generation) {
        fprintf(s->err, "transport generation changed %" PRIu64 " -> %" PRIu64 " (restart/D0); submission lost\n",
                s->generation, g);
        return BSBT_EXIT_TRANSPORT;
    }
    s->state = st;
    return BSBT_EXIT_OK;
}

static int handle_event(struct session *s, struct pending *p, const struct bsbt_record_view *r) {
    const uint8_t *e = r->data;
    const uint8_t code = e[0], plen = e[1];
    if (s->scan) {
        const int parsed = bsbt_scan_event(s->scan, e, r->length);
        if (parsed < 0) {
            fprintf(s->err, "malformed discovery event 0x%02x (len %u): ", code, r->length);
            hexdump(s->err, e, r->length);
            fputc('\n', s->err);
        }
        if (parsed) {
            if (s->scan->inquiryComplete && s->window) s->window = 2; /* the inquiry window is over */
            return BSBT_EXIT_OK;
        }
    }
    if (code == 0x0e) {
        if (plen < 3) { fputs("Command Complete shorter than its fixed fields\n", s->err); return BSBT_EXIT_PROTOCOL; }
        const uint16_t op = (uint16_t)(e[3] | e[4] << 8);
        if (p && p->active && !p->responded && op == p->opcode) {
            memcpy(p->event, e, r->length);
            p->eventSize = r->length;
            p->responded = 1;
            p->commandStatus = 0;
        } else if (op && s->verbose) {
            fprintf(s->out, "note: Command Complete for opcode 0x%04x not pending here; ignored\n", op);
        }
        return BSBT_EXIT_OK;
    }
    if (code == 0x0f) {
        if (plen != 4) { fputs("Command Status must have exactly 4 parameter bytes\n", s->err); return BSBT_EXIT_PROTOCOL; }
        const uint16_t op = (uint16_t)(e[4] | e[5] << 8);
        if (p && p->active && !p->responded && op == p->opcode) {
            if (p->reset) { fputs("reset: Command Status instead of Command Complete\n", s->err); return BSBT_EXIT_PROTOCOL; }
            memcpy(p->event, e, r->length);
            p->eventSize = r->length;
            p->responded = 1;
            p->commandStatus = 1;
        } else if (op && s->verbose) {
            fprintf(s->out, "note: Command Status for opcode 0x%04x not pending here; ignored\n", op);
        }
        return BSBT_EXIT_OK;
    }
    if (s->verbose && !s->dump) fprintf(s->out, "note: event 0x%02x ignored\n", code);
    return BSBT_EXIT_OK;
}

static int handle_record(struct session *s, struct pending *p, size_t size) {
    struct bsbt_record_view r;
    const int d = bsbt_decode_record(s->record, size, &r);
    if (d != BSBT_ABI_OK) {
        fprintf(s->err, "queue record rejected: %s (size %zu)\n", bsbt_abi_error(d), size);
        return BSBT_EXIT_PROTOCOL;
    }
    if (s->verbose || s->dump) print_record(s, &r);
    switch (r.kind) {
    case BSBT_RECORD_STATE_CHANGED:
        return handle_state(s, p, &r);
    case BSBT_RECORD_TX_COMPLETE:
        if (!p || !p->active || p->txDone || r.token != p->token || r.generation != p->txGeneration) {
            fprintf(s->err, "unexpected TX completion token %" PRIu64 " generation %" PRIu64 "\n", r.token, r.generation);
            return BSBT_EXIT_PROTOCOL;
        }
        if (r.status != (uint32_t)kIOReturnSuccess) {
            fprintf(s->err, "TX completion failed: %s (0x%08x)\n", bsbt_ioreturn_name((bsbt_ioreturn)r.status), r.status);
            return BSBT_EXIT_TRANSPORT;
        }
        p->txDone = 1;
        return BSBT_EXIT_OK;
    default:
        if (r.generation != s->generation) {
            fprintf(s->err, "packet from generation %" PRIu64 ", current %" PRIu64 "\n", r.generation, s->generation);
            return BSBT_EXIT_PROTOCOL;
        }
        if (r.type == BSBT_PACKET_EVENT) return handle_event(s, p, &r);
        if (s->verbose && !s->dump) fprintf(s->out, "note: unsolicited data packet type %u ignored\n", r.type);
        return BSBT_EXIT_OK;
    }
}

/* Drains and validates records until done, deadline, interruption or error. */
static int pump(struct session *s, struct pending *p, uint64_t deadline) {
    const struct bsbt_io *io = s->io;
    for (;;) {
        for (;;) {
            uint32_t size = (uint32_t)sizeof(s->record);
            const int got = io->dequeue(io->ctx, s->record, &size);
            if (got < 0) { fputs("shared queue dequeue failed\n", s->err); return BSBT_EXIT_TRANSPORT; }
            if (!got) break;
            if (size > sizeof(s->record)) { fputs("queue record larger than the ABI maximum\n", s->err); return BSBT_EXIT_PROTOCOL; }
            const int rc = handle_record(s, p, size);
            if (rc) return rc;
            if (pending_done(p) || s->window == 2) return BSBT_EXIT_OK;
        }
        if (io->interrupted(io->ctx) && !s->ignoreInterrupt) {
            if (!s->armed) { fputs("interrupted\n", s->err); return BSBT_EXIT_TRANSPORT; }
            /* The radio is (or may be) on: finish the exchange in progress, end
             * the window, and let the caller send the disable command. */
            if (!s->interruptSeen) fputs("interrupted: disabling the radio before closing\n", s->err);
            s->interruptSeen = 1;
            if (s->window) return BSBT_EXIT_OK;
        }
        const uint64_t now = io->now_ms(io->ctx);
        if (now >= deadline) {
            if (!p || !p->active) return BSBT_EXIT_OK;
            fprintf(s->err, "timeout waiting for opcode 0x%04x (tx %s, response %s%s)\n", p->opcode,
                    p->txDone ? "done" : "pending", p->responded ? "received" : "missing",
                    p->reset ? (p->advanced ? ", generation advanced" : ", generation not advanced") : "");
            return BSBT_EXIT_TIMEOUT;
        }
        const uint64_t left = deadline - now;
        io->wait(io->ctx, left < BSBT_WAIT_SLICE_MS ? (unsigned)left : BSBT_WAIT_SLICE_MS);
    }
}

static int session_open(struct session *s, int bind) {
    const struct bsbt_io *io = s->io;
    const bsbt_ioreturn r = io->open(io->ctx, BSBT_ABI_VERSION);
    if (r != kIOReturnSuccess) {
        fprintf(s->err, "open %s user client type %u: %s (0x%08x)\n", BSBT_SERVICE_CLASS, BSBT_ABI_VERSION,
                bsbt_ioreturn_name(r), (unsigned)r);
        return BSBT_EXIT_TRANSPORT;
    }
    s->opened = 1;
    if (bind) {
        /* Map the queue and register its port before binding, so no record is missed. */
        const bsbt_ioreturn m = io->map_queue(io->ctx);
        if (m != kIOReturnSuccess) {
            fprintf(s->err, "map shared queue: %s (0x%08x)\n", bsbt_ioreturn_name(m), (unsigned)m);
            return BSBT_EXIT_TRANSPORT;
        }
        s->mapped = 1;
    }
    int rc = read_status(s, &s->status);
    if (rc) return rc;
    s->generation = s->status.generation;
    s->state = s->status.state;
    if (!bind) return BSBT_EXIT_OK;
    if (s->status.nativeAdapterBound) { fputs("the native adapter owns the transport; refusing to bind\n", s->err); return BSBT_EXIT_TRANSPORT; }
    for (unsigned attempt = 0;; ++attempt) {
        if (s->status.state != BSBT_STATE_ONLINE) {
            fprintf(s->err, "transport is %s, not Online (lastError 0x%08x); try `power on` and `status`\n",
                    bsbt_state_name(s->status.state), s->status.lastError);
            return BSBT_EXIT_TRANSPORT;
        }
        const bsbt_ioreturn b = io->call(io->ctx, BSBT_SELECTOR_BIND, NULL, 0, NULL, NULL);
        if (b == kIOReturnSuccess) break;
        if (b != kIOReturnBusy || attempt + 1 >= BSBT_BIND_ATTEMPTS) {
            fprintf(s->err, "bind: %s (0x%08x)%s\n", bsbt_ioreturn_name(b), (unsigned)b,
                    b == kIOReturnExclusiveAccess ? ": another producer is bound" : "");
            return BSBT_EXIT_TRANSPORT;
        }
        io->wait(io->ctx, 100);
        if ((rc = read_status(s, &s->status))) return rc;
    }
    s->bound = 1;
    if ((rc = read_status(s, &s->status))) return rc;
    if (s->status.generation < s->generation) { fputs("generation went backwards across bind\n", s->err); return BSBT_EXIT_PROTOCOL; }
    s->generation = s->status.generation;
    s->state = s->status.state;
    if (s->state != BSBT_STATE_ONLINE) { fprintf(s->err, "transport became %s at bind\n", bsbt_state_name(s->state)); return BSBT_EXIT_TRANSPORT; }
    fprintf(s->out, "bound generation=%" PRIu64 " commandCredits=%u writableSlots=%u\n", s->generation,
            s->status.commandCredits, s->status.writableSlots);
    /* Consume the StateChanged published by bind. */
    return pump(s, NULL, io->now_ms(io->ctx));
}

static int submit(struct session *s, struct pending *p, const uint8_t *packet, size_t length) {
    const struct bsbt_io *io = s->io;
    uint8_t buffer[BSBT_MAX_SUBMIT];
    for (unsigned attempt = 0; attempt < BSBT_SUBMIT_ATTEMPTS; ++attempt) {
        if (s->nextToken == UINT64_MAX) { fputs("token space exhausted\n", s->err); return BSBT_EXIT_TRANSPORT; }
        const uint64_t token = ++s->nextToken; /* strictly increasing, also across retries */
        size_t written = 0;
        const int e = bsbt_encode_submit(buffer, sizeof(buffer), &written, BSBT_PACKET_COMMAND, s->generation, token, packet, length);
        if (e != BSBT_ABI_OK) { fprintf(s->err, "encode: %s\n", bsbt_abi_error(e)); return BSBT_EXIT_USAGE; }
        const bsbt_ioreturn r = io->call(io->ctx, BSBT_SELECTOR_SUBMIT, buffer, written, NULL, NULL);
        if (r == kIOReturnSuccess) {
            p->active = 1;
            p->token = token;
            p->txGeneration = s->generation;
            p->startGeneration = s->generation;
            if (s->verbose) fprintf(s->out, "submitted opcode=0x%04x token=%" PRIu64 " generation=%" PRIu64 "\n",
                                    p->opcode, token, s->generation);
            return BSBT_EXIT_OK;
        }
        if (r != kIOReturnBusy && r != kIOReturnNoResources && r != kIOReturnNotReady) {
            fprintf(s->err, "submit opcode 0x%04x: %s (0x%08x)%s\n", p->opcode, bsbt_ioreturn_name(r), (unsigned)r,
                    r == kIOReturnAborted ? ": stale generation" : "");
            return BSBT_EXIT_TRANSPORT;
        }
        /* Busy: power transition or (reset) outstanding work/zero credits.
         * NoResources: no slot/credit yet. Keep draining real events meanwhile. */
        const int rc = pump(s, NULL, io->now_ms(io->ctx) + BSBT_RETRY_DELAY_MS);
        if (rc) return rc;
    }
    fprintf(s->err, "submit opcode 0x%04x: still busy after %u attempts\n", p->opcode, BSBT_SUBMIT_ATTEMPTS);
    return BSBT_EXIT_TRANSPORT;
}

static int run_command(struct session *s, uint16_t opcode, const uint8_t *params, size_t plen, unsigned timeoutMs,
                       struct pending *p) {
    uint8_t packet[3 + 255];
    if (plen > 255) return BSBT_EXIT_USAGE;
    packet[0] = (uint8_t)(opcode & 0xff);
    packet[1] = (uint8_t)(opcode >> 8);
    packet[2] = (uint8_t)plen;
    if (plen) memcpy(packet + 3, params, plen);
    memset(p, 0, sizeof(*p));
    p->opcode = opcode;
    p->reset = opcode == HCI_RESET && plen == 0; /* exact 03 0c 00: kernel reset path */
    const uint64_t start = s->io->now_ms(s->io->ctx);
    int rc = submit(s, p, packet, plen + 3);
    if (!rc) rc = pump(s, p, start + timeoutMs);
    /* A submitted command without its response still holds the controller's
     * credit and the kernel's MaxInFlight slot: nothing may follow it. */
    s->unanswered = p->active && !pending_done(p);
    p->active = 0; /* one command at a time: never reused */
    return rc;
}

static int check_reset(struct session *s, const struct pending *p) {
    const uint8_t *e = p->event;
    if (p->commandStatus || p->eventSize != 6 || e[0] != 0x0e || e[1] != 4) {
        fputs("HCI_Reset reply must be a 6-byte Command Complete\n", s->err);
        return BSBT_EXIT_PROTOCOL;
    }
    fprintf(s->out, "hci_reset status=0x%02x ncmd=%u generation=%" PRIu64 "->%" PRIu64 " event=", e[5], e[2],
            p->startGeneration, s->generation);
    hexdump(s->out, e, p->eventSize);
    fputc('\n', s->out);
    return e[5] ? BSBT_EXIT_HCI : BSBT_EXIT_OK;
}

static int check_version(struct session *s, const struct pending *p) {
    const uint8_t *e = p->event;
    /* Core spec Vol 4 Part E 7.4.1: status, HCI ver, HCI rev(2), LMP ver, mfr(2), LMP subver(2). */
    if (p->commandStatus || e[0] != 0x0e) { fputs("Read_Local_Version reply is not Command Complete\n", s->err); return BSBT_EXIT_PROTOCOL; }
    if (p->eventSize == 6 && e[1] == 4 && e[5]) { /* failure may carry only the status */
        fprintf(s->out, "read_local_version status=0x%02x\n", e[5]);
        return BSBT_EXIT_HCI;
    }
    if (p->eventSize != 14 || e[1] != 12) {
        fprintf(s->err, "Read_Local_Version Command Complete must be 14 bytes, got %zu\n", p->eventSize);
        return BSBT_EXIT_PROTOCOL;
    }
    const uint8_t status = e[5], hci = e[6], lmp = e[9];
    const uint16_t revision = (uint16_t)(e[7] | e[8] << 8), manufacturer = (uint16_t)(e[10] | e[11] << 8),
                   subversion = (uint16_t)(e[12] | e[13] << 8);
    fprintf(s->out, "read_local_version status=0x%02x hci_version=0x%02x (%s) hci_revision=0x%04x "
            "lmp_version=0x%02x (%s) manufacturer=0x%04x%s lmp_subversion=0x%04x event=", status, hci,
            bsbt_hci_version_name(hci), revision, lmp, bsbt_hci_version_name(lmp), manufacturer,
            manufacturer == INTEL_MANUFACTURER ? " (Intel)" : "", subversion);
    hexdump(s->out, e, p->eventSize);
    fputc('\n', s->out);
    if (status) return BSBT_EXIT_HCI;
    if (manufacturer != INTEL_MANUFACTURER) {
        fprintf(s->err, "manufacturer 0x%04x is not Intel (0x0002)\n", manufacturer);
        return BSBT_EXIT_HCI;
    }
    return BSBT_EXIT_OK;
}

static int check_generic(struct session *s, const struct pending *p) {
    const uint8_t *e = p->event;
    uint8_t status = 0;
    if (p->commandStatus) {
        status = e[2];
        fprintf(s->out, "command_status opcode=0x%04x status=0x%02x ncmd=%u event=", p->opcode, status, e[3]);
    } else {
        status = p->eventSize > 5 ? e[5] : 0;
        fprintf(s->out, "command_complete opcode=0x%04x ncmd=%u", p->opcode, e[2]);
        if (p->eventSize > 5) fprintf(s->out, " status=0x%02x", status);
        fputs(" return=", s->out);
        if (p->eventSize > 6) hexdump(s->out, e + 6, p->eventSize - 6);
        fputs(" event=", s->out);
    }
    hexdump(s->out, e, p->eventSize);
    fputc('\n', s->out);
    return status ? BSBT_EXIT_HCI : BSBT_EXIT_OK;
}

static int print_final_status(struct session *s) {
    struct bsbt_status_view v;
    const int rc = read_status(s, &v);
    if (!rc) print_status(s, &v);
    return rc;
}

/* ---- radio smoke tests ----
 * Each runs on one binding: HCI Reset first (the generation advances), then
 * the commands below one at a time, a bounded radio window, and the disable
 * command. Once the enable command has been submitted, a disable command is
 * owed ("armed"): window failures, malformed reports and interrupts still send
 * it, unless an earlier command is unanswered (MaxInFlight and the
 * controller's credit forbid a second command; closing tears the controller
 * down anyway) or the transport left Online.
 */

uint8_t bsbt_inquiry_length(unsigned seconds) {
    unsigned length = (seconds * 100u + 64u) / 128u; /* 1.28 s units, rounded */
    if (length < 1) length = 1;
    if (length > 0x30) length = 0x30;               /* Core spec maximum, 61.44 s */
    return (uint8_t)length;
}

static const char *hci_status_name(uint8_t status) {
    switch (status) {
    case 0x00: return "success";
    case 0x01: return "Unknown HCI Command";
    case 0x03: return "Hardware Failure";
    case 0x07: return "Memory Capacity Exceeded";
    case 0x0c: return "Command Disallowed";
    case 0x11: return "Unsupported Feature or Parameter Value";
    case 0x12: return "Invalid HCI Command Parameters";
    default: return "HCI error";
    }
}

static int hci_failed(struct session *s, const char *name, uint8_t status) {
    fprintf(s->err, "%s failed: HCI status 0x%02x (%s)\n", name, status, hci_status_name(status));
    return BSBT_EXIT_HCI;
}

/* One command defined to return Command Complete with status + retLength
 * bytes. A failure may carry only the status, or come as Command Status. */
static int hci_complete(struct session *s, const struct options *o, const char *name, uint16_t opcode,
                        const uint8_t *params, size_t plen, size_t retLength, uint8_t *status, uint8_t *ret) {
    struct pending p;
    const int rc = run_command(s, opcode, params, plen, o->timeoutMs, &p);
    if (rc) return rc;
    const uint8_t *e = p.event;
    if (p.commandStatus) {
        *status = e[2];
        fprintf(s->out, "%s opcode=0x%04x command_status status=0x%02x (%s)\n", name, opcode, e[2], hci_status_name(e[2]));
        if (!e[2]) {
            fprintf(s->err, "%s: Command Status success where Command Complete is defined\n", name);
            return BSBT_EXIT_PROTOCOL;
        }
        return BSBT_EXIT_OK;
    }
    if (p.eventSize < 6) { fprintf(s->err, "%s: Command Complete without a status byte\n", name); return BSBT_EXIT_PROTOCOL; }
    *status = e[5];
    if (!e[5] && p.eventSize != 6 + retLength) {
        fprintf(s->err, "%s: Command Complete must be %zu bytes, got %zu\n", name, 6 + retLength, p.eventSize);
        return BSBT_EXIT_PROTOCOL;
    }
    fprintf(s->out, "%s opcode=0x%04x status=0x%02x (%s)", name, opcode, e[5], hci_status_name(e[5]));
    if (s->verbose) { fputs(" event=", s->out); hexdump(s->out, e, p.eventSize); }
    fputc('\n', s->out);
    if (!e[5] && retLength) memcpy(ret, e + 6, retLength);
    return BSBT_EXIT_OK;
}

static int hci_ok(struct session *s, const struct options *o, const char *name, uint16_t opcode, const uint8_t *params,
                  size_t plen, size_t retLength, uint8_t *ret) {
    uint8_t status = 0;
    const int rc = hci_complete(s, o, name, opcode, params, plen, retLength, &status, ret);
    return rc ? rc : status ? hci_failed(s, name, status) : BSBT_EXIT_OK;
}

static void arm(struct session *s, const char *name, uint16_t opcode, const uint8_t *params, size_t length) {
    s->armed = 1;
    s->cleanupName = name;
    s->cleanupOpcode = opcode;
    s->cleanupLength = length;
    if (length) memcpy(s->cleanupParams, params, length);
}

/* Sends the owed disable command; the first failure stays the result. */
static int cleanup(struct session *s, const struct options *o, int rc) {
    if (!s->armed) return rc;
    s->armed = 0;
    if (s->unanswered || s->state != BSBT_STATE_ONLINE) {
        fprintf(s->err, "cleanup: %s not sent (%s); pending controller work keeps its kernel deadlines after close\n",
                s->cleanupName, s->unanswered ? "an earlier command is unanswered" : "transport is not Online");
        return rc;
    }
    s->ignoreInterrupt = 1;
    const int crc = hci_ok(s, o, s->cleanupName, s->cleanupOpcode, s->cleanupParams, s->cleanupLength, 0, NULL);
    s->ignoreInterrupt = 0;
    if (crc) fprintf(s->err, "cleanup: %s failed\n", s->cleanupName);
    return rc ? rc : crc;
}

static int radio_window(struct session *s, uint64_t ms) {
    if (s->interruptSeen) return BSBT_EXIT_OK;
    s->window = 1;
    const int rc = pump(s, NULL, s->io->now_ms(s->io->ctx) + ms);
    s->window = 0;
    return rc;
}

/* HCI Reset, then Set Event Mask as Linux hci_set_event_mask_sync builds it for
 * a dual-mode controller: the base mask ff ff fb ff, Flow Specification
 * Complete and Inquiry Result with RSSI (byte 4: 0x03), Extended Inquiry
 * Result (byte 5: 0x40) and LE Meta (byte 7: 0x20). The reset default
 * (0x00001fffffffffff) has neither Extended Inquiry Result nor LE Meta. */
static int radio_prologue(struct session *s, const struct options *o) {
    struct pending p;
    int rc = run_command(s, HCI_RESET, NULL, 0, o->timeoutGiven ? o->timeoutMs : BSBT_DEFAULT_RESET_TIMEOUT_MS, &p);
    if (!rc) rc = check_reset(s, &p);
    static const uint8_t mask[8] = {0xff, 0xff, 0xfb, 0xff, 0x03, 0x40, 0x00, 0x20};
    if (!rc) rc = hci_ok(s, o, "set_event_mask", HCI_SET_EVENT_MASK, mask, sizeof(mask), 0, NULL);
    return rc;
}

static void print_name(FILE *out, const uint8_t *name, size_t length) {
    fputc('"', out);
    for (size_t i = 0; i < length; ++i) {
        if (name[i] >= 0x20 && name[i] < 0x7f && name[i] != '"' && name[i] != '\\') fputc(name[i], out);
        else fprintf(out, "\\x%02x", name[i]);
    }
    fputc('"', out);
}

static void print_peers(struct session *s, const struct bsbt_scan *scan) {
    for (unsigned i = 0; i < scan->count; ++i) {
        const struct bsbt_peer *p = &scan->peers[i];
        char addr[18];
        bsbt_format_addr(p->addr, addr);
        if (p->kind == BSBT_PEER_LE) fprintf(s->out, "le_peer addr=%s type=%s", addr, bsbt_le_addr_type_name(p->addrType));
        else fprintf(s->out, "bredr_peer addr=%s", addr);
        if (p->hasRssi) fprintf(s->out, " rssi=%d", p->rssi);
        else fputs(" rssi=n/a", s->out);
        fprintf(s->out, " reports=%u", p->reports);
        if (p->legacyTypes) {
            fputs(" adv=", s->out);
            int first = 1;
            for (unsigned t = 0; t < 16; ++t)
                if (p->legacyTypes & (1u << t)) {
                    fprintf(s->out, "%s%s", first ? "" : ",", bsbt_legacy_adv_type_name(t));
                    first = 0;
                }
        }
        if (p->extTypes) fprintf(s->out, " ext_event_type=0x%02x", p->extTypes);
        if (p->hasClass) fprintf(s->out, " class=0x%06x", p->classOfDevice);
        if (p->hasName) {
            fputs(" name=", s->out);
            print_name(s->out, p->name, p->nameLength);
            fprintf(s->out, " name_type=%s", p->nameComplete ? "complete" : "shortened");
        }
        fputc('\n', s->out);
    }
}

static int discovery_result(struct session *s, const struct bsbt_scan *scan, int rc) {
    print_peers(s, scan);
    if (!rc && scan->malformed) {
        fprintf(s->err, "%u malformed discovery event(s) from the controller\n", scan->malformed);
        rc = BSBT_EXIT_PROTOCOL;
    }
    if (!rc && s->interruptSeen) rc = BSBT_EXIT_TRANSPORT;
    return rc;
}

/* Linux hci_le_set_scan_param_sync / hci_le_set_scan_enable_sync; extended
 * forms from hci_le_set_ext_scan_param_sync / hci_le_set_ext_scan_enable_sync. */
static int command_le_scan(struct session *s, const struct options *o) {
    static struct bsbt_scan scan;
    memset(&scan, 0, sizeof(scan));
    s->scan = &scan;
    int rc = radio_prologue(s, o);
    /* LE Set Event Mask: the reset default 0x1f (bit 1 LE Advertising Report)
     * plus LE Extended Advertising Report (bit 12), as hci_le_set_event_mask_sync
     * adds it for extended scanning. */
    static const uint8_t leMask[8] = {0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    if (!rc) rc = hci_ok(s, o, "le_set_event_mask", HCI_LE_SET_EVENT_MASK, leMask, sizeof(leMask), 0, NULL);
    const uint8_t type = o->passive ? 0x00 : 0x01;
    int extended = 0;
    uint8_t status = 0;
    if (!rc) { /* interval = window = 0x0010 (10 ms), public own address, accept all */
        const uint8_t params[7] = {type, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00};
        rc = hci_complete(s, o, "le_set_scan_parameters", HCI_LE_SET_SCAN_PARAM, params, sizeof(params), 0, &status, NULL);
        if (!rc && status == HCI_ERROR_COMMAND_DISALLOWED) {
            extended = 1;
            fputs("legacy scanning disallowed; using the extended scanning commands\n", s->out);
        } else if (!rc && status) {
            rc = hci_failed(s, "le_set_scan_parameters", status);
        }
    }
    if (!rc && extended) { /* public, accept all, 1M PHY: type, interval, window */
        const uint8_t params[8] = {0x00, 0x00, 0x01, type, 0x10, 0x00, 0x10, 0x00};
        rc = hci_ok(s, o, "le_set_extended_scan_parameters", HCI_LE_SET_EXT_SCAN_PARAMS, params, sizeof(params), 0, NULL);
    }
    if (!rc) {
        static const uint8_t on[2] = {0x01, 0x01}, off[2] = {0x00, 0x00};          /* enable, filter duplicates */
        static const uint8_t extOn[6] = {0x01, 0x01, 0, 0, 0, 0}, extOff[6] = {0}; /* + duration 0, period 0 */
        const char *name = extended ? "le_set_extended_scan_enable" : "le_set_scan_enable";
        const uint16_t opcode = extended ? HCI_LE_SET_EXT_SCAN_ENABLE : HCI_LE_SET_SCAN_ENABLE;
        arm(s, name, opcode, extended ? extOff : off, extended ? sizeof(extOff) : sizeof(off));
        rc = hci_complete(s, o, name, opcode, extended ? extOn : on, extended ? sizeof(extOn) : sizeof(on), 0, &status, NULL);
        if (!rc && status) { s->armed = 0; rc = hci_failed(s, name, status); }
    }
    if (!rc) {
        fprintf(s->out, "scanning %s for %u s (%s commands, filter duplicates)\n", o->passive ? "passive" : "active",
                o->seconds, extended ? "extended" : "legacy");
        rc = radio_window(s, (uint64_t)o->seconds * 1000u);
    }
    rc = cleanup(s, o, rc);
    rc = discovery_result(s, &scan, rc);
    fprintf(s->out, "le-scan peers=%u reports=%u legacy_reports=%u extended_reports=%u malformed=%u dropped_peers=%u "
            "commands=%s scan_type=%s\n", scan.count, scan.reports, scan.legacyReports, scan.extReports, scan.malformed,
            scan.droppedPeers, extended ? "extended" : "legacy", o->passive ? "passive" : "active");
    s->scan = NULL;
    return rc;
}

/* Linux hci_write_inquiry_mode_sync (mode 2 with EIR support), hci_inquiry_sync
 * (GIAC 0x9e8b33, Inquiry_Length, unlimited responses) and the Inquiry Cancel
 * of hci_stop_discovery_sync. */
static int command_inquiry(struct session *s, const struct options *o) {
    static struct bsbt_scan scan;
    memset(&scan, 0, sizeof(scan));
    s->scan = &scan;
    int rc = radio_prologue(s, o);
    const uint8_t mode = 0x02;
    if (!rc) rc = hci_ok(s, o, "write_inquiry_mode", HCI_WRITE_INQUIRY_MODE, &mode, 1, 0, NULL);
    const uint8_t length = bsbt_inquiry_length(o->seconds);
    const unsigned inquiryMs = length * 1280u;
    if (!rc) {
        const uint8_t params[5] = {0x33, 0x8b, 0x9e, length, 0x00};
        struct pending p;
        arm(s, "inquiry_cancel", HCI_INQUIRY_CANCEL, NULL, 0);
        rc = run_command(s, HCI_INQUIRY, params, sizeof(params), o->timeoutMs, &p);
        if (!rc && !p.commandStatus) {
            fputs("inquiry: Command Complete where Command Status is defined\n", s->err);
            rc = BSBT_EXIT_PROTOCOL;
        } else if (!rc) {
            fprintf(s->out, "inquiry opcode=0x0401 command_status status=0x%02x (%s) lap=0x9e8b33 length=%u (%u ms)\n",
                    p.event[2], hci_status_name(p.event[2]), length, inquiryMs);
            if (p.event[2]) { s->armed = 0; rc = hci_failed(s, "inquiry", p.event[2]); }
        }
    }
    if (!rc) {
        if (!scan.inquiryComplete) rc = radio_window(s, (uint64_t)inquiryMs + BSBT_INQUIRY_MARGIN_MS);
        if (!rc && scan.inquiryComplete) {
            s->armed = 0; /* the controller ended the inquiry itself */
            fprintf(s->out, "inquiry_complete status=0x%02x (%s)\n", scan.inquiryStatus, hci_status_name(scan.inquiryStatus));
            if (scan.inquiryStatus) rc = hci_failed(s, "inquiry_complete", scan.inquiryStatus);
        } else if (!rc && !s->interruptSeen) {
            fprintf(s->err, "no Inquiry Complete within %u ms\n", inquiryMs + BSBT_INQUIRY_MARGIN_MS);
            rc = BSBT_EXIT_TIMEOUT;
        }
    }
    rc = cleanup(s, o, rc);
    rc = discovery_result(s, &scan, rc);
    fprintf(s->out, "inquiry peers=%u reports=%u malformed=%u dropped_peers=%u length=%u\n", scan.count, scan.reports,
            scan.malformed, scan.droppedPeers, length);
    s->scan = NULL;
    return rc;
}

/* Linux hci_read_bd_addr_sync, then legacy advertising as hci_enable_advertising_sync
 * and hci_set_adv_data_sync send it, or the extended forms of
 * hci_setup_ext_adv_instance_sync / hci_set_ext_adv_data_sync /
 * hci_enable_ext_advertising_sync when legacy commands are disallowed. */
static int command_le_advertise(struct session *s, const struct options *o) {
    int rc = radio_prologue(s, o);
    uint8_t addr[6] = {0};
    char text[18];
    if (!rc) rc = hci_ok(s, o, "read_bd_addr", HCI_READ_BD_ADDR, NULL, 0, sizeof(addr), addr);
    bsbt_format_addr(addr, text);
    if (!rc) {
        fprintf(s->out, "bd_addr=%s\n", text);
        static const uint8_t zero[6] = {0};
        if (!memcmp(addr, zero, 6)) fputs("warning: the controller reports BD_ADDR 00:00:00:00:00:00\n", s->out);
    }
    /* Flags: LE General Discoverable | BR/EDR Not Supported; Complete Local Name. */
    uint8_t ad[BSBT_LEGACY_ADV_MAX];
    size_t adLength = 0;
    ad[adLength++] = 0x02; ad[adLength++] = 0x01; ad[adLength++] = 0x06;
    ad[adLength++] = (uint8_t)(o->nameLength + 1); ad[adLength++] = 0x09;
    memcpy(ad + adLength, o->name, o->nameLength);
    adLength += o->nameLength;
    int extended = 0;
    uint8_t status = 0;
    if (!rc) { /* 100..150 ms, ADV_NONCONN_IND, public, no peer, channels 37-39, no filter */
        const uint8_t params[15] = {0xa0, 0x00, 0xf0, 0x00, 0x03, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0x07, 0x00};
        rc = hci_complete(s, o, "le_set_advertising_parameters", HCI_LE_SET_ADV_PARAM, params, sizeof(params), 0, &status, NULL);
        if (!rc && status == HCI_ERROR_COMMAND_DISALLOWED) {
            extended = 1;
            fputs("legacy advertising disallowed; using the extended advertising commands\n", s->out);
        } else if (!rc && status) {
            rc = hci_failed(s, "le_set_advertising_parameters", status);
        }
    }
    if (!rc && !extended) {
        uint8_t data[1 + BSBT_LEGACY_ADV_MAX] = {0};
        data[0] = (uint8_t)adLength;
        memcpy(data + 1, ad, adLength);
        rc = hci_ok(s, o, "le_set_advertising_data", HCI_LE_SET_ADV_DATA, data, sizeof(data), 0, NULL);
    }
    if (!rc && extended) {
        /* Set 0, legacy ADV_NONCONN_IND PDU (properties 0x0010), 100..150 ms,
         * channels 37-39, public, no peer, no filter, no TX power preference
         * (0x7f), 1M/1M PHY, SID 0, no scan request notifications. */
        const uint8_t params[25] = {0x00, 0x10, 0x00, 0xa0, 0x00, 0x00, 0xf0, 0x00, 0x00, 0x07, 0x00, 0x00, 0, 0, 0,
                                    0, 0, 0, 0x00, 0x7f, 0x01, 0x00, 0x01, 0x00, 0x00};
        uint8_t txPower = 0;
        rc = hci_ok(s, o, "le_set_extended_advertising_parameters", HCI_LE_SET_EXT_ADV_PARAMS, params, sizeof(params),
                    1, &txPower);
        if (!rc) fprintf(s->out, "selected_tx_power=%d dBm\n", (int8_t)txPower);
        uint8_t data[4 + BSBT_LEGACY_ADV_MAX];
        data[0] = 0x00; data[1] = 0x03; data[2] = 0x01; data[3] = (uint8_t)adLength; /* set 0, complete, no fragmenting */
        memcpy(data + 4, ad, adLength);
        if (!rc) rc = hci_ok(s, o, "le_set_extended_advertising_data", HCI_LE_SET_EXT_ADV_DATA, data, 4 + adLength, 0, NULL);
    }
    if (!rc) {
        static const uint8_t on[1] = {0x01}, off[1] = {0x00};
        static const uint8_t extOn[6] = {0x01, 0x01, 0x00, 0, 0, 0}, extOff[6] = {0x00, 0x01, 0x00, 0, 0, 0};
        const char *name = extended ? "le_set_extended_advertising_enable" : "le_set_advertising_enable";
        const uint16_t opcode = extended ? HCI_LE_SET_EXT_ADV_ENABLE : HCI_LE_SET_ADV_ENABLE;
        arm(s, name, opcode, extended ? extOff : off, extended ? sizeof(extOff) : sizeof(off));
        rc = hci_complete(s, o, name, opcode, extended ? extOn : on, extended ? sizeof(extOn) : sizeof(on), 0, &status, NULL);
        if (!rc && status) { s->armed = 0; rc = hci_failed(s, name, status); }
    }
    if (!rc) {
        fprintf(s->out, "advertising name=");
        print_name(s->out, (const uint8_t *)o->name, o->nameLength);
        fprintf(s->out, " addr=%s pdu=adv_nonconn_ind interval=100-150ms commands=%s for %u s\n", text,
                extended ? "extended" : "legacy", o->seconds);
        rc = radio_window(s, (uint64_t)o->seconds * 1000u);
    }
    rc = cleanup(s, o, rc);
    if (!rc && s->interruptSeen) rc = BSBT_EXIT_TRANSPORT;
    if (!rc) fprintf(s->out, "le-advertise ok addr=%s seconds=%u\n", text, o->seconds);
    return rc;
}

static int command_radio(struct session *s, const struct options *o) {
    int rc = session_open(s, 1);
    if (!rc) {
        if (!strcmp(o->command, "le-scan")) rc = command_le_scan(s, o);
        else if (!strcmp(o->command, "inquiry")) rc = command_inquiry(s, o);
        else rc = command_le_advertise(s, o);
    }
    if (!rc) rc = print_final_status(s);
    session_close(s);
    return rc;
}

/* ---- status ---- */

static const char *const statusKeys[] = {
    "LastStage", "RuntimeState", "Generation", "RuntimeLastError", "PacketABIVersion", "FirmwareRunning",
    "FirmwareStartAttempts", "FirmwarePowerState", "IMLBootComplete", "OperationalBootComplete", "FirmwareUploaded",
    "DDCApplied", "DSBRSource", "InterruptSourceIndex", "InterruptCount", "TXCompletionCount", "RXCompletionCount",
    "LastTXCompletion", "OutOfRangeTXCompletionCount", "LastOutOfRangeTXCompletion", "LastInterruptBootStage",
    "ResetBusMasterQuiesced", "DMAAllocatedBytes", "DBGCBufferCount", "DBGCBufferSize", "DBGCFragmentSize",
    "TransportFault", "DMAQuarantinedUntilReboot", "TeardownResetAttempted", "TeardownResetComplete",
    "TeardownHardwareAccessAllowed", "BusMasterDisableAttempted", "BusMasterDisableVerified", "BusMasterWasEnabled",
    "FirmwareStateAfterTeardown", "TimedOutOpcode", "FailedOpcode", "HCIStatus", "UnexpectedTXCompletion",
    "ReadVersionEvent", "FirmwareStartSuppressed", "AttemptInterruptCount", "AttemptTXCompletionCount",
    "AttemptRXCompletionCount", "TransportFailReason", "TransportFailOpcode", "TransportFailEvent", "LastRXEvent",
    "SecureSendResultEvent", "IgnoredSecureSendResults", "UnmatchedCommandCompleteCount",
    "UnmatchedCommandCompleteOpcode", "FirmwareFailImage", "FirmwareFailPhase", "FirmwareSecureSendsCompleted",
    "FirmwareSecureSendsPlanned", "FirmwareFailFragmentType", "FirmwareFailImageOffset", "FirmwareFailChunkLength",
    "FirstFailLastStage", "FirstFailStartAttempt", "FirstFailTransportFault", "FirstFailTransportFailReason",
    "FirstFailTransportFailOpcode", "FirstFailTransportFailEvent", "FirstFailLastRXEvent",
    "FirstFailSecureSendResultEvent", "FirstFailTimedOutOpcode", "FirstFailFailedOpcode", "FirstFailHCIStatus",
    "FirstFailAttemptInterruptCount", "FirstFailAttemptTXCompletionCount", "FirstFailAttemptRXCompletionCount",
    "FirstFailLastTXCompletion", "FirstFailLastInterruptBootStage", "FirstFailFirmwareFailImage",
    "FirstFailFirmwareFailPhase", "FirstFailFirmwareSecureSendsCompleted", "FirstFailFirmwareSecureSendsPlanned",
    "FirstFailFirmwareFailFragmentType", "FirstFailFirmwareFailImageOffset", "FirstFailFirmwareFailChunkLength",
    "ColdResumeFirmwareReload", "RetainedSuspendCount", "RetainedResumeCount",
    "PowerTransitionTarget", "PowerTransitionAttempts", "PowerTransitionBootStage", "NativeAdapterBound",
    "NativeAdapterStatus", "DesktopBluetoothReady"};

static void print_prop(FILE *out, const struct bsbt_prop *p) {
    fprintf(out, "%s=", p->name);
    switch (p->kind) {
    case BSBT_PROP_BOOL: fputs(p->number ? "true" : "false", out); break;
    case BSBT_PROP_NUMBER: fprintf(out, "%" PRIu64 " (0x%" PRIx64 ")", p->number, p->number); break;
    case BSBT_PROP_STRING: fprintf(out, "\"%s\"", p->string); break;
    case BSBT_PROP_DATA: {
        const size_t shown = p->dataLength < BSBT_PROP_DATA_MAX ? p->dataLength : BSBT_PROP_DATA_MAX;
        fprintf(out, "<%zu bytes> ", p->dataLength);
        hexdump(out, p->data, shown);
        if (shown < p->dataLength) fputs("...", out);
        break;
    }
    default: fputs("<unsupported type>", out); break;
    }
    fputc('\n', out);
}

static int command_status(struct session *s, const struct options *o) {
    const struct bsbt_io *io = s->io;
    static struct bsbt_prop props[BSBT_PROP_MAX];
    size_t count = 0;
    if (io->class_present(io->ctx, BSBT_DIAGNOSTIC_CLASS))
        fputs("WARNING: BE201Bluetooth diagnostic service is present; it must never run with the runtime\n", s->out);
    const size_t keyCount = sizeof(statusKeys) / sizeof(statusKeys[0]);
    if (io->read_properties(io->ctx, o->all ? NULL : statusKeys, o->all ? 0 : keyCount, props, BSBT_PROP_MAX, &count)) {
        fprintf(s->err, "%s service not found or ambiguous (is bigsurfbt=1 set and the kext loaded?)\n", BSBT_SERVICE_CLASS);
        return BSBT_EXIT_TRANSPORT;
    }
    fprintf(s->out, "service=%s properties=%zu\n", BSBT_SERVICE_CLASS, count);
    for (size_t k = 0; k < keyCount; ++k) {
        size_t i = 0;
        while (i < count && strcmp(props[i].name, statusKeys[k])) ++i;
        if (i < count) print_prop(s->out, &props[i]);
        else fprintf(s->out, "%s=<absent>\n", statusKeys[k]);
    }
    if (o->all) {
        fputs("-- all properties --\n", s->out);
        for (size_t i = 0; i < count; ++i) print_prop(s->out, &props[i]);
    }
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(props[i].name, "RuntimeState") && props[i].kind == BSBT_PROP_NUMBER)
            fprintf(s->out, "RuntimeStateName=%s\n", bsbt_state_name((uint32_t)props[i].number));
    if (o->registryOnly) return BSBT_EXIT_OK;
    /* Unbound open: selector 0 only; closing an unbound client does not touch the transport. */
    int rc = session_open(s, 0);
    if (!rc) print_status(s, &s->status);
    session_close(s);
    return rc;
}

static int command_power(struct session *s, const struct options *o) {
    int rc = session_open(s, 0);
    if (!rc) {
        const uint32_t on = o->powerOn ? 1u : 0u;
        const bsbt_ioreturn r = s->io->call(s->io->ctx, BSBT_SELECTOR_POWER, &on, sizeof(on), NULL, NULL);
        if (r != kIOReturnSuccess) {
            fprintf(s->err, "power %s: %s (0x%08x)\n", on ? "on" : "off", bsbt_ioreturn_name(r), (unsigned)r);
            rc = BSBT_EXIT_TRANSPORT;
        } else {
            fprintf(s->out, "power %s requested (asynchronous; check `status`)\n", on ? "on" : "off");
        }
    }
    session_close(s);
    return rc;
}

static int command_bound(struct session *s, const struct options *o) {
    struct pending p;
    int rc = session_open(s, 1);
    const char *c = o->command;
    if (!rc && !strcmp(c, "events")) {
        s->dump = 1;
        fprintf(s->out, "dumping records for %u s\n", o->seconds);
        rc = pump(s, NULL, s->io->now_ms(s->io->ctx) + (uint64_t)o->seconds * 1000u);
    } else if (!rc && (!strcmp(c, "reset") || !strcmp(c, "accept") || (!strcmp(c, "cmd") && o->opcode == HCI_RESET))) {
        rc = run_command(s, HCI_RESET, NULL, 0, o->timeoutMs, &p);
        if (!rc) rc = check_reset(s, &p);
    }
    if (!rc && (!strcmp(c, "version") || !strcmp(c, "accept"))) {
        rc = run_command(s, HCI_READ_LOCAL_VERSION, NULL, 0, o->timeoutMs, &p);
        if (!rc) rc = check_version(s, &p);
    } else if (!rc && !strcmp(c, "cmd") && o->opcode != HCI_RESET) {
        rc = run_command(s, o->opcode, o->params, o->paramLength, o->timeoutMs, &p);
        if (!rc) rc = check_generic(s, &p);
    }
    if (!rc) rc = print_final_status(s);
    if (!rc && !strcmp(c, "accept")) fputs("accept hci_reset=ok read_local_version=ok manufacturer=intel\n", s->out);
    session_close(s);
    return rc;
}

int bsbt_main(const struct bsbt_io *io, int argc, char **argv, FILE *out, FILE *err) {
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) { usage(out); return BSBT_EXIT_OK; }
    if (argc >= 2 && (!strcmp(argv[1], "flex-status") || !strcmp(argv[1], "flex-latency") ||
                      !strcmp(argv[1], "flex-honor-peer-params"))) {
        unsigned operation = !strcmp(argv[1], "flex-status") ? BSBT_FLEX_CONTROL_STATUS
                             : !strcmp(argv[1], "flex-latency") ? BSBT_FLEX_CONTROL_LATENCY
                                                                : BSBT_FLEX_CONTROL_HONOR_PEER;
        unsigned value = 0;
        if ((operation == BSBT_FLEX_CONTROL_STATUS && argc != 2) ||
            (operation == BSBT_FLEX_CONTROL_LATENCY &&
             (argc != 3 || (strcmp(argv[2], "0") && strcmp(argv[2], "4")))) ||
            (operation == BSBT_FLEX_CONTROL_HONOR_PEER &&
             (argc != 3 || (strcmp(argv[2], "on") && strcmp(argv[2], "off")))) ) {
            usage(err); return BSBT_EXIT_USAGE;
        }
        if (operation == BSBT_FLEX_CONTROL_LATENCY)
            value = (unsigned)(argv[2][0] - '0');
        else if (operation == BSBT_FLEX_CONTROL_HONOR_PEER)
            value = !strcmp(argv[2], "on");
        if (!io || io->euid(io->ctx) != 0) { fputs("bigsurf-btctl must run as root\n", err); return BSBT_EXIT_NOT_ROOT; }
        char reply[BSBT_FLEX_CONTROL_REPLY] = {0};
        int rc = io->flex_control ? io->flex_control(io->ctx, operation, value, reply, sizeof(reply)) : BSBT_EXIT_TRANSPORT;
        fprintf(rc ? err : out, "%s\n", reply[0] ? reply : "Flex daemon control unavailable; no policy changed");
        return rc;
    }
    struct options o;
    if (parse_options(argc, argv, &o, err)) { usage(err); return BSBT_EXIT_USAGE; }
    if (!io || io->euid(io->ctx) != 0) { fputs("bigsurf-btctl must run as root\n", err); return BSBT_EXIT_NOT_ROOT; }
    static struct session s;
    memset(&s, 0, sizeof(s));
    s.io = io;
    s.out = out;
    s.err = err;
    s.verbose = o.verbose;
    int rc;
    if (!strcmp(o.command, "status")) rc = command_status(&s, &o);
    else if (!strcmp(o.command, "power")) rc = command_power(&s, &o);
    else if (!strcmp(o.command, "le-scan") || !strcmp(o.command, "inquiry") || !strcmp(o.command, "le-advertise"))
        rc = command_radio(&s, &o);
    else rc = command_bound(&s, &o);
    session_close(&s); /* every path: never leave the client open or bound */
    fflush(out);
    return rc;
}
