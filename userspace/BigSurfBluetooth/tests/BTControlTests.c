/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host tests for bigsurf-btctl: the production core (BTControl.c) and ABI
 * bridge (BTAbiBridge.cpp, which includes the kernel RuntimeCore.hpp) with the
 * IOKit boundary replaced by a scripted model of UserClient.cpp/Controller.cpp.
 *
 * The model writes and reads the wire structures with literal byte offsets,
 * independently of the bridge, so a layout mistake in the bridge cannot be
 * hidden by sharing the same code on both sides.
 */
#include "BTControl.h"
#include "BTReports.h"
#include <IOKit/IOReturn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
static void check(int ok, const char *label) {
    ++checks;
    if (!ok) { fprintf(stderr, "FAIL %s\n", label); exit(1); }
}

static void put32(uint8_t *b, size_t o, uint32_t v) { for (int i = 0; i < 4; ++i) b[o + i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *b, size_t o, uint64_t v) { for (int i = 0; i < 8; ++i) b[o + i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *b, size_t o) { uint32_t v = 0; for (int i = 3; i >= 0; --i) v = v << 8 | b[o + i]; return v; }
static uint64_t get64(const uint8_t *b, size_t o) { uint64_t v = 0; for (int i = 7; i >= 0; --i) v = v << 8 | b[o + i]; return v; }

#define QUEUE 128
struct entry { uint8_t bytes[BSBT_MAX_RECORD + 16]; uint32_t size; uint64_t readyAt; int completes; };
struct submission { uint64_t generation, token; uint16_t opcode; uint8_t packet[258]; size_t length; };

enum responder {
    R_NORMAL, R_SILENT, R_WRONG_MANUFACTURER, R_SHORT_VERSION, R_LONG_VERSION, R_OTHER_OPCODE_FIRST, R_HCI_ERROR,
    R_TX_WRONG_TOKEN, R_TX_ERROR, R_FAIL_STATE, R_STALE_EVENT, R_RESET_NO_TX, R_COMMAND_STATUS, R_BAD_ABI,
    R_BAD_RESERVED, R_BAD_LENGTH, R_INBOUND_COMMAND, R_EVENT_FRAMING, R_CS_BAD_LENGTH, R_RESET_OLD_GEN_EVENT,
    R_RESET_NO_ADVANCE, R_GENERATION_JUMP, R_RESPONSE_BEFORE_TX, R_DELAYED, R_VERSION_STATUS_ONLY,
    R_RESET_COMMAND_STATUS, R_TX_STATUS_NOT_ZERO_TOKEN
};

struct fake {
    unsigned euid;
    int opens, closes, binds, maps, statusCalls, powerCalls, submitCalls, dequeueFail, interruptAfterWaits, waits;
    int opened, bound, mapped, inFlight, maxInFlight;
    uint32_t powerValue;
    IOReturn openResult, mapResult, powerResult;
    IOReturn bindResults[32]; int bindResultCount, bindResultIndex;
    IOReturn submitResults[64]; int submitResultCount, submitResultIndex;
    uint64_t generation, lastToken, now;
    uint32_t state, credits, native, lastError, statusSize, statusAbi;
    enum responder responder;
    struct entry queue[QUEUE]; int head, tail;
    struct submission submitted[16]; int submittedCount;
    int propsMissing, diagnosticPresent;
    int boundWhenClosed;
    /* Radio model (F.radio): status-only Command Complete for the smoke-test
     * opcodes, scripted discovery events after a successful enable. */
    int radio, disallowLegacy, usedLegacy, usedExtended, scanOn, advOn, inquiryOn, cancels;
    uint16_t statusOpcode, silentOpcode, csOpcode, shortOpcode;
    uint8_t statusValue, bdaddr[6], inquiryCompleteStatus;
    uint64_t inquiryCompleteDelay;
    struct { uint8_t bytes[260]; uint32_t length; uint64_t delay; int stale; } script[16];
    int scriptCount;
};
static struct fake F;

static void enqueue_raw(const uint8_t *bytes, uint32_t size, uint64_t delay, int completes) {
    check(F.tail < QUEUE, "model queue capacity");
    struct entry *e = &F.queue[F.tail++];
    memcpy(e->bytes, bytes, size);
    e->size = size;
    e->readyAt = F.now + delay;
    e->completes = completes;
}
/* RecordHeader: abi@0 kind@4 generation@8 token@16 type@24 length@28 status@32 reserved@36. */
static void enqueue_record(uint32_t kind, uint64_t gen, uint64_t token, uint32_t type, uint32_t status,
                           const uint8_t *data, uint32_t length, uint64_t delay, int completes) {
    uint8_t b[BSBT_MAX_RECORD];
    memset(b, 0, sizeof(b));
    put32(b, 0, 1); put32(b, 4, kind); put64(b, 8, gen); put64(b, 16, token);
    put32(b, 24, type); put32(b, 28, length); put32(b, 32, status); put32(b, 36, 0);
    if (length) memcpy(b + 40, data, length);
    enqueue_raw(b, 40 + length, delay, completes);
}
static void state_record(uint32_t state, uint64_t gen) { enqueue_record(3, gen, 0, state, 0, NULL, 0, 0, 0); }
static void tx_record(uint64_t gen, uint64_t token, uint32_t status, uint64_t delay) { enqueue_record(2, gen, token, 0, status, NULL, 0, delay, 0); }
static void event_record(uint64_t gen, const uint8_t *e, uint32_t n, uint64_t delay, int completes) {
    enqueue_record(1, gen, 0, 4, 0, e, n, delay, completes);
}

static unsigned m_euid(void *c) { (void)c; return F.euid; }
static bsbt_ioreturn m_open(void *c, uint32_t type) {
    (void)c;
    ++F.opens;
    check(!F.opened, "never two connections");
    check(type == 1, "user-client type is ABI version 1");
    if (F.openResult) return F.openResult;
    F.opened = 1;
    return kIOReturnSuccess;
}
static void m_close(void *c) {
    (void)c;
    if (!F.opened) return;
    ++F.closes;
    F.boundWhenClosed = F.bound;
    if (F.bound) { /* Controller::unbind while Online: generation fails. */
        F.state = BSBT_STATE_FAILED;
        F.lastError = (uint32_t)kIOReturnAborted;
    }
    F.opened = F.bound = F.mapped = 0;
    F.inFlight = 0;
}
static bsbt_ioreturn m_map(void *c) {
    (void)c;
    check(F.opened && !F.bound, "queue mapped before binding");
    ++F.maps;
    if (F.mapResult) return F.mapResult;
    F.mapped = 1;
    return kIOReturnSuccess;
}

static void add_script(const uint8_t *e, size_t n, uint64_t delay) {
    check(F.scriptCount < 16 && n <= 260, "script capacity");
    memcpy(F.script[F.scriptCount].bytes, e, n);
    F.script[F.scriptCount].length = (uint32_t)n;
    F.script[F.scriptCount].delay = delay;
    F.script[F.scriptCount].stale = 0;
    ++F.scriptCount;
}
static void play_script(void) {
    for (int i = 0; i < F.scriptCount; ++i)
        event_record(F.generation - (uint64_t)F.script[i].stale, F.script[i].bytes, F.script[i].length, F.script[i].delay, 0);
}

/* Parameter lengths from Linux include/net/bluetooth/hci.h command structures. */
static long radio_param_length(uint16_t op, const uint8_t *p) {
    switch (op) {
    case 0x0c01: case 0x2001: return 8;
    case 0x0c45: case 0x200a: return 1;
    case 0x0401: return 5;
    case 0x0402: case 0x1009: return 0;
    case 0x2006: return 15;
    case 0x2008: return 32;
    case 0x200b: return 7;
    case 0x200c: return 2;
    case 0x2036: return 25;
    case 0x2037: return 4 + p[3];
    case 0x2039: return 6;
    case 0x2041: return 8;
    case 0x2042: return 6;
    default: return -1;
    }
}

static int radio_respond(const struct submission *s) {
    const uint16_t op = s->opcode;
    const uint8_t *prm = s->packet + 3;
    const long expected = radio_param_length(op, prm);
    if (expected < 0) return 0;
    check((long)s->length - 3 == expected, "radio command parameter length matches hci.h");
    const uint64_t g = F.generation;
    const uint8_t lo = (uint8_t)op, hi = (uint8_t)(op >> 8);
    tx_record(g, s->token, 0, 0);
    if (op == F.silentOpcode) return 1;
    const int legacy = op >= 0x2006 && op <= 0x200c, extended = op >= 0x2036 && op <= 0x2042;
    uint8_t status = op == F.statusOpcode ? F.statusValue : 0;
    if (legacy && F.disallowLegacy) status = 0x0c;
    if (!status && legacy) { check(!F.usedExtended, "never legacy LE commands after extended ones"); F.usedLegacy = 1; }
    if (!status && extended) { check(!F.usedLegacy, "never extended LE commands after accepted legacy ones"); F.usedExtended = 1; }
    if (op == F.csOpcode) { const uint8_t cs[] = {0x0f, 4, status ? status : 0x01, 1, lo, hi}; event_record(g, cs, 6, 0, 1); return 1; }
    if (op == 0x0401) {
        const uint8_t cs[] = {0x0f, 4, status, 1, lo, hi};
        event_record(g, cs, 6, 0, 1);
        if (!status) {
            F.inquiryOn = 1;
            play_script();
            if (F.inquiryCompleteDelay) {
                const uint8_t ic[] = {0x01, 1, F.inquiryCompleteStatus};
                event_record(g, ic, 3, F.inquiryCompleteDelay, 0);
                F.inquiryOn = 0;
            }
        }
        return 1;
    }
    uint8_t e[16] = {0x0e, 4, 1, lo, hi, status};
    uint32_t n = 6;
    if (!status && op == 0x1009) { e[1] = 10; memcpy(e + 6, F.bdaddr, 6); n = 12; }
    if (!status && op == 0x2036) { e[1] = 5; e[6] = 0x09; n = 7; }
    if (!status && op == F.shortOpcode) { /* wrong length: one byte more (status-only) or one fewer */
        if (n == 6) { e[1] = 5; e[6] = 0; n = 7; }
        else { --n; e[1] = (uint8_t)(n - 2); }
    }
    event_record(g, e, n, 0, 1);
    if (status) return 1;
    if (op == 0x0402) { F.inquiryOn = 0; ++F.cancels; }
    if (op == 0x200c || op == 0x2042) F.scanOn = prm[0];
    if (op == 0x200a || op == 0x2039) F.advOn = prm[0];
    if ((op == 0x200c || op == 0x2042 || op == 0x200a || op == 0x2039) && prm[0]) play_script();
    return 1;
}

static void respond(const struct submission *s) {
    const uint64_t g = F.generation;
    const uint8_t lo = (uint8_t)s->opcode, hi = (uint8_t)(s->opcode >> 8);
    uint8_t e[64];
    if (F.responder == R_SILENT) { tx_record(g, s->token, 0, 0); return; }
    if (s->opcode == 0x0c03 && s->length == 3) {
        if (F.responder == R_RESET_COMMAND_STATUS) {
            state_record(BSBT_STATE_RECOVERING, g); tx_record(g, s->token, 0, 0);
            ++F.generation; state_record(BSBT_STATE_ONLINE, F.generation);
            const uint8_t cs[] = {0x0f, 4, 0, 1, 3, 0x0c}; event_record(F.generation, cs, 6, 0, 1); return;
        }
        state_record(BSBT_STATE_RECOVERING, g);
        if (F.responder != R_RESET_NO_TX) tx_record(g, s->token, 0, 5);
        if (F.responder == R_RESET_NO_ADVANCE) { state_record(BSBT_STATE_ONLINE, g); return; }
        ++F.generation;
        F.lastToken = 0; /* ledger.clear() */
        state_record(BSBT_STATE_ONLINE, F.generation);
        const uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0};
        event_record(F.responder == R_RESET_OLD_GEN_EVENT ? g : F.generation, cc, 6, 0, 1);
        return;
    }
    if (F.radio && radio_respond(s)) return;
    if (F.responder == R_TX_WRONG_TOKEN) { tx_record(g, s->token + 7, 0, 0); return; }
    if (F.responder == R_TX_ERROR) { tx_record(g, s->token, (uint32_t)kIOReturnAborted, 0); return; }
    if (F.responder == R_FAIL_STATE) { F.state = BSBT_STATE_FAILED; enqueue_record(3, g, 0, BSBT_STATE_FAILED, (uint32_t)kIOReturnTimeout, NULL, 0, 0, 0); return; }
    if (F.responder == R_GENERATION_JUMP) { state_record(BSBT_STATE_ONLINE, g + 1); return; }
    if (F.responder != R_RESPONSE_BEFORE_TX) tx_record(g, s->token, 0, F.responder == R_DELAYED ? 1500 : 0);
    if (F.responder == R_OTHER_OPCODE_FIRST) {
        const uint8_t other[] = {0x0e, 4, 1, 0x05, 0x0c, 0}; event_record(g, other, 6, 0, 0);
        const uint8_t nop[] = {0x0e, 3, 1, 0, 0}; event_record(g, nop, 5, 0, 0);
        const uint8_t vendor[] = {0xff, 3, 0x97, 1, 2}; event_record(g, vendor, 5, 0, 0);
    }
    if (F.responder == R_STALE_EVENT) { const uint8_t cc[] = {0x0e, 4, 1, lo, hi, 0}; event_record(g - 1, cc, 6, 0, 1); return; }
    if (F.responder == R_BAD_ABI || F.responder == R_BAD_RESERVED || F.responder == R_BAD_LENGTH ||
        F.responder == R_INBOUND_COMMAND || F.responder == R_EVENT_FRAMING || F.responder == R_TX_STATUS_NOT_ZERO_TOKEN) {
        uint8_t b[64];
        memset(b, 0, sizeof(b));
        const uint8_t cc[] = {0x0e, 4, 1, lo, hi, 0};
        put32(b, 0, F.responder == R_BAD_ABI ? 2 : 1); put32(b, 4, 1); put64(b, 8, g);
        put32(b, 24, F.responder == R_INBOUND_COMMAND ? 1 : 4); put32(b, 28, 6);
        if (F.responder == R_TX_STATUS_NOT_ZERO_TOKEN) put64(b, 16, 9);
        if (F.responder == R_BAD_RESERVED) put32(b, 36, 1);
        memcpy(b + 40, cc, 6);
        if (F.responder == R_EVENT_FRAMING) b[41] = 5;
        enqueue_raw(b, F.responder == R_BAD_LENGTH ? 45 : 46, 0, 1);
        return;
    }
    if (F.responder == R_CS_BAD_LENGTH) { const uint8_t cs[] = {0x0f, 5, 0, 1, lo, hi, 0}; event_record(g, cs, 7, 0, 1); return; }
    if (F.responder == R_COMMAND_STATUS) { const uint8_t cs[] = {0x0f, 4, 0x0c, 1, lo, hi}; event_record(g, cs, 6, 0, 1); return; }
    if (F.responder == R_HCI_ERROR && s->opcode != 0x1001) { const uint8_t cc[] = {0x0e, 4, 1, lo, hi, 0x12}; event_record(g, cc, 6, 0, 1); return; }
    if (s->opcode == 0x1001) {
        if (F.responder == R_VERSION_STATUS_ONLY) { const uint8_t cc[] = {0x0e, 4, 1, 1, 0x10, 0x01}; event_record(g, cc, 6, 0, 1); return; }
        /* status 0, HCI 6.0 (0x0e) rev 0x1234, LMP 0x0e, Intel 0x0002, subversion 0x5678 */
        const uint8_t v[] = {0x0e, 12, 1, 0x01, 0x10, 0, 0x0e, 0x34, 0x12, 0x0e,
                             F.responder == R_WRONG_MANUFACTURER ? 0x0f : 0x02, 0, 0x78, 0x56, 0xaa};
        uint32_t n = 14;
        uint8_t copy[16];
        memcpy(copy, v, sizeof(v));
        if (F.responder == R_HCI_ERROR) copy[5] = 0x01;
        if (F.responder == R_SHORT_VERSION) { copy[1] = 11; n = 13; }
        if (F.responder == R_LONG_VERSION) { copy[1] = 13; n = 15; }
        event_record(g, copy, n, F.responder == R_DELAYED ? 1600 : 0, 1);
    } else {
        e[0] = 0x0e; e[1] = 6; e[2] = 1; e[3] = lo; e[4] = hi; e[5] = 0; e[6] = 0xab; e[7] = 0xcd;
        event_record(g, e, 8, 0, 1);
    }
    if (F.responder == R_RESPONSE_BEFORE_TX) tx_record(g, s->token, 0, 10);
}

static bsbt_ioreturn m_call(void *c, uint32_t selector, const void *input, size_t inputSize, void *output, size_t *outputSize) {
    (void)c;
    check(F.opened, "calls only on an open connection");
    if (selector == 0) {
        check(!input && !inputSize && output && outputSize && *outputSize == 32, "Status selector shape");
        ++F.statusCalls;
        uint8_t *b = output;
        memset(b, 0, 32);
        put32(b, 0, F.statusAbi ? F.statusAbi : 1); put32(b, 4, F.state); put64(b, 8, F.generation);
        put32(b, 16, F.state == BSBT_STATE_ONLINE && !F.inFlight ? 1 : 0);
        put32(b, 20, F.state == BSBT_STATE_ONLINE ? F.credits : 0);
        put32(b, 24, F.native); put32(b, 28, F.lastError);
        *outputSize = F.statusSize ? F.statusSize : 32;
        return kIOReturnSuccess;
    }
    check(!output && !outputSize, "no struct output except Status");
    if (selector == 1) {
        check(!input && !inputSize, "bind takes no input");
        check(F.mapped, "bind only after the queue is mapped and its port registered");
        ++F.binds;
        if (F.bindResultIndex < F.bindResultCount) {
            const IOReturn r = F.bindResults[F.bindResultIndex++];
            if (r) return r;
        }
        check(!F.bound, "single bind");
        if (F.state != BSBT_STATE_ONLINE) return kIOReturnNotReady;
        F.bound = 1;
        state_record(BSBT_STATE_ONLINE, F.generation); /* publishState */
        return kIOReturnSuccess;
    }
    if (selector == 3) {
        check(inputSize == 4 && input, "power input is one uint32_t");
        check(!F.bound, "power used unbound");
        ++F.powerCalls;
        memcpy(&F.powerValue, input, 4);
        check(F.powerValue <= 1, "power value 0 or 1");
        return F.powerResult;
    }
    check(selector == 2, "only selectors 0..3");
    ++F.submitCalls;
    const uint8_t *b = input;
    check(input && inputSize >= 32, "SubmitHeader present");
    const uint32_t abi = get32(b, 0), type = get32(b, 4), length = get32(b, 24), reserved = get32(b, 28);
    const uint64_t gen = get64(b, 8), token = get64(b, 16);
    check(abi == 1 && type == 1 && !reserved, "SubmitHeader abi/type/reserved");
    check(inputSize == 32 + length && length >= 3 && length == (size_t)b[34] + 3, "exact HCI command framing");
    check(F.bound, "submit only while bound");
    check(token != 0, "nonzero token");
    if (F.submitResultIndex < F.submitResultCount) {
        const IOReturn r = F.submitResults[F.submitResultIndex++];
        if (r) return r;
    }
    check(!F.inFlight, "MaxInFlight=1: never a second command before the first completes");
    if (gen != F.generation) return kIOReturnAborted;
    if (token <= F.lastToken) return kIOReturnNoResources;
    F.lastToken = token;
    check(F.submittedCount < 16, "model submission log");
    struct submission *s = &F.submitted[F.submittedCount++];
    s->generation = gen; s->token = token; s->opcode = (uint16_t)(b[32] | b[33] << 8);
    s->length = length; memcpy(s->packet, b + 32, length);
    F.inFlight = 1;
    if (F.maxInFlight < F.inFlight) F.maxInFlight = F.inFlight;
    respond(s);
    return kIOReturnSuccess;
}
static int m_dequeue(void *c, uint8_t *buffer, uint32_t *size) {
    (void)c;
    check(F.mapped, "dequeue only from the mapped queue");
    if (F.dequeueFail) return -1;
    if (F.head == F.tail || F.queue[F.head].readyAt > F.now) return 0;
    struct entry *e = &F.queue[F.head];
    check(*size >= e->size, "client buffer holds a maximal record");
    memcpy(buffer, e->bytes, e->size);
    *size = e->size;
    if (e->completes) F.inFlight = 0;
    ++F.head;
    return 1;
}
static void m_wait(void *c, unsigned ms) { (void)c; check(ms <= 100, "bounded wait slice"); F.now += ms ? ms : 1; ++F.waits; }
static uint64_t m_now(void *c) { (void)c; return F.now; }
static int m_interrupted(void *c) { (void)c; return F.interruptAfterWaits && F.waits >= F.interruptAfterWaits; }
static int m_props(void *c, const char *const *keys, size_t keyCount, struct bsbt_prop *p, size_t capacity, size_t *count) {
    (void)c;
    check(keys ? keyCount >= 40 : !keyCount, "property key selection");
    check(!F.opened, "registry status read without a user client");
    if (F.propsMissing) return -1;
    check(capacity >= 6, "property capacity");
    memset(p, 0, 6 * sizeof(*p));
    strcpy(p[0].name, "LastStage"); p[0].kind = BSBT_PROP_STRING; strcpy(p[0].string, "persistent-hci-online");
    strcpy(p[1].name, "FirmwareRunning"); p[1].kind = BSBT_PROP_BOOL; p[1].number = 1;
    strcpy(p[2].name, "LastTXCompletion"); p[2].kind = BSBT_PROP_NUMBER; p[2].number = 0x20;
    strcpy(p[3].name, "RuntimeState"); p[3].kind = BSBT_PROP_NUMBER; p[3].number = 2;
    strcpy(p[4].name, "ReadVersionEvent"); p[4].kind = BSBT_PROP_DATA; p[4].dataLength = 3; p[4].data[0] = 0x0e; p[4].data[1] = 1; p[4].data[2] = 0xff;
    strcpy(p[5].name, "VendorExtra"); p[5].kind = BSBT_PROP_NUMBER; p[5].number = 7;
    *count = 6;
    if (keys) { /* only requested keys come back */
        size_t n = 0;
        for (size_t i = 0; i < 6; ++i)
            for (size_t k = 0; k < keyCount; ++k)
                if (!strcmp(p[i].name, keys[k])) { if (n != i) p[n] = p[i]; ++n; break; }
        *count = n;
    }
    return 0;
}
static int m_class(void *c, const char *name) { (void)c; check(!strcmp(name, "BigSurfBE201Bluetooth"), "diagnostic class name"); return F.diagnosticPresent; }

static unsigned flexCalls, flexOperation, flexValue;
static int flexResult;
static int m_flex_control(void *c, unsigned operation, unsigned value, char *reply, size_t capacity) {
    (void)c;
    ++flexCalls; flexOperation = operation; flexValue = value;
    snprintf(reply, capacity, "daemon response");
    return flexResult;
}
static const struct bsbt_io IO = {NULL, m_euid, m_open, m_close, m_call, m_map, m_dequeue, m_wait, m_now, m_interrupted, m_props, m_class, m_flex_control};

static void reset_model(void) {
    memset(&F, 0, sizeof(F));
    F.generation = 5;
    F.state = BSBT_STATE_ONLINE;
    F.credits = 1;
    F.now = 1000;
}

static char outText[65536], errText[65536];
static int run(const char *line) {
    char copy[2048];
    char *argv[32];
    int argc = 0;
    snprintf(copy, sizeof(copy), "bigsurf-btctl %s", line);
    for (char *t = strtok(copy, " "); t && argc < 31; t = strtok(NULL, " ")) argv[argc++] = t;
    argv[argc] = NULL;
    FILE *out = tmpfile(), *err = tmpfile();
    check(out && err, "tmpfile");
    const int rc = bsbt_main(&IO, argc, argv, out, err);
    rewind(out); rewind(err);
    const size_t o = fread(outText, 1, sizeof(outText) - 1, out), e = fread(errText, 1, sizeof(errText) - 1, err);
    outText[o] = 0; errText[e] = 0;
    fclose(out); fclose(err);
    check(!F.opened, "connection never left open");
    check(!F.bound, "client never left bound");
    check(F.opens == F.closes || F.openResult, "every successful open is closed exactly once");
    return rc;
}
static int has(const char *text, const char *needle) { return strstr(text, needle) != NULL; }

static void test_bridge(void) {
    uint8_t out[BSBT_MAX_SUBMIT];
    size_t n = 0;
    const uint8_t reset[] = {0x03, 0x0c, 0x00};
    check(bsbt_encode_submit(out, sizeof(out), &n, BSBT_PACKET_COMMAND, 0x1122334455667788ull, 9, reset, 3) == 0 && n == 35,
          "encode reset");
    const uint8_t expect[] = {1, 0, 0, 0, 1, 0, 0, 0, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
                              9, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 3, 0x0c, 0};
    check(!memcmp(out, expect, sizeof(expect)), "SubmitHeader literal x86_64 bytes");
    const uint8_t badlen[] = {0x03, 0x0c, 0x01};
    check(bsbt_encode_submit(out, sizeof(out), &n, BSBT_PACKET_COMMAND, 1, 1, badlen, 3) == BSBT_ABI_FRAMING && !n, "encode rejects framing");
    check(bsbt_encode_submit(out, sizeof(out), &n, BSBT_PACKET_COMMAND, 1, 0, reset, 3) == BSBT_ABI_ARGUMENT, "encode rejects zero token");
    check(bsbt_encode_submit(out, sizeof(out), &n, BSBT_PACKET_EVENT, 1, 1, reset, 3) == BSBT_ABI_TYPE, "encode rejects outbound event");
    check(bsbt_encode_submit(out, 34, &n, BSBT_PACKET_COMMAND, 1, 1, reset, 3) == BSBT_ABI_SHORT, "encode capacity");
    check(bsbt_encode_submit(out, sizeof(out), &n, BSBT_PACKET_COMMAND, 1, 1, reset, BSBT_MAX_PACKET + 1) == BSBT_ABI_LENGTH, "encode max");

    uint8_t st[32] = {0};
    struct bsbt_status_view v;
    put32(st, 0, 1); put32(st, 4, 2); put64(st, 8, 77); put32(st, 16, 1); put32(st, 20, 3); put32(st, 28, 0xe00002eb);
    check(bsbt_decode_status(st, 32, &v) == 0 && v.state == 2 && v.generation == 77 && v.commandCredits == 3 &&
          v.writableSlots == 1 && v.lastError == 0xe00002eb, "decode Status literal");
    check(bsbt_decode_status(st, 31, &v) == BSBT_ABI_SHORT, "Status exact size");
    put32(st, 0, 2); check(bsbt_decode_status(st, 32, &v) == BSBT_ABI_VERSION_MISMATCH, "Status ABI");
    put32(st, 0, 1); put32(st, 4, 8); check(bsbt_decode_status(st, 32, &v) == BSBT_ABI_FIELD, "Status state range");
    put32(st, 4, 2); put32(st, 24, 2); check(bsbt_decode_status(st, 32, &v) == BSBT_ABI_FIELD, "Status native bool");
    put32(st, 24, 0); put32(st, 16, 2); check(bsbt_decode_status(st, 32, &v) == BSBT_ABI_FIELD, "Status writable <= MaxInFlight");
    put32(st, 16, 1); put32(st, 20, 256); check(bsbt_decode_status(st, 32, &v) == BSBT_ABI_FIELD, "Status credits <= 255");

    uint8_t r[64] = {0};
    struct bsbt_record_view rv;
    const uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0};
    put32(r, 0, 1); put32(r, 4, 1); put64(r, 8, 4); put32(r, 24, 4); put32(r, 28, 6); memcpy(r + 40, cc, 6);
    check(bsbt_decode_record(r, 46, &rv) == 0 && rv.kind == 1 && rv.generation == 4 && rv.length == 6 && rv.data == r + 40, "decode packet");
    check(bsbt_decode_record(r, 47, &rv) == BSBT_ABI_LENGTH, "record trailing byte");
    check(bsbt_decode_record(r, 39, &rv) == BSBT_ABI_SHORT, "record short header");
    r[41] = 3; check(bsbt_decode_record(r, 46, &rv) == BSBT_ABI_FRAMING, "event header length exact"); r[41] = 4;
    put32(r, 24, 1); check(bsbt_decode_record(r, 46, &rv) == BSBT_ABI_TYPE, "inbound command rejected");
    put32(r, 24, 6); check(bsbt_decode_record(r, 46, &rv) == BSBT_ABI_TYPE, "unknown packet type");
    put32(r, 24, 4); put32(r, 32, 1); check(bsbt_decode_record(r, 46, &rv) == BSBT_ABI_FIELD, "packet status must be zero");
    put32(r, 32, 0); put32(r, 36, 1); check(bsbt_decode_record(r, 46, &rv) == BSBT_ABI_RESERVED, "record reserved");
    put32(r, 36, 0); put32(r, 4, 4); check(bsbt_decode_record(r, 46, &rv) == BSBT_ABI_KIND, "record kind");
    memset(r, 0, sizeof(r)); put32(r, 0, 1); put32(r, 4, 2); put64(r, 16, 5); put32(r, 32, 0xe00002eb);
    check(bsbt_decode_record(r, 40, &rv) == 0 && rv.token == 5 && rv.status == 0xe00002eb && !rv.data, "decode TXComplete");
    put64(r, 16, 0); check(bsbt_decode_record(r, 40, &rv) == BSBT_ABI_FIELD, "TXComplete token nonzero");
    memset(r, 0, sizeof(r)); put32(r, 0, 1); put32(r, 4, 3); put32(r, 24, 6); put32(r, 32, 0xe00002d6);
    check(bsbt_decode_record(r, 40, &rv) == 0 && rv.type == 6, "decode StateChanged");
    put32(r, 24, 8); check(bsbt_decode_record(r, 40, &rv) == BSBT_ABI_FIELD, "StateChanged state range");
    const uint8_t acl[] = {1, 0, 2, 0, 0xaa, 0xbb};
    memset(r, 0, sizeof(r)); put32(r, 0, 1); put32(r, 4, 1); put32(r, 24, 2); put32(r, 28, 6); memcpy(r + 40, acl, 6);
    check(bsbt_decode_record(r, 46, &rv) == 0, "decode ACL");
    check(!strcmp(bsbt_state_name(2), "Online") && !strcmp(bsbt_state_name(99), "Unknown"), "state names");
}

static void test_parsing(void) {
    uint8_t b[4]; size_t n = 0;
    check(!bsbt_parse_hex_bytes("01ab", b, 4, &n) && n == 2 && b[1] == 0xab, "hex pair parse");
    check(!bsbt_parse_hex_bytes("0x02:03", b, 4, &n) && n == 4 && b[3] == 3, "hex append with separator");
    n = 0;
    check(bsbt_parse_hex_bytes("1", b, 4, &n) && bsbt_parse_hex_bytes("zz", b, 4, &n) && bsbt_parse_hex_bytes("01:", b, 4, &n) &&
          bsbt_parse_hex_bytes("0102030405", b, 4, &n), "hex rejects odd/invalid/overflow");
    check(!strcmp(bsbt_hci_version_name(0x0e), "6.0") && !strcmp(bsbt_hci_version_name(0x0d), "5.4") &&
          !strcmp(bsbt_hci_version_name(0x40), "unknown"), "HCI version names");

    const char *bad[] = {"", "frobnicate", "reset --timeout-ms 2000", "reset --timeout-ms 30001", "reset --timeout-ms x",
                         "version extra", "cmd", "cmd 12345", "cmd 0x0000", "cmd 0x0c03 00", "cmd 0x0c35 01",
                         "cmd 0xfc01 00", "cmd 0xfc09 00", "cmd 0xfc0e", "cmd 0xfc01 00 --vendor",
                         "cmd 0xfc09 00 --vendor", "cmd 0xfc0e --vendor", "cmd 0xfc05 ff", "cmd 0x0c14 zz",
                         "events", "events 0", "events 601", "power", "power maybe", "status --vendor", "events 5 6",
                         "reset --bogus", "status --timeout-ms 3000", "reset --timeout-ms 3000 --timeout-ms 4000",
                         "le-scan --seconds 0", "le-scan --seconds 31", "le-scan --seconds x", "le-scan --seconds",
                         "le-scan --seconds 5 --seconds 6", "le-scan --name x", "le-scan extra", "inquiry --passive",
                         "inquiry --seconds 31", "inquiry --seconds 0", "le-advertise --seconds 61", "le-advertise --name",
                         "le-advertise --name ABCDEFGHIJKLMNOPQRSTUVWXYZ0", "le-advertise --name a --name b",
                         "le-advertise --passive", "reset --seconds 5", "events 5 --seconds 5"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        reset_model();
        char label[96];
        snprintf(label, sizeof(label), "usage rejected: '%s'", bad[i]);
        check(run(bad[i]) == BSBT_EXIT_USAGE && F.opens == 0, label);
    }
    char longParams[600] = "cmd 0x0c13 ";
    for (int i = 0; i < 256; ++i) strcat(longParams, "00");
    reset_model();
    check(run(longParams) == BSBT_EXIT_USAGE && F.opens == 0, "parameters bounded to 255 bytes");
    reset_model();
    check(run("--help") == 0 && has(outText, "Usage"), "help without root");
}

static void test_root(void) {
    const char *cmds[] = {"status", "reset", "version", "accept", "cmd 0x1001", "events 2", "power on", "le-scan", "inquiry",
                          "le-advertise"};
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); ++i) {
        reset_model();
        F.euid = 501;
        check(run(cmds[i]) == BSBT_EXIT_NOT_ROOT && F.opens == 0 && has(errText, "root"), "refuse non-root before any IOKit access");
    }
}

static void test_status(void) {
    reset_model();
    check(run("status") == 0, "status succeeds");
    check(F.binds == 0 && F.maps == 0 && F.statusCalls == 1 && F.opens == 1 && F.closes == 1 && F.state == BSBT_STATE_ONLINE,
          "status never binds; unbound close leaves transport Online");
    check(has(outText, "LastStage=\"persistent-hci-online\"") && has(outText, "FirmwareRunning=true") &&
          has(outText, "LastTXCompletion=32 (0x20)") && has(outText, "OutOfRangeTXCompletionCount=<absent>") &&
          has(outText, "ResetBusMasterQuiesced=<absent>") && has(outText, "DMAQuarantinedUntilReboot=<absent>") &&
          has(outText, "RuntimeStateName=Online") && has(outText, "client.generation=5") && !has(outText, "VendorExtra"),
          "status prints #64 properties and client Status");
    reset_model();
    check(run("status --all --registry-only") == 0 && F.opens == 0 && has(outText, "VendorExtra=7") &&
          has(outText, "ReadVersionEvent=<3 bytes> 0e01ff"), "registry-only --all");
    reset_model(); F.diagnosticPresent = 1;
    check(run("status --registry-only") == 0 && has(outText, "WARNING"), "diagnostic coexistence warning");
    reset_model(); F.propsMissing = 1;
    check(run("status") == BSBT_EXIT_TRANSPORT && F.opens == 0, "missing service");
    reset_model(); F.statusSize = 24;
    check(run("status") == BSBT_EXIT_PROTOCOL && F.closes == 1, "short Status reply rejected and closed");
    reset_model(); F.statusAbi = 2;
    check(run("status") == BSBT_EXIT_PROTOCOL && F.closes == 1, "Status ABI mismatch rejected");
    reset_model(); F.openResult = kIOReturnNotPrivileged;
    check(run("status") == BSBT_EXIT_TRANSPORT && F.closes == 0 && has(errText, "kIOReturnNotPrivileged"), "open failure reported");
}

static void test_reset(void) {
    reset_model();
    const int rc = run("reset");
    check(rc == 0, "reset succeeds");
    check(F.binds == 1 && F.submittedCount == 1 && F.submitted[0].length == 3 && !memcmp(F.submitted[0].packet, "\x03\x0c\x00", 3),
          "reset sends exact 03 0c 00 once");
    check(F.submitted[0].generation == 5 && F.submitted[0].token >= 1, "reset uses bound generation");
    check(has(outText, "hci_reset status=0x00") && has(outText, "generation=5->6") && has(outText, "client.generation=6"),
          "reset reports generation advance and final Status");
    check(F.boundWhenClosed && F.closes == 1 && has(outText, "firmware remains online"), "reset closes bound client and explains teardown");

    reset_model(); F.responder = R_RESET_NO_TX;
    check(run("reset") == BSBT_EXIT_PROTOCOL && F.closes == 1, "generation advance before TX completion rejected");
    reset_model(); F.responder = R_RESET_OLD_GEN_EVENT;
    check(run("reset") == BSBT_EXIT_PROTOCOL, "reset Command Complete must carry new generation");
    reset_model(); F.responder = R_RESET_NO_ADVANCE;
    check(run("reset") == BSBT_EXIT_PROTOCOL, "reset Online without generation advance rejected");
    reset_model(); F.responder = R_RESET_COMMAND_STATUS;
    check(run("reset") == BSBT_EXIT_PROTOCOL, "reset Command Status rejected");
    reset_model(); F.responder = R_SILENT;
    check(run("reset --timeout-ms 2500") == BSBT_EXIT_TIMEOUT && F.closes == 1 && has(errText, "generation not advanced"),
          "silent reset times out and closes");
    reset_model();
    F.submitResults[0] = kIOReturnBusy; F.submitResults[1] = kIOReturnBusy; F.submitResults[2] = kIOReturnNoResources;
    F.submitResultCount = 3;
    check(run("reset") == 0 && F.submitCalls == 4 && F.submittedCount == 1, "reset retries Busy/NoResources");
    check(F.submitted[0].token == 4, "token strictly increases across retries");
    reset_model();
    check(run("cmd 0x0c03") == 0 && F.submitted[0].opcode == 0x0c03, "cmd 0x0c03 uses the reset path");
}

static void test_version(void) {
    reset_model();
    check(run("version") == 0, "version succeeds");
    check(has(outText, "hci_version=0x0e (6.0)") && has(outText, "hci_revision=0x1234") && has(outText, "lmp_version=0x0e (6.0)") &&
          has(outText, "manufacturer=0x0002 (Intel)") && has(outText, "lmp_subversion=0x5678"), "version decoded");
    check(F.submittedCount == 1 && !memcmp(F.submitted[0].packet, "\x01\x10\x00", 3), "version packet 01 10 00");
    reset_model(); F.responder = R_WRONG_MANUFACTURER;
    check(run("version") == BSBT_EXIT_HCI && has(errText, "not Intel"), "non-Intel manufacturer fails");
    reset_model(); F.responder = R_SHORT_VERSION;
    check(run("version") == BSBT_EXIT_PROTOCOL, "13-byte version reply rejected");
    reset_model(); F.responder = R_LONG_VERSION;
    check(run("version") == BSBT_EXIT_PROTOCOL, "15-byte version reply rejected");
    reset_model(); F.responder = R_HCI_ERROR;
    check(run("version") == BSBT_EXIT_HCI, "nonzero version status fails");
    reset_model(); F.responder = R_VERSION_STATUS_ONLY;
    check(run("version") == BSBT_EXIT_HCI && has(outText, "status=0x01"), "status-only failure reply reported");
    reset_model(); F.responder = R_OTHER_OPCODE_FIRST;
    check(run("version -v") == 0 && has(outText, "not pending here") && has(outText, "event 0xff ignored"),
          "unrelated Command Complete, NOP and vendor events ignored");
    reset_model(); F.responder = R_DELAYED;
    check(run("version") == 0 && F.waits > 10, "waits on the notification port until delayed response");
    reset_model(); F.responder = R_RESPONSE_BEFORE_TX;
    check(run("version") == 0 && F.head == F.tail, "response before TX completion still waits for TX");
    reset_model(); F.responder = R_SILENT;
    check(run("version --timeout-ms 2500") == BSBT_EXIT_TIMEOUT && F.closes == 1 && F.now >= 3500 && F.now <= 3600,
          "bounded timeout >= kernel deadline then close");
    reset_model(); F.responder = R_TX_WRONG_TOKEN;
    check(run("version") == BSBT_EXIT_PROTOCOL, "TX completion for another token rejected");
    reset_model(); F.responder = R_TX_ERROR;
    check(run("version") == BSBT_EXIT_TRANSPORT, "TX cancellation reported");
    reset_model(); F.responder = R_FAIL_STATE;
    check(run("version") == BSBT_EXIT_TRANSPORT && has(errText, "Failed"), "transport failure mid-command");
    reset_model(); F.responder = R_STALE_EVENT;
    check(run("version") == BSBT_EXIT_PROTOCOL, "stale-generation event rejected");
    reset_model(); F.responder = R_GENERATION_JUMP;
    check(run("version") == BSBT_EXIT_TRANSPORT, "unexpected generation change ends command");
    const enum responder malformed[] = {R_BAD_ABI, R_BAD_RESERVED, R_BAD_LENGTH, R_INBOUND_COMMAND, R_EVENT_FRAMING,
                                        R_CS_BAD_LENGTH, R_TX_STATUS_NOT_ZERO_TOKEN};
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); ++i) {
        reset_model(); F.responder = malformed[i];
        check(run("version") == BSBT_EXIT_PROTOCOL && F.closes == 1, "malformed record rejected and client closed");
    }
}

static void test_session_failures(void) {
    reset_model(); F.state = BSBT_STATE_FAILED;
    check(run("version") == BSBT_EXIT_TRANSPORT && F.binds == 0 && has(errText, "power on"), "refuse to bind when not Online");
    reset_model(); F.native = 1;
    check(run("version") == BSBT_EXIT_TRANSPORT && F.binds == 0, "refuse when native adapter owns the transport");
    reset_model(); F.bindResults[0] = kIOReturnExclusiveAccess; F.bindResultCount = 1;
    check(run("reset") == BSBT_EXIT_TRANSPORT && F.submitCalls == 0 && has(errText, "another producer"), "exclusive bind");
    reset_model();
    for (int i = 0; i < 3; ++i) F.bindResults[i] = kIOReturnBusy;
    F.bindResultCount = 3;
    check(run("version") == 0 && F.binds == 4, "bind retries Busy");
    reset_model();
    for (int i = 0; i < 32; ++i) F.bindResults[i] = kIOReturnBusy;
    F.bindResultCount = 32;
    check(run("version") == BSBT_EXIT_TRANSPORT && F.binds == BSBT_BIND_ATTEMPTS && F.closes == 1, "bind retry bounded");
    reset_model();
    for (int i = 0; i < 64; ++i) F.submitResults[i] = kIOReturnBusy;
    F.submitResultCount = 64;
    check(run("version") == BSBT_EXIT_TRANSPORT && F.submitCalls == BSBT_SUBMIT_ATTEMPTS && F.closes == 1 && F.boundWhenClosed,
          "submit retry bounded and bound client closed");
    reset_model(); F.submitResults[0] = kIOReturnAborted; F.submitResultCount = 1;
    check(run("version") == BSBT_EXIT_TRANSPORT && has(errText, "stale generation"), "stale generation submit");
    reset_model(); F.mapResult = kIOReturnNoMemory;
    check(run("version") == BSBT_EXIT_TRANSPORT && F.binds == 0 && F.closes == 1, "map failure never binds");
    reset_model(); F.dequeueFail = 1;
    check(run("version") == BSBT_EXIT_TRANSPORT && F.closes == 1, "dequeue failure closes");
    reset_model(); F.responder = R_SILENT; F.interruptAfterWaits = 3;
    check(run("version") == BSBT_EXIT_TRANSPORT && has(errText, "interrupted") && F.closes == 1, "signal ends wait and closes");
    reset_model(); F.powerResult = kIOReturnOffline;
    check(run("power on") == BSBT_EXIT_TRANSPORT && F.closes == 1, "power error reported");
}

static void test_accept_cmd_events(void) {
    reset_model();
    check(run("accept") == 0, "accept succeeds");
    check(F.binds == 1 && F.submittedCount == 2 && F.submitted[0].opcode == 0x0c03 && F.submitted[1].opcode == 0x1001,
          "accept: one binding, reset then version");
    check(F.submitted[1].generation == 6 && F.submitted[1].token > F.submitted[0].token, "version uses post-reset generation");
    check(F.maxInFlight == 1 && has(outText, "accept hci_reset=ok read_local_version=ok"), "accept summary, MaxInFlight 1");
    reset_model(); F.responder = R_WRONG_MANUFACTURER;
    check(run("accept") == BSBT_EXIT_HCI && !has(outText, "accept hci_reset=ok"), "accept fails on manufacturer");

    reset_model();
    check(run("cmd 0x0c14") == 0 && has(outText, "command_complete opcode=0x0c14 ncmd=1 status=0x00 return=abcd"), "raw command");
    check(!memcmp(F.submitted[0].packet, "\x14\x0c\x00", 3), "raw command packet");
    reset_model();
    check(run("cmd 1004 01 02:03") == 0 && F.submitted[0].length == 6 && !memcmp(F.submitted[0].packet, "\x04\x10\x03\x01\x02\x03", 6),
          "raw command parameters");
    reset_model(); F.responder = R_COMMAND_STATUS;
    check(run("cmd 0x0401 338b9e0800") == BSBT_EXIT_HCI && has(outText, "command_status opcode=0x0401 status=0x0c"),
          "Command Status reply decoded");
    reset_model(); F.responder = R_HCI_ERROR;
    check(run("cmd 0x0c14") == BSBT_EXIT_HCI, "raw command HCI error");
    reset_model(); F.responder = R_CS_BAD_LENGTH;
    check(run("cmd 0x0c14") == BSBT_EXIT_PROTOCOL, "Command Status with 5 parameter bytes rejected");
    reset_model();
    check(run("cmd 0xfc05 ff --vendor") == 0, "vendor command with --vendor");

    reset_model();
    const uint8_t ev[] = {0xff, 2, 0x97, 0};
    event_record(5, ev, 4, 500, 0);
    const uint8_t acl[] = {1, 0x20, 1, 0, 0x55};
    enqueue_record(1, 5, 0, 2, 0, acl, 5, 600, 0);
    check(run("events 2") == 0 && F.submitCalls == 0 && F.binds == 1, "events binds without submitting");
    check(has(outText, "record kind=state gen=5 state=Online") && has(outText, "type=event len=4 data=ff029700") &&
          has(outText, "type=acl len=5 data=0120010055") && F.now >= 3000, "events dumps records for the duration");
    reset_model();
    tx_record(5, 1, 0, 10);
    check(run("events 1") == BSBT_EXIT_PROTOCOL, "events rejects TX completion without submission");

    reset_model();
    check(run("power on") == 0 && F.powerCalls == 1 && F.powerValue == 1 && F.binds == 0 && F.maps == 0, "power on unbound");
    reset_model();
    check(run("power off") == 0 && F.powerValue == 0, "power off");
}

/* ---- radio smoke tests ---- */

/* Event builders at literal hci.h offsets. Address bytes: last, 11, 12, 13, 14, 15
 * on the wire, printed 15:14:13:12:11:<last>. */
static void put_addr(uint8_t *b, uint8_t last) { b[0] = last; for (int i = 1; i < 6; ++i) b[i] = (uint8_t)(0x10 + i); }
static size_t legacy_adv(uint8_t *e, uint8_t type, uint8_t addrType, uint8_t last, const char *ad, size_t adLength, int8_t rssi) {
    size_t n = 0;
    e[n++] = 0x3e; e[n++] = 0; e[n++] = 0x02; e[n++] = 1; e[n++] = type; e[n++] = addrType;
    put_addr(e + n, last); n += 6;
    e[n++] = (uint8_t)adLength; memcpy(e + n, ad, adLength); n += adLength;
    e[n++] = (uint8_t)rssi;
    e[1] = (uint8_t)(n - 2);
    return n;
}
static size_t ext_adv(uint8_t *e, uint16_t type, uint8_t addrType, uint8_t last, const char *ad, size_t adLength, int8_t rssi) {
    size_t n = 0;
    e[n++] = 0x3e; e[n++] = 0; e[n++] = 0x0d; e[n++] = 1;
    e[n++] = (uint8_t)type; e[n++] = (uint8_t)(type >> 8); e[n++] = addrType;
    put_addr(e + n, last); n += 6;
    e[n++] = 1; e[n++] = 0; e[n++] = 0xff; e[n++] = 0x7f; e[n++] = (uint8_t)rssi; e[n++] = 0; e[n++] = 0;
    e[n++] = 0; memset(e + n, 0, 6); n += 6;
    e[n++] = (uint8_t)adLength; memcpy(e + n, ad, adLength); n += adLength;
    e[1] = (uint8_t)(n - 2);
    return n;
}
static size_t eir_result(uint8_t *e, uint8_t last, const char *eir, size_t eirLength, int8_t rssi) {
    memset(e, 0, 257);
    e[0] = 0x2f; e[1] = 255; e[2] = 1;
    put_addr(e + 3, last);
    e[9] = 1; e[10] = 0; e[11] = 0x0c; e[12] = 0x02; e[13] = 0x5a; e[14] = 0x34; e[15] = 0x12; e[16] = (uint8_t)rssi;
    memcpy(e + 17, eir, eirLength);
    return 257;
}
#define AD_PEER "\x02\x01\x06\x05\x09Peer"
#define AD_SHORT "\x03\x08Pe"

static void test_reports(void) {
    struct bsbt_scan sc;
    uint8_t e[300];
    char addr[18];
    memset(&sc, 0, sizeof(sc));
    size_t n = legacy_adv(e, 0x00, 0x00, 0xa1, AD_PEER, 10, -50);
    check(bsbt_scan_event(&sc, e, n) == 1 && sc.count == 1 && sc.reports == 1 && sc.legacyReports == 1, "legacy report parsed");
    bsbt_format_addr(sc.peers[0].addr, addr);
    check(!strcmp(addr, "15:14:13:12:11:A1") && sc.peers[0].addrType == 0 && sc.peers[0].hasRssi && sc.peers[0].rssi == -50 &&
          sc.peers[0].hasName && sc.peers[0].nameComplete && sc.peers[0].nameLength == 4 && !memcmp(sc.peers[0].name, "Peer", 4),
          "legacy report address, RSSI and complete name");
    n = legacy_adv(e, 0x04, 0x00, 0xa1, AD_SHORT, 4, -48);
    check(bsbt_scan_event(&sc, e, n) == 1 && sc.count == 1 && sc.peers[0].reports == 2 && sc.peers[0].legacyTypes == 0x11 &&
          sc.peers[0].nameComplete && sc.peers[0].rssi == -48, "same peer merges; shortened name never replaces complete");
    n = legacy_adv(e, 0x00, 0x01, 0xa1, "", 0, 127);
    check(bsbt_scan_event(&sc, e, n) == 1 && sc.count == 2 && !sc.peers[1].hasRssi && !sc.peers[1].hasName,
          "address type is part of the identity; RSSI 127 means unavailable");
    n = legacy_adv(e, 0x02, 0x01, 0xb2, AD_SHORT, 4, -70);
    check(bsbt_scan_event(&sc, e, n) == 1 && sc.peers[2].hasName && !sc.peers[2].nameComplete, "shortened name alone");

    /* Two reports in one event: num=2. */
    uint8_t two[64];
    size_t a = legacy_adv(two, 0x03, 0x01, 0xc1, "", 0, -40);
    size_t b = legacy_adv(e, 0x03, 0x01, 0xc2, "\x02\x09Z", 3, -41);
    memcpy(two + a, e + 4, b - 4);
    two[3] = 2; two[1] = (uint8_t)(a + b - 4 - 2);
    memset(&sc, 0, sizeof(sc));
    check(bsbt_scan_event(&sc, two, a + b - 4) == 1 && sc.count == 2 && sc.reports == 2 && sc.peers[1].nameLength == 1,
          "two reports in one event");
    /* Second report truncated: the first is kept, the event counts as malformed. */
    two[3] = 2; two[1] = (uint8_t)(a + b - 4 - 2 - 1);
    memset(&sc, 0, sizeof(sc));
    check(bsbt_scan_event(&sc, two, a + b - 4 - 1) == -1 && sc.count == 1 && sc.malformed == 1, "truncated second report");
    memset(&sc, 0, sizeof(sc));
    n = legacy_adv(e, 0x00, 0x00, 0xa1, AD_PEER, 10, -50);
    e[3] = 2; /* claims a second report that is absent */
    check(bsbt_scan_event(&sc, e, n) == -1 && sc.count == 1 && sc.malformed == 1, "report count beyond the event");
    n = legacy_adv(e, 0x00, 0x00, 0xa1, AD_PEER, 10, -50);
    e[12] = 11; /* data length overruns the RSSI byte */
    check(bsbt_scan_event(&sc, e, n) == -1 && sc.malformed == 2, "data length overrun");
    uint8_t big[40] = {0};
    n = legacy_adv(e, 0x00, 0x00, 0xa1, (const char *)big, 32, -50);
    check(bsbt_scan_event(&sc, e, n) == -1 && sc.malformed == 3, "legacy data over 31 bytes dropped as Linux does");
    const uint8_t zero[] = {0x3e, 2, 0x02, 0};
    check(bsbt_scan_event(&sc, zero, 4) == 1 && sc.malformed == 3, "zero reports ignored as Linux does");
    const uint8_t bare[] = {0x3e, 1, 0x02};
    check(bsbt_scan_event(&sc, bare, 3) == -1, "LE report without num");
    const uint8_t otherMeta[] = {0x3e, 2, 0x01, 0};
    check(bsbt_scan_event(&sc, otherMeta, 4) == 0, "other LE subevents are not discovery events");
    const uint8_t cc[] = {0x0e, 4, 1, 0x0c, 0x20, 0};
    check(bsbt_scan_event(&sc, cc, 6) == 0, "Command Complete is not a discovery event");
    check(bsbt_scan_event(&sc, cc, 5) == 0, "unframed event ignored");

    memset(&sc, 0, sizeof(sc));
    n = legacy_adv(e, 0x00, 0x00, 0xa1, "\x10\x09Pe", 4, -50);
    check(bsbt_scan_event(&sc, e, n) == 1 && !sc.peers[0].hasName, "overrunning AD element ends AD parsing");
    n = legacy_adv(e, 0x00, 0x00, 0xa2, "\x00\x03\x09XY", 5, -50);
    check(bsbt_scan_event(&sc, e, n) == 1 && !sc.peers[1].hasName, "zero-length AD element ends significant part");
    const uint8_t *nm = NULL; size_t nl = 0; int complete = 0;
    check(bsbt_ad_find_name((const uint8_t *)"\x03\x08Pe\x05\x09Peer", 10, &nm, &nl, &complete) && complete && nl == 4,
          "complete name preferred over an earlier shortened one");

    memset(&sc, 0, sizeof(sc));
    n = ext_adv(e, 0x0013, 0x01, 0xd1, AD_PEER, 10, -61);
    check(bsbt_scan_event(&sc, e, n) == 1 && sc.extReports == 1 && sc.peers[0].addrType == 1 && sc.peers[0].rssi == -61 &&
          sc.peers[0].extTypes == 0x13 && sc.peers[0].nameComplete, "extended report parsed");
    n = ext_adv(e, 0x0013, 0x01, 0xd1, AD_PEER, 10, -61);
    e[1] = 20;
    check(bsbt_scan_event(&sc, e, 22) == -1 && sc.malformed == 1, "extended report header truncated");
    n = ext_adv(e, 0x0013, 0x01, 0xd1, AD_PEER, 10, -61);
    e[n - 11] = 11; /* data length one past the event */
    check(bsbt_scan_event(&sc, e, n) == -1 && sc.malformed == 2, "extended data length overrun");

    memset(&sc, 0, sizeof(sc));
    uint8_t ir[17] = {0x02, 15, 1};
    put_addr(ir + 3, 0xe1); ir[9] = 1; ir[12] = 0x04; ir[13] = 0x01; ir[14] = 0x24;
    check(bsbt_scan_event(&sc, ir, 17) == 1 && sc.peers[0].kind == BSBT_PEER_BREDR && !sc.peers[0].hasRssi &&
          sc.peers[0].classOfDevice == 0x240104, "Inquiry Result: class, no RSSI");
    ir[1] = 14;
    check(bsbt_scan_event(&sc, ir, 16) == -1, "short Inquiry Result");
    uint8_t rr[18] = {0x22, 15, 1};
    put_addr(rr + 3, 0xe2); rr[11] = 0x0c; rr[12] = 0x02; rr[13] = 0x5a; rr[16] = (uint8_t)-60;
    check(bsbt_scan_event(&sc, rr, 17) == 1 && sc.peers[1].rssi == -60 && sc.peers[1].classOfDevice == 0x5a020c,
          "Inquiry Result with RSSI, 14-byte entries");
    uint8_t rp[18] = {0x22, 16, 1};
    put_addr(rp + 3, 0xe3); rp[12] = 0x0c; rp[13] = 0x02; rp[14] = 0x5a; rp[17] = (uint8_t)-61;
    check(bsbt_scan_event(&sc, rp, 18) == 1 && sc.peers[2].rssi == -61 && sc.peers[2].classOfDevice == 0x5a020c,
          "Inquiry Result with RSSI, 15-byte pscan entries");
    rr[1] = 14;
    check(bsbt_scan_event(&sc, rr, 16) == -1 && sc.malformed == 2, "Inquiry Result with RSSI of neither size");
    n = eir_result(e, 0xe4, "\x0b\x09Linux-Peer", 12, -55);
    check(bsbt_scan_event(&sc, e, n) == 1 && sc.peers[3].rssi == -55 && sc.peers[3].nameLength == 10 &&
          !memcmp(sc.peers[3].name, "Linux-Peer", 10) && sc.peers[3].classOfDevice == 0x5a020c, "Extended Inquiry Result with EIR name");
    e[1] = 100;
    check(bsbt_scan_event(&sc, e, 102) == -1 && sc.malformed == 3, "short Extended Inquiry Result");
    const uint8_t ic[] = {0x01, 1, 0x00}, icBad[] = {0x01, 2, 0, 0};
    check(bsbt_scan_event(&sc, ic, 3) == 1 && sc.inquiryComplete && !sc.inquiryStatus, "Inquiry Complete");
    check(bsbt_scan_event(&sc, icBad, 4) == -1, "Inquiry Complete must have one parameter byte");

    memset(&sc, 0, sizeof(sc));
    for (unsigned i = 0; i < BSBT_MAX_PEERS + 2; ++i) {
        n = legacy_adv(e, 0x03, 0x01, (uint8_t)i, "", 0, -80);
        bsbt_scan_event(&sc, e, n);
    }
    check(sc.count == BSBT_MAX_PEERS && sc.droppedPeers == 2 && sc.reports == BSBT_MAX_PEERS + 2, "peer table bounded");
    check(bsbt_inquiry_length(1) == 1 && bsbt_inquiry_length(10) == 8 && bsbt_inquiry_length(30) == 23 &&
          bsbt_inquiry_length(30) * 128u <= 3000u, "Inquiry_Length rounding and 30 s bound");
    check(!strcmp(bsbt_le_addr_type_name(0xff), "anonymous") && !strcmp(bsbt_legacy_adv_type_name(4), "scan_rsp"), "names");
}

static int ops_are(const uint16_t *expect, int count) {
    if (F.submittedCount != count) return 0;
    for (int i = 0; i < count; ++i) if (F.submitted[i].opcode != expect[i]) return 0;
    return 1;
}
static int params_are(int i, const void *params, size_t length) {
    return i < F.submittedCount && F.submitted[i].length == length + 3 && !memcmp(F.submitted[i].packet + 3, params, length);
}
static int sent(uint16_t opcode) { int c = 0; for (int i = 0; i < F.submittedCount; ++i) c += F.submitted[i].opcode == opcode; return c; }
static void radio_model(void) {
    reset_model();
    F.radio = 1;
    const uint8_t a[6] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
    memcpy(F.bdaddr, a, 6);
}
static void script_le(void) {
    uint8_t e[64];
    size_t n = legacy_adv(e, 0x00, 0x00, 0xa1, AD_PEER, 10, -50); add_script(e, n, 200);
    n = legacy_adv(e, 0x04, 0x00, 0xa1, AD_SHORT, 4, -52); add_script(e, n, 300);
    n = legacy_adv(e, 0x03, 0x01, 0xb2, "\x05\x09" "A\"\\\x01", 6, 127); add_script(e, n, 400);
}
static const uint8_t EVENT_MASK[8] = {0xff, 0xff, 0xfb, 0xff, 0x03, 0x40, 0x00, 0x20};
static const uint8_t LE_EVENT_MASK[8] = {0x1f, 0x10, 0, 0, 0, 0, 0, 0};

static void test_le_scan(void) {
    radio_model(); script_le();
    const uint64_t start = F.now;
    check(run("le-scan") == 0, "le-scan succeeds");
    const uint16_t legacy[] = {0x0c03, 0x0c01, 0x2001, 0x200b, 0x200c, 0x200c};
    check(ops_are(legacy, 6) && F.binds == 1 && F.closes == 1 && F.maxInFlight == 1, "le-scan: one binding, reset first, legacy sequence");
    check(params_are(1, EVENT_MASK, 8) && params_are(2, LE_EVENT_MASK, 8), "le-scan event masks");
    check(params_are(3, "\x01\x10\x00\x10\x00\x00\x00", 7) && params_are(4, "\x01\x01", 2) && params_are(5, "\x00\x00", 2),
          "active scan 0x0010/0x0010, filter duplicates, then disable");
    check(F.submitted[1].generation == 6 && F.submitted[5].generation == 6 && !F.scanOn, "post-reset generation; scan left off");
    check(F.now >= start + 10000 && F.now < start + 11000, "default 10 s window");
    check(has(outText, "le_peer addr=15:14:13:12:11:A1 type=public rssi=-52 reports=2 adv=adv_ind,scan_rsp name=\"Peer\" name_type=complete") &&
          has(outText, "le_peer addr=15:14:13:12:11:B2 type=random rssi=n/a reports=1 adv=adv_nonconn_ind name=\"A\\x22\\x5c\\x01\"") &&
          has(outText, "le-scan peers=2 reports=3 legacy_reports=3 extended_reports=0 malformed=0") &&
          has(outText, "commands=legacy scan_type=active"), "le-scan peer list and summary");
    check(!has(outText, "type=event"), "raw events only with -v");

    radio_model(); script_le();
    check(run("le-scan --passive --seconds 3 -v") == 0 && params_are(3, "\x00\x10\x00\x10\x00\x00\x00", 7) &&
          has(outText, "type=event len=") && has(outText, "scan_type=passive") && F.now < 1000 + 4000, "passive, 3 s, verbose raw events");
    radio_model();
    check(run("le-scan --seconds 30") == 0 && F.now >= 1000 + 30000, "30 s accepted");

    radio_model(); F.disallowLegacy = 1;
    uint8_t e[64];
    size_t n = ext_adv(e, 0x0013, 0x01, 0xd1, AD_PEER, 10, -61); add_script(e, n, 100);
    check(run("le-scan --seconds 2") == 0, "extended fallback succeeds");
    const uint16_t ext[] = {0x0c03, 0x0c01, 0x2001, 0x200b, 0x2041, 0x2042, 0x2042};
    check(ops_are(ext, 7) && params_are(4, "\x00\x00\x01\x01\x10\x00\x10\x00", 8) &&
          params_are(5, "\x01\x01\x00\x00\x00\x00", 6) && params_are(6, "\x00\x00\x00\x00\x00\x00", 6) && !F.scanOn,
          "extended scan sequence only after Command Disallowed");
    check(has(outText, "ext_event_type=0x13") && has(outText, "extended_reports=1") && has(outText, "commands=extended"),
          "extended report listed");

    radio_model(); script_le();
    uint8_t big[40] = {0};
    n = legacy_adv(e, 0x00, 0x00, 0xa9, (const char *)big, 32, -50); add_script(e, n, 500);
    check(run("le-scan --seconds 2") == BSBT_EXIT_PROTOCOL && sent(0x200c) == 2 && !F.scanOn && has(errText, "malformed discovery event") &&
          has(outText, "malformed=1") && has(outText, "name=\"Peer\""), "malformed report: scan disabled, peers kept, exit 4");

    radio_model(); script_le(); F.script[1].stale = 1;
    check(run("le-scan --seconds 2") == BSBT_EXIT_PROTOCOL && sent(0x200c) == 2 && !F.scanOn && has(errText, "packet from generation"),
          "stale-generation event mid-window: scan still disabled");

    radio_model(); script_le(); F.interruptAfterWaits = 30;
    check(run("le-scan") == BSBT_EXIT_TRANSPORT && sent(0x200c) == 2 && !F.scanOn && has(errText, "interrupted: disabling") &&
          F.now < 1000 + 5000, "interrupt ends the window and disables scanning");
    radio_model(); F.silentOpcode = 0x0c01; F.interruptAfterWaits = 3;
    check(run("le-scan") == BSBT_EXIT_TRANSPORT && F.submittedCount == 2 && has(errText, "interrupted\n"),
          "interrupt before the radio is on: no further commands");

    radio_model(); F.statusOpcode = 0x200c; F.statusValue = 0x0c;
    check(run("le-scan") == BSBT_EXIT_HCI && sent(0x200c) == 1 && has(errText, "Command Disallowed"), "failed enable owes no disable");
    radio_model(); F.silentOpcode = 0x200c;
    check(run("le-scan --timeout-ms 2500") == BSBT_EXIT_TIMEOUT && sent(0x200c) == 1 && has(errText, "earlier command is unanswered"),
          "unanswered enable: no second command (MaxInFlight)");
    radio_model(); F.statusOpcode = 0x0c01; F.statusValue = 0x12;
    check(run("le-scan") == BSBT_EXIT_HCI && F.submittedCount == 2, "Set Event Mask failure stops before LE commands");
    radio_model(); F.statusOpcode = 0x200b; F.statusValue = 0x12;
    check(run("le-scan") == BSBT_EXIT_HCI && !sent(0x2041) && !sent(0x200c), "only Command Disallowed selects extended commands");
    radio_model(); F.csOpcode = 0x2001;
    check(run("le-scan") == BSBT_EXIT_HCI && has(outText, "command_status status=0x01"), "Command Status failure for a Complete command");
    radio_model(); F.shortOpcode = 0x200b;
    check(run("le-scan") == BSBT_EXIT_PROTOCOL && !sent(0x200c), "wrong-length Command Complete rejected");
}

static void test_inquiry(void) {
    radio_model();
    uint8_t e[260];
    uint8_t rr[17] = {0x22, 15, 1};
    put_addr(rr + 3, 0xe2); rr[11] = 0x04; rr[12] = 0x01; rr[13] = 0x24; rr[16] = (uint8_t)-70;
    add_script(rr, 17, 500);
    size_t n = eir_result(e, 0xe4, "\x0b\x09Linux-Peer", 12, -55); add_script(e, n, 600);
    F.inquiryCompleteDelay = 9000;
    check(run("inquiry") == 0, "inquiry succeeds");
    const uint16_t seq[] = {0x0c03, 0x0c01, 0x0c45, 0x0401};
    check(ops_are(seq, 4) && params_are(1, EVENT_MASK, 8) && params_are(2, "\x02", 1) && params_are(3, "\x33\x8b\x9e\x08\x00", 5),
          "inquiry: reset, event mask, inquiry mode 2, GIAC length 8");
    check(!F.cancels && has(outText, "inquiry_complete status=0x00") &&
          has(outText, "bredr_peer addr=15:14:13:12:11:E2 rssi=-70 reports=1 class=0x240104") &&
          has(outText, "bredr_peer addr=15:14:13:12:11:E4 rssi=-55 reports=1 class=0x5a020c name=\"Linux-Peer\" name_type=complete") &&
          has(outText, "inquiry peers=2 reports=2 malformed=0"), "inquiry results and completion");

    radio_model(); F.inquiryCompleteDelay = 100;
    check(run("inquiry --seconds 30") == 0 && params_are(3, "\x33\x8b\x9e\x17\x00", 5), "30 s is Inquiry_Length 23");
    radio_model();
    check(run("inquiry --seconds 1") == BSBT_EXIT_TIMEOUT && sent(0x0402) == 1 && F.cancels == 1 && !F.inquiryOn &&
          F.now >= 1000 + 1280 + BSBT_INQUIRY_MARGIN_MS && has(errText, "no Inquiry Complete"), "missing Inquiry Complete: cancelled, exit 5");
    radio_model(); F.interruptAfterWaits = 30;
    check(run("inquiry") == BSBT_EXIT_TRANSPORT && F.cancels == 1 && !F.inquiryOn, "interrupt cancels the inquiry");
    radio_model(); F.statusOpcode = 0x0401; F.statusValue = 0x0c;
    check(run("inquiry") == BSBT_EXIT_HCI && !sent(0x0402), "rejected inquiry owes no cancel");
    radio_model(); F.inquiryCompleteDelay = 100; F.inquiryCompleteStatus = 0x03;
    check(run("inquiry") == BSBT_EXIT_HCI && !sent(0x0402) && has(outText, "inquiry_complete status=0x03"), "Inquiry Complete error");
    radio_model(); F.inquiryCompleteDelay = 900;
    rr[1] = 14; add_script(rr, 16, 100);
    check(run("inquiry") == BSBT_EXIT_PROTOCOL && !sent(0x0402) && has(outText, "malformed=1"), "malformed inquiry result: exit 4");
}

static void test_le_advertise(void) {
    radio_model();
    const uint64_t start = F.now;
    check(run("le-advertise") == 0, "le-advertise succeeds");
    const uint16_t seq[] = {0x0c03, 0x0c01, 0x1009, 0x2006, 0x2008, 0x200a, 0x200a};
    check(ops_are(seq, 7) && params_are(1, EVENT_MASK, 8), "le-advertise legacy sequence");
    check(params_are(3, "\xa0\x00\xf0\x00\x03\x00\x00\x00\x00\x00\x00\x00\x00\x07\x00", 15), "ADV_NONCONN_IND parameters");
    uint8_t data[32] = {15, 0x02, 0x01, 0x06, 0x0b, 0x09, 'B', 'i', 'g', 'S', 'u', 'r', 'f', '-', 'B', 'T'};
    check(params_are(4, data, 32) && params_are(5, "\x01", 1) && params_are(6, "\x00", 1) && !F.advOn,
          "Flags + Complete Local Name, enable, disable");
    check(has(outText, "bd_addr=11:22:33:44:55:66") && has(outText, "le-advertise ok addr=11:22:33:44:55:66 seconds=20") &&
          F.now >= start + 20000 && F.now < start + 21000, "BD_ADDR printed, default 20 s");

    radio_model();
    check(run("le-advertise --seconds 60 --name ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 0 && F.submitted[4].packet[3] == 31 &&
          F.submitted[4].packet[7] == 27, "26-character name fills the 31 AD bytes; 60 s accepted");

    radio_model(); F.disallowLegacy = 1;
    check(run("le-advertise --seconds 2 --name Test") == 0, "extended advertising fallback succeeds");
    const uint16_t ext[] = {0x0c03, 0x0c01, 0x1009, 0x2006, 0x2036, 0x2037, 0x2039, 0x2039};
    check(ops_are(ext, 8) && params_are(4, "\x00\x10\x00\xa0\x00\x00\xf0\x00\x00\x07\x00\x00\x00\x00\x00\x00\x00\x00\x00\x7f\x01\x00\x01\x00\x00", 25) &&
          params_are(5, "\x00\x03\x01\x09\x02\x01\x06\x05\x09Test", 13) && params_are(6, "\x01\x01\x00\x00\x00\x00", 6) &&
          params_are(7, "\x00\x01\x00\x00\x00\x00", 6) && !F.advOn && has(outText, "selected_tx_power=9 dBm"),
          "extended advertising sequence");

    radio_model(); memset(F.bdaddr, 0, 6);
    check(run("le-advertise --seconds 1") == 0 && has(outText, "warning: the controller reports BD_ADDR 00:00:00:00:00:00"), "zero BD_ADDR warned");
    radio_model(); F.interruptAfterWaits = 30;
    check(run("le-advertise") == BSBT_EXIT_TRANSPORT && sent(0x200a) == 2 && !F.advOn, "interrupt disables advertising");
    radio_model(); F.statusOpcode = 0x2008; F.statusValue = 0x12;
    check(run("le-advertise") == BSBT_EXIT_HCI && !sent(0x200a), "advertising data failure: never enabled");
    radio_model(); F.shortOpcode = 0x1009;
    check(run("le-advertise") == BSBT_EXIT_PROTOCOL && F.submittedCount == 3, "short Read BD_ADDR rejected");
    radio_model(); F.silentOpcode = 0x200a;
    check(run("le-advertise --timeout-ms 2500") == BSBT_EXIT_TIMEOUT && sent(0x200a) == 1, "unanswered enable: no disable");
}

static void flex_controls(void) {
    reset_model(); flexCalls = 0; flexResult = 0;
    check(run("flex-status") == 0 && flexCalls == 1 && flexOperation == BSBT_FLEX_CONTROL_STATUS &&
          flexValue == 0 && has(outText, "daemon response"), "passive Flex status delivered");
    check(run("flex-latency 0") == 0 && flexCalls == 2 && flexOperation == BSBT_FLEX_CONTROL_LATENCY && flexValue == 0, "runtime latency zero delivered");
    check(run("flex-latency 4") == 0 && flexCalls == 3 && flexValue == 4, "runtime latency four delivered");
    check(run("flex-honor-peer-params on") == 0 && flexOperation == BSBT_FLEX_CONTROL_HONOR_PEER && flexValue == 1, "honor peer on delivered");
    check(run("flex-honor-peer-params off") == 0 && flexValue == 0, "honor peer off delivered");
    unsigned calls = flexCalls;
    check(run("flex-status extra") == BSBT_EXIT_USAGE && run("flex-latency 3") == BSBT_EXIT_USAGE &&
          run("flex-latency 4 extra") == BSBT_EXIT_USAGE && run("flex-honor-peer-params 1") == BSBT_EXIT_USAGE &&
          flexCalls == calls, "invalid controls never delivered");
    F.euid = 501;
    check(run("flex-status") == BSBT_EXIT_NOT_ROOT && flexCalls == calls, "root-only passive status");
    F.euid = 0; flexResult = BSBT_EXIT_HCI;
    check(run("flex-latency 0") == BSBT_EXIT_HCI, "controller rejection reaches operator");
    flexResult = BSBT_EXIT_TIMEOUT;
    check(run("flex-latency 4") == BSBT_EXIT_TIMEOUT, "runtime timeout reaches operator");
    check(!F.opens && !F.closes, "runtime commands never open, bind, or close kernel client");
    flexResult = 0;
}
int main(void) {
    flex_controls();
    test_bridge();
    test_parsing();
    test_root();
    test_status();
    test_reset();
    test_version();
    test_session_failures();
    test_accept_cmd_events();
    test_reports();
    test_le_scan();
    test_inquiry();
    test_le_advertise();
    printf("PASS BTControlTests checks=%u\n", checks);
    return 0;
}
