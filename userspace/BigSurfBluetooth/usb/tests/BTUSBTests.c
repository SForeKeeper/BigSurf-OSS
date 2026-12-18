/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SDK-native messages and a stateful CI boundary: no copied Apple layouts.
 * Endpoint preconditions follow IOUSBHostControllerInterfaceDefinitions.h and
 * IOUSBHostCIEndpointStateMachine.h in the build SDK: Paused on creation,
 * Active-only buffer access, Halted after an unsuccessful completion, and
 * command-specific Pause/Reset/Update/SetNext preconditions.
 * This fake checks the core-to-CI contract. It cannot prove undocumented
 * framework behavior; BTUSBSDKTests.m independently checks the observed
 * NoResponse advancement/suppression and EndpointStopped handling. Controller,
 * port, and device inspection here deliberately checks identity/validity only.
 */
#include "BTUSBCore.h"
#include "BTUSBFlex.h"
#include "BTUSBFlexAttempt.h"
#include "BTUSBStore.h"
#include "FlexOracle.h"
#include <IOKit/IOReturn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static unsigned checks;
#define CHECK(x)                                                               \
  do {                                                                         \
    ++checks;                                                                  \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                  \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
#define TYPE(m) ((m)->control & IOUSBHostCIMessageControlType)
struct ep {
  int exists;
  IOUSBHostCIEndpointState state;
  const IOUSBHostCIMessage *next;
  unsigned completions, responses, advances;
  uint32_t length;
  IOUSBHostCIMessageStatus status;
};
struct record {
  uint8_t b[BSBT_MAX_RECORD];
  uint32_t n;
};
struct fake {
  struct ep ep[256];
  int interrupt, device, connected, powered, closes, bound, opened, mapped;
  int openFailures, bindFailures, bindError, submitError, statusError;
  unsigned submits, attempts, busy, noResources, transportState, powerCalls, binds;
  uint32_t lastError;
  const char *stage; /* kernel LastStage property; NULL = absent */
  uint64_t onlineAt; /* startupMode 5/6: when the firmware start ends */
  uint64_t now, gen, token;
  uint8_t submitted[4096];
  size_t submittedLength;
  struct record q[1024];
  unsigned head, tail;
  int registryBusy;     /* #793 double: I/O Registry busy (IOKitWaitQuiet would wait) */
  unsigned wakes;
  unsigned hostRestarts; /* #793 double: bluetoothd restarts requested */
};
static struct fake F;
static int startOffline, startupMode, startupExpected;
static unsigned startupInitialState;
static int testNotificationDriven;
static int testService, testMaxSeconds;
static const char *testStateRoot;
static int startupOpenFailures, startupBindFailures, startupBindError;
/* startupMode 5: the firmware start takes testStartMs (kernel stages iml,
 * operational download, online). 6: the first start fails at its boot wait
 * after testStartMs, the re-armed start succeeds testStartMs later. */
static uint64_t testStartMs, testInterruptAt;
static void p32(uint8_t *b, unsigned o, uint32_t v) {
  for (unsigned i = 0; i < 4; i++)
    b[o + i] = (uint8_t)(v >> (8 * i));
}
static void p64(uint8_t *b, unsigned o, uint64_t v) {
  for (unsigned i = 0; i < 8; i++)
    b[o + i] = (uint8_t)(v >> (8 * i));
}
static uint64_t g64(const uint8_t *b, unsigned o) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--)
    v = (v << 8) | b[o + i];
  return v;
}
static void record(unsigned kind, unsigned type, const uint8_t *b, unsigned n,
                   uint64_t token, uint64_t gen) {
  CHECK(F.tail < 1024);
  struct record *r = &F.q[F.tail++];
  memset(r, 0, sizeof(*r));
  p32(r->b, 0, 1);
  p32(r->b, 4, kind);
  p64(r->b, 8, gen);
  p64(r->b, 16, token);
  p32(r->b, 24, type);
  p32(r->b, 28, n);
  if (n)
    memcpy(r->b + 40, b, n);
  r->n = 40 + n;
}
static int inspect(void *c, const IOUSBHostCIMessage *m) {
  (void)c;
  return !!(m->control & IOUSBHostCIMessageControlValid);
}
static int respond(void *c, const IOUSBHostCIMessage *m,
                   IOUSBHostCIMessageStatus s) {
  (void)c;
  (void)m;
  CHECK(s == IOUSBHostCIMessageStatusSuccess);
  return 1;
}
static int frame(void *c, const IOUSBHostCIMessage *m,
                 IOUSBHostCIMessageStatus s, uint64_t f, uint64_t t) {
  (void)f;
  (void)t;
  return respond(c, m, s);
}
static void power(void *c, unsigned p, int v) {
  (void)c;
  CHECK(p == 1);
  F.powered = v;
}
static void connect_port(void *c, unsigned p, int v) {
  (void)c;
  CHECK(p == 1);
  F.connected = v;
}
static int link_port(void *c, unsigned p, IOUSBHostCILinkState s,
                     IOUSBHostCIDeviceSpeed speed, int inhibit) {
  (void)c;
  (void)s;
  (void)speed;
  (void)inhibit;
  CHECK(p == 1);
  return 1;
}
static int devcreate(void *c, const IOUSBHostCIMessage *m,
                     IOUSBHostCIMessageStatus s, unsigned a) {
  CHECK(a == 1);
  CHECK(!F.device);
  F.device = 1;
  return respond(c, m, s);
}
static int devinspect(void *c, unsigned a, const IOUSBHostCIMessage *m) {
  CHECK(a == 1 && F.device);
  return inspect(c, m);
}
static int devrespond(void *c, unsigned a, const IOUSBHostCIMessage *m,
                      IOUSBHostCIMessageStatus s) {
  CHECK(a == 1 && F.device);
  return respond(c, m, s);
}
static void devrelease(void *c, unsigned a) {
  (void)c;
  CHECK(a == 1 && F.device);
  F.device = 0;
}
static int epcreate(void *c, const IOUSBHostCIMessage *m,
                    IOUSBHostCIMessageStatus s) {
  unsigned e = (m->data0 >> 8) & 255;
  CHECK(!F.ep[e].exists);
  F.ep[e].exists = 1;
  F.ep[e].state = IOUSBHostCIEndpointStatePaused;
  return respond(c, m, s);
}
static int epinspect(void *c, unsigned a, unsigned e,
                     const IOUSBHostCIMessage *m) {
  CHECK(a == 1 && F.ep[e].exists);
  unsigned t = TYPE(m);
  if (t == IOUSBHostCIMessageTypeEndpointReset)
    CHECK(F.ep[e].state == IOUSBHostCIEndpointStateHalted);
  if (t == IOUSBHostCIMessageTypeEndpointPause)
    CHECK(F.ep[e].state == IOUSBHostCIEndpointStateActive);
  if (t == IOUSBHostCIMessageTypeEndpointUpdate ||
      t == IOUSBHostCIMessageTypeEndpointSetNextTransfer)
    CHECK(F.ep[e].state == IOUSBHostCIEndpointStatePaused);
  return inspect(c, m);
}
static int eprespond(void *c, unsigned a, unsigned e,
                     const IOUSBHostCIMessage *m, IOUSBHostCIMessageStatus s) {
  (void)c;
  CHECK(a == 1);
  if (s == IOUSBHostCIMessageStatusSuccess) {
    unsigned t = TYPE(m);
    if (t == IOUSBHostCIMessageTypeEndpointReset ||
        t == IOUSBHostCIMessageTypeEndpointPause)
      F.ep[e].state = IOUSBHostCIEndpointStatePaused;
    if (t == IOUSBHostCIMessageTypeEndpointSetNextTransfer)
      F.ep[e].next = (void *)(uintptr_t)m->data1;
  }
  return 1;
}
static void eprelease(void *c, unsigned a, unsigned e) {
  (void)c;
  CHECK(a == 1 && F.ep[e].exists);
  F.ep[e].exists = 0;
  F.ep[e].state = IOUSBHostCIEndpointStateDestroyed;
}
static int bell(void *c, unsigned a, unsigned e, IOUSBHostCIDoorbell b) {
  (void)c;
  (void)b;
  CHECK(a == 1 && F.ep[e].exists);
  if (F.ep[e].state == IOUSBHostCIEndpointStateHalted)
    return 0;
  F.ep[e].state = IOUSBHostCIEndpointStateActive;
  return 1;
}
static IOUSBHostCIEndpointState state(void *c, unsigned a, unsigned e) {
  (void)c;
  CHECK(a == 1);
  return F.ep[e].state;
}
static const IOUSBHostCIMessage *current(void *c, unsigned a, unsigned e) {
  (void)c;
  CHECK(a == 1 && F.ep[e].state == IOUSBHostCIEndpointStateActive);
  const IOUSBHostCIMessage *m = F.ep[e].next;
  while (m && (m->control & IOUSBHostCIMessageControlValid) &&
         TYPE(m) == IOUSBHostCIMessageTypeLink)
    m = (void *)(uintptr_t)m->data1;
  F.ep[e].next = m;
  return m && (m->control & IOUSBHostCIMessageControlValid) ? m : NULL;
}
static int complete(void *c, unsigned a, unsigned e,
                    const IOUSBHostCIMessage *m, IOUSBHostCIMessageStatus s,
                    uint32_t n) {
  (void)c;
  CHECK(a == 1 && F.ep[e].state == IOUSBHostCIEndpointStateActive);
  const IOUSBHostCIMessage *cursor = F.ep[e].next;
  while (cursor != m) {
    CHECK(cursor && (cursor->control & IOUSBHostCIMessageControlValid));
    if (TYPE(cursor) == IOUSBHostCIMessageTypeLink) {
      cursor = (void *)(uintptr_t)cursor->data1;
      continue;
    }
    CHECK(cursor->control & IOUSBHostCIMessageControlNoResponse);
    ++F.ep[e].advances;
    ++cursor;
  }
  ++F.ep[e].advances;
  if (m->control & IOUSBHostCIMessageControlNoResponse) {
    F.ep[e].next = m + 1;
    return 0; /* Observed with the real SDK class in BTUSBSDKTests.m. */
  }
  F.ep[e].completions++;
  if (!(m->control & IOUSBHostCIMessageControlNoResponse))
    F.ep[e].responses++;
  F.ep[e].length = n;
  F.ep[e].status = s;
  F.ep[e].next = m + 1;
  if (s != IOUSBHostCIMessageStatusSuccess &&
      TYPE(m) != IOUSBHostCIMessageTypeIsochronousTransfer)
    F.ep[e].state = IOUSBHostCIEndpointStateHalted;
  return 1;
}
static void nowframe(void *c, uint64_t *f, uint64_t *t) {
  (void)c;
  *f = F.now;
  *t = F.now * 1000000;
}
static void request_wake(void *ctx, uint64_t generation) {
  (void)ctx;
  CHECK(generation == F.gen);
  ++F.wakes;
}
static unsigned uid(void *c) {
  (void)c;
  return 0;
}
static int openio(void *c, uint32_t t) {
  (void)c;
  CHECK(t == 1);
  if (F.openFailures) {
    --F.openFailures;
    return kIOReturnNotFound;
  }
  CHECK(!F.opened);
  F.opened = 1;
  return 0;
}
static void closeio(void *c) {
  (void)c;
  if (F.opened) {
    CHECK(!F.connected);
    F.closes++;
    F.opened = F.bound = 0;
  }
}
static int mapio(void *c) {
  (void)c;
  CHECK(F.opened);
  F.mapped = 1;
  return 0;
}
static int callio(void *c, uint32_t sel, const void *in, size_t n, void *out,
                  size_t *z) {
  (void)c;
  if (sel == BSBT_SELECTOR_STATUS) {
    if (F.statusError) return F.statusError;
    CHECK(*z >= 32);
    memset(out, 0, 32);
    p32(out, 0, 1);
    p32(out, 4, F.transportState);
    p64(out, 8, F.gen);
    p32(out, 16, 1);
    p32(out, 20, 1);
    p32(out, 28, F.lastError);
    *z = 32;
    return 0;
  }
  if (sel == BSBT_SELECTOR_BIND) {
    CHECK(F.mapped);
    if (F.bindFailures) {
      --F.bindFailures;
      return F.bindError ? F.bindError : kIOReturnExclusiveAccess;
    }
    F.bound = 1;
    ++F.binds;
    return 0;
  }
  if (sel == BSBT_SELECTOR_SUBMIT) {
    F.attempts++;
    if (F.submitError) return F.submitError;
    if (F.busy) {
      F.busy--;
      return kIOReturnBusy;
    }
    if (F.noResources) {
      F.noResources--;
      return kIOReturnNoResources;
    }
    CHECK(n <= 4096);
    F.submits++;
    memcpy(F.submitted, in, n);
    F.submittedLength = n;
    F.token = g64(in, 16);
    return 0;
  }
  CHECK(sel == BSBT_SELECTOR_POWER);
  F.powerCalls++;
  if (startupMode != 3)
    F.transportState = BSBT_STATE_STARTING;
  if ((startupMode == 5 || startupMode == 6) && !F.onlineAt) {
    F.onlineAt = F.now + testStartMs;
    F.stage = "iml-secure-download";
  }
  return 0;
}
static int dequeue(void *c, uint8_t *b, uint32_t *n) {
  (void)c;
  if (F.head == F.tail)
    return 0;
  struct record *r = &F.q[F.head++];
  CHECK(*n >= r->n);
  memcpy(b, r->b, r->n);
  *n = r->n;
  return 1;
}
static uint64_t now(void *c) {
  (void)c;
  return F.now;
}
static int registry_busy(void *c) {
  (void)c;
  return F.registryBusy;
}
static int restart_host(void *c) {
  (void)c;
  ++F.hostRestarts;
  return 1;
}
static int interrupted(void *c) {
  (void)c;
  return F.interrupt;
}
static int readprops(void *c, const char *const *keys, size_t keyCount, struct bsbt_prop *props, size_t capacity,
                     size_t *count) {
  (void)c;
  CHECK(keys && keyCount == 1 && !strcmp(keys[0], "LastStage") && capacity >= 1);
  *count = 0;
  if (!F.stage)
    return -1; /* service absent: registry read fails */
  memset(props, 0, sizeof(*props));
  snprintf(props->name, sizeof(props->name), "LastStage");
  props->kind = BSBT_PROP_STRING;
  snprintf(props->string, sizeof(props->string), "%s", F.stage);
  *count = 1;
  return 0;
}
static void waitio(void *c, unsigned n) {
  (void)c;
  F.now += n;
  if (startupMode == 1 && F.now >= 50)
    F.interrupt = 1;
  if (testInterruptAt && F.now >= testInterruptAt)
    F.interrupt = 1;
  if (startupMode == 5 || startupMode == 6) {
    if (!F.onlineAt)
      return;
    uint64_t began = F.onlineAt - testStartMs;
    if (F.now >= F.onlineAt && startupMode == 6 && F.powerCalls == 1) {
      F.transportState = BSBT_STATE_FAILED; /* boot-timeout-no-bootup-event */
      F.lastError = kIOReturnTimeout;
      F.stage = "operational-boot-and-d0";
      F.onlineAt = 0;
    } else if (F.now >= F.onlineAt) {
      F.transportState = BSBT_STATE_ONLINE;
      F.stage = "persistent-hci-online";
    } else if (F.now >= began + testStartMs / 2) {
      F.stage = startupMode == 6 && F.powerCalls == 1 ? "operational-boot-and-d0" : "operational-secure-download";
    }
    return;
  }
  if (startupMode == 4 && F.powerCalls)
    F.transportState = BSBT_STATE_FAILED;
  else if (startupMode != 2 && F.powerCalls && F.now >= 100)
    F.transportState = BSBT_STATE_ONLINE;
}
static FILE *testLog;
static int testVerbose;
static int testCompatScanFilter;
static int testCompatStaticRandom;
static struct btusb *setup(int dummy) {
  memset(&F, 0, sizeof(F));
  F.gen = 7;
  F.openFailures = startupOpenFailures;
  F.bindFailures = startupBindFailures;
  F.bindError = startupBindError;
  F.transportState = startupInitialState ? startupInitialState
                                         : (startOffline ? BSBT_STATE_STOPPED
                                                         : BSBT_STATE_ONLINE);
  struct btusb_ci ci = {.controller_inspect = inspect,
                        .controller_respond = respond,
                        .controller_respond_frame = frame,
                        .port_inspect = inspect,
                        .port_respond = respond,
                        .port_set_powered = power,
                        .port_set_connected = connect_port,
                        .port_update_link = link_port,
                        .device_create = devcreate,
                        .device_inspect = devinspect,
                        .device_respond = devrespond,
                        .device_release = devrelease,
                        .endpoint_create = epcreate,
                        .endpoint_inspect = epinspect,
                        .endpoint_respond = eprespond,
                        .endpoint_release = eprelease,
                        .endpoint_doorbell = bell,
                        .endpoint_state = state,
                        .endpoint_current = current,
                        .endpoint_complete = complete,
                        .frame_now = nowframe,
                        .registry_busy = registry_busy,
                        .restart_host_stack = restart_host,
                        .request_runtime_wake = request_wake};
  struct bsbt_io io = {.euid = uid,
                       .open = openio,
                       .close = closeio,
                       .call = callio,
                       .map_queue = mapio,
                       .dequeue = dequeue,
                       .now_ms = now,
                       .wait = waitio,
                       .interrupted = interrupted,
                       .read_properties = readprops};
  struct btusb_options o = {.dummy = dummy,
                            .verbose = testVerbose,
                            .compatScanFilter = testCompatScanFilter,
                            .compatStaticRandom = testCompatStaticRandom || testService,
                            .notificationDriven = testNotificationDriven,
                            .service = testService,
                            .vid = 0x8087,
                            .pid = 0x0037,
                            .maxSeconds = testMaxSeconds ? (unsigned)testMaxSeconds : 120,
                            .stateRoot = testStateRoot};
  struct btusb *u = btusb_create(&o, &ci, &io, testLog);
  CHECK(u);
  CHECK(btusb_start(u) == startupExpected);
  if (startupExpected == 0 && !startupMode)
    btusb_controller_ready(u, "test");
  return u;
}
static void command(struct btusb *u, unsigned t, unsigned e, uint64_t d) {
  IOUSBHostCIMessage m = {.control = t | IOUSBHostCIMessageControlValid,
                          .data0 = 1 | (e << 8),
                          .data1 = d};
  btusb_command(u, &m);
}
static void enumerate(struct btusb *u) {
  command(u, IOUSBHostCIMessageTypeControllerPowerOn, 0, 0);
  command(u, IOUSBHostCIMessageTypeControllerStart, 0, 0);
  command(u, IOUSBHostCIMessageTypePortPowerOn, 0, 0);
  command(u, IOUSBHostCIMessageTypePortReset, 0, 0);
  command(u, IOUSBHostCIMessageTypeDeviceCreate, 0, 0);
  for (unsigned i = 0; i < 4; i++) {
    unsigned e = (unsigned[]){0, 0x81, 0x82, 2}[i];
    command(u, IOUSBHostCIMessageTypeEndpointCreate, e, 0);
  }
}
static IOUSBHostCIMessage msg(unsigned t, void *b, unsigned n) {
  IOUSBHostCIMessage m = {.control = t | IOUSBHostCIMessageControlValid,
                          .data0 = n,
                          .data1 = (uint64_t)(uintptr_t)b};
  return m;
}
static void ring(struct btusb *u, unsigned e, IOUSBHostCIMessage *m) {
  F.ep[e].next = m;
  IOUSBHostCIDoorbell d = 1 | (e << 8);
  btusb_doorbells(u, &d, 1);
}
static void control(struct btusb *u, unsigned req, unsigned val, unsigned idx,
                    unsigned bm, uint8_t *b, unsigned n) {
  IOUSBHostCIMessage m[4] = {0};
  m[0] = msg(IOUSBHostCIMessageTypeSetupTransfer, NULL, 0);
  m[0].data1 = (uint64_t)bm | ((uint64_t)req << 8) | ((uint64_t)val << 16) |
               ((uint64_t)idx << 32) | ((uint64_t)n << 48);
  unsigned j = 1;
  if (n)
    m[j++] = msg(IOUSBHostCIMessageTypeNormalTransfer, b, n);
  m[j] = msg(IOUSBHostCIMessageTypeStatusTransfer, NULL, 0);
  ring(u, 0, m);
  F.ep[0].next = NULL;
}
static void descriptors(void) {
  struct btusb_options o = {.vid = 0x8087, .pid = 0x0037};
  uint8_t b[256], want[256];
  const uint8_t dev[] = {18,   1,    0, 2, 0xe0, 1, 1, 64, 0x87,
                         0x80, 0x37, 0, 1, 0,    1, 2, 0,  1};
  CHECK(btusb_device_descriptor(&o, b, sizeof(b)) == 18);
  CHECK(!memcmp(b, dev, 18));
  size_t n = btusb_config_descriptor(&o, b, sizeof(b));
  CHECK(n == 177);
  unsigned at = 0;
  const uint8_t head[] = {9, 2,    177, 0,  2, 1, 0, 0x80, 50, 9,  4,  0, 0,
                          3, 0xe0, 1,   1,  0, 7, 5, 0x81, 3,  16, 0,  1, 7,
                          5, 0x82, 2,   64, 0, 0, 7, 5,    2,  2,  64, 0, 0};
  memcpy(want, head, sizeof(head));
  at = sizeof(head);
  for (unsigned alt = 0; alt < 6; alt++) {
    uint8_t z = (uint8_t[]){0, 9, 17, 25, 33, 49}[alt];
    uint8_t d[] = {9, 4,    1, (uint8_t)alt,
                   2, 0xe0, 1, 1,
                   0, 7,    5, 0x83,
                   1, z,    0, 1,
                   7, 5,    3, 1,
                   z, 0,    1};
    memcpy(want + at, d, sizeof(d));
    at += sizeof(d);
  }
  CHECK(at == n);
  CHECK(!memcmp(b, want, n));
  for (unsigned cap = 0; cap < n; cap++)
    CHECK(btusb_config_descriptor(&o, b, cap) == 0);
  const char *product = "BigSurf BE201 PCIe Bluetooth bridge (synthetic USB)";
  n = btusb_string_descriptor(&o, 2, b, sizeof(b));
  CHECK(n == 2 + 2 * strlen(product));
  CHECK(b[0] == n && b[1] == 3);
  for (size_t i = 0; i < strlen(product); ++i) {
    CHECK(b[2 + 2 * i] == (uint8_t)product[i]);
    CHECK(b[3 + 2 * i] == 0);
  }
  o.dummy = 1;
  CHECK(btusb_config_descriptor(&o, b, sizeof(b)) == 18);
  CHECK(b[4] == 1 && b[14] == 0xff);
  for (unsigned i = 0; i < 3; i++) {
    n = btusb_string_descriptor(&o, i, b, sizeof(b));
    CHECK(n && b[0] == n && b[1] == 3);
    for (unsigned cap = 0; cap < n; cap++)
      CHECK(!btusb_string_descriptor(&o, i, b, cap));
  }
  CHECK(!btusb_string_descriptor(&o, 3, b, sizeof(b)));
}

static void finish_closes(struct btusb *u, int closes) {
  btusb_request_stop(u, 0, "test");
  if (F.device)
    command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
  btusb_transport_close(u);
  btusb_destroy(u);
  CHECK(F.closes == closes && !F.opened && !F.bound && !F.device);
  for (unsigned e = 0; e < 256; ++e)
    CHECK(!F.ep[e].exists);
}
static void finish(struct btusb *u) { finish_closes(u, 1); }
static void txdone(struct btusb *u) {
  record(2, 0, NULL, 0, F.token, F.gen);
  btusb_transport_ready(u);
}
static void control_parameter_logging(void) {
  const unsigned opcodes[] = {0x200b, 0x200c, 0x2041, 0x2042, 0x2006, 0x200a, 0x2036, 0x2039,
                              0x2008, 0x2019, 0x040b, 0x1001, 0x0c11, 0x2017,
                              0x201a, 0x042e, 0x0430, 0x0433, 0x2025, 0x2027,
                              0x202e, 0xfc01};
  for (int verbose = 0; verbose <= 1; ++verbose) {
    for (unsigned i = 0; i < sizeof(opcodes) / sizeof(opcodes[0]); ++i) {
      testLog = tmpfile(); CHECK(testLog); testVerbose = verbose;
      struct btusb *u = setup(0); enumerate(u);
      uint8_t cmd[] = {(uint8_t)opcodes[i], (uint8_t)(opcodes[i] >> 8), 2, 1, 2};
      control(u, 0, 0, 0, 0x21, cmd, sizeof(cmd));
      CHECK(F.submits == 1);
      CHECK(F.submitted[BSBT_SUBMIT_HEADER_SIZE + 3] == 1);
      CHECK(F.submitted[BSBT_SUBMIT_HEADER_SIZE + 4] == 2);
      finish(u);
      rewind(testLog); char log[16384];
      size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
      char expected[64];
      int redacted = i == 9 || i == 10 || (i >= 12 && i <= 19) || i == 21;
      (void)snprintf(expected, sizeof(expected), redacted ?
                     "HCI params 0x%04x plen=2 redacted\n" :
                     "HCI params 0x%04x 01 02\n", opcodes[i]);
      const char *line = strstr(log, expected);
      CHECK(line != NULL);
      if (line) CHECK(!strstr(line + 1, "HCI params"));
      else CHECK(!strstr(log, "HCI params"));
      fclose(testLog); testLog = NULL; testVerbose = 0;
    }
  }
  /* Maximum legal HCI parameter length is capped at 32 bytes. */
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0); enumerate(u);
  uint8_t cmd[258] = {0x41, 0x20, 255};
  memset(cmd + 3, 0x7a, 255);
  control(u, 0, 0, 0, 0x21, cmd, sizeof(cmd));
  CHECK(F.submits == 1);
  finish(u);
  rewind(testLog); char log[4096];
  size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  const char *line = strstr(log, "HCI params 0x2041"); CHECK(line);
  line += strlen("HCI params 0x2041");
  for (unsigned i = 0; i < 32; ++i) { CHECK(!strncmp(line, " 7a", 3)); line += 3; }
  CHECK(!strncmp(line, " (truncated plen=255 shown=32)\n", strlen(" (truncated plen=255 shown=32)\n")));
  fclose(testLog); testLog = NULL;
}
static int static_address_valid(const uint8_t a[6]) {
  if ((a[5] & 0xc0) != 0xc0)
    return 0;
  unsigned nonzero = a[5] & 0x3f, notone = (a[5] & 0x3f) != 0x3f;
  for (unsigned i = 0; i < 5; ++i) {
    nonzero |= a[i];
    notone |= a[i] != 0xff;
  }
  return nonzero && notone;
}
static void static_address_text(const uint8_t a[6], char out[18]) {
  (void)snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
                 a[5], a[4], a[3], a[2], a[1], a[0]);
}
static void submitted_static_address(uint8_t a[6]) {
  const uint8_t *p = F.submitted + BSBT_SUBMIT_HEADER_SIZE;
  CHECK(F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + 9);
  CHECK(p[0] == 5 && p[1] == 0x20 && p[2] == 6);
  memcpy(a, p + 3, 6);
}
/* Queue the host's Reset, then its next command. The Reset is submitted; the
 * next command waits behind the reset sequence and any injected command. */
static void queue_reset(struct btusb *u, const uint8_t *next, unsigned n) {
  uint8_t reset[] = {3, 0x0c, 0};
  control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
  if (next)
    control(u, 0, 0, 0, 0x20, (uint8_t *)next, n);
}
static void complete_own_reset(struct btusb *u) {
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, F.token, F.gen);
  btusb_transport_ready(u);
  ++F.gen;
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0};
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, cc, sizeof(cc), 0, F.gen);
  btusb_transport_ready(u);
}
static void static_random_option(void) {
  FILE *err = tmpfile(); CHECK(err);
  struct btusb_options o;
  char *off[] = {"btusb"};
  char *on[] = {"btusb", "--compat-static-random"};
  char *raw[] = {"btusb", "--flex-raw-auto-connect"};
  char *old[] = {"btusb", "--compat-random-address"};
  CHECK(btusb_parse_options(1, off, &o, err) == 0 && !o.compatStaticRandom && !o.flexRawAutoConnect);
  CHECK(btusb_parse_options(2, on, &o, err) == 0 && o.compatStaticRandom);
  CHECK(btusb_parse_options(2, raw, &o, err) == 0 && o.flexRawAutoConnect);
  CHECK(btusb_parse_options(2, old, &o, err) == BSBT_EXIT_USAGE);
  fclose(err);
}
/* Format, stability and injection ordering: the injected 0x2005 is submitted
 * after the own-Reset completion and before the host's next command; its
 * Command Complete is consumed and never delivered. */
static void static_random_injection(void) {
  static const unsigned statuses[] = {0x00, 0x0c};
  for (unsigned k = 0; k < sizeof(statuses) / sizeof(statuses[0]); ++k) {
    testLog = tmpfile(); CHECK(testLog);
    testCompatStaticRandom = 1;
    struct btusb *u = setup(0); enumerate(u);
    uint8_t next[] = {1, 0x10, 0}, address[6] = {0}, again[6] = {0};
    for (unsigned cycle = 0; cycle < 2; ++cycle) {
      queue_reset(u, next, sizeof(next));
      unsigned before = F.submits;
      CHECK(before == 1 + 3 * cycle);
      complete_own_reset(u);
      CHECK(F.submits == before + 1);
      submitted_static_address(cycle ? again : address);
      CHECK(static_address_valid(cycle ? again : address));
      /* The real Reset completion remains host-visible. */
      uint8_t got[16];
      memset(got, 0xa5, sizeof(got));
      IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, got, sizeof(got)), {0}};
      ring(u, BTUSB_EVENT_EP, m);
      uint8_t resetcc[] = {0x0e, 4, 1, 3, 0x0c, 0};
      CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(resetcc) &&
            !memcmp(got, resetcc, sizeof(resetcc)));
      F.ep[BTUSB_EVENT_EP].next = NULL;
      txdone(u);
      CHECK(F.submits == before + 1);
      uint8_t cc[] = {0x0e, 4, 2, 5, 0x20, (uint8_t)statuses[k]};
      unsigned completions = F.ep[BTUSB_EVENT_EP].completions;
      record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, cc, sizeof(cc), 0, F.gen);
      btusb_transport_ready(u);
      CHECK(F.submits == before + 2);
      CHECK(F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + sizeof(next));
      CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, next, sizeof(next)));
      CHECK(F.ep[BTUSB_EVENT_EP].completions == completions);
      txdone(u);
    }
    CHECK(!memcmp(address, again, 6));
    finish(u);
    rewind(testLog); char log[8192];
    size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
    char text[18];
    static_address_text(address, text);
    CHECK(strstr(log, "HCI compat static random address ") != NULL);
    CHECK(strstr(log, text) != NULL);
    CHECK(strstr(log, statuses[k] ? "HCI compat injected 0x2005 status=0x0c"
                                  : "HCI compat injected 0x2005 status=0x00") != NULL);
    fclose(testLog); testLog = NULL; testCompatStaticRandom = 0;
  }
}
/* A host 0x2005 issued after Reset submission wins: no injected command is
 * sent, the host address is logged, and its reply stays host-visible. */
static void static_random_host_wins(void) {
  testLog = tmpfile(); CHECK(testLog);
  testCompatStaticRandom = 1;
  struct btusb *u = setup(0); enumerate(u);
  uint8_t host[] = {0x05, 0x20, 6, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
  uint8_t next[] = {1, 0x10, 0};
  queue_reset(u, host, sizeof(host));
  CHECK(F.submits == 1);
  complete_own_reset(u);
  CHECK(F.submits == 2);
  CHECK(F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + sizeof(host));
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, host, sizeof(host)));
  uint8_t got[16];
  memset(got, 0xa5, sizeof(got));
  IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, got, sizeof(got)), {0}};
  ring(u, BTUSB_EVENT_EP, m);
  uint8_t resetcc[] = {0x0e, 4, 1, 3, 0x0c, 0};
  CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(resetcc) &&
        !memcmp(got, resetcc, sizeof(resetcc)));
  F.ep[BTUSB_EVENT_EP].next = NULL;
  txdone(u);
  uint8_t reply[] = {0x0e, 4, 2, 5, 0x20, 0};
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, reply, sizeof(reply), 0, F.gen);
  btusb_transport_ready(u);
  memset(got, 0xa5, sizeof(got));
  ring(u, BTUSB_EVENT_EP, m);
  CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(reply) &&
        !memcmp(got, reply, sizeof(reply)));
  F.ep[BTUSB_EVENT_EP].next = NULL;
  /* The next command is forwarded directly; no injection replaces the host's. */
  control(u, 0, 0, 0, 0x20, next, sizeof(next));
  CHECK(F.submits == 3);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, next, sizeof(next)));
  txdone(u);
  finish(u);
  rewind(testLog); char log[8192];
  size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  CHECK(strstr(log, "HCI compat host 0x2005 address 66:55:44:33:22:11") != NULL);
  CHECK(strstr(log, "HCI compat inject 0x2005") == NULL);
  CHECK(strstr(log, "HCI compat injected 0x2005 status=") == NULL);
  fclose(testLog); testLog = NULL; testCompatStaticRandom = 0;
}
static void static_random_off(void) {
  testLog = tmpfile(); CHECK(testLog);
  testCompatStaticRandom = 0;
  struct btusb *u = setup(0); enumerate(u);
  uint8_t next[] = {1, 0x10, 0};
  queue_reset(u, next, sizeof(next));
  complete_own_reset(u);
  CHECK(F.submits == 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, next, sizeof(next)));
  txdone(u);
  finish(u);
  rewind(testLog); char log[4096];
  size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  CHECK(strstr(log, "HCI compat static random address") == NULL);
  CHECK(strstr(log, "HCI compat inject 0x2005") == NULL);
  fclose(testLog); testLog = NULL;
}
/* A generation change while the injected command is in flight clears it like
 * any other submission: no stale injection deadline fires. */
static void static_random_generation_change(void) {
  testLog = tmpfile(); CHECK(testLog);
  testCompatStaticRandom = 1;
  struct btusb *u = setup(0); enumerate(u);
  uint8_t next[] = {1, 0x10, 0};
  queue_reset(u, next, sizeof(next));
  complete_own_reset(u);
  CHECK(F.submits == 2);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen + 1);
  btusb_transport_ready(u);
  CHECK(!F.connected);
  int code = 0;
  CHECK(!btusb_finished(u, &code));
  F.now += BSBT_DEFAULT_TIMEOUT_MS + 1;
  btusb_tick(u);
  CHECK(!btusb_finished(u, &code));
  finish(u);
  fclose(testLog); testLog = NULL; testCompatStaticRandom = 0;
}
static void static_random_timeout(void) {
  testLog = tmpfile(); CHECK(testLog);
  testCompatStaticRandom = 1;
  struct btusb *u = setup(0); enumerate(u);
  uint8_t next[] = {1, 0x10, 0};
  queue_reset(u, next, sizeof(next));
  complete_own_reset(u);
  CHECK(F.submits == 2);
  F.now += BSBT_DEFAULT_TIMEOUT_MS + 1;
  btusb_tick(u);
  CHECK(!F.connected);
  int code = 0;
  F.now += BTUSB_TEARDOWN_GRACE_MS;
  CHECK(btusb_finished(u, &code) && code == BSBT_EXIT_TIMEOUT);
  finish(u);
  rewind(testLog); char log[4096];
  size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  CHECK(strstr(log, "random address injection timeout") != NULL);
  fclose(testLog); testLog = NULL; testCompatStaticRandom = 0;
}
static void scan_filter_option(void) {
  FILE *err = tmpfile(); CHECK(err);
  struct btusb_options options;
  char *off[] = {"btusb"};
  char *on[] = {"btusb", "--compat-scan-filter"};
  CHECK(btusb_parse_options(1, off, &options, err) == 0 && !options.compatScanFilter);
  CHECK(btusb_parse_options(2, on, &options, err) == 0 && options.compatScanFilter);
  fclose(err);
  static const struct { uint8_t bytes[16]; unsigned n, policy; int match; } cases[] = {
    {{0x0b,0x20,7,0,0xe0,1,0x30,0,1,1},10,9,1},
    {{0x0b,0x20,7,0,0xe0,1,0x30,0,1,0},10,9,0}, /* actual Surface trace */
    {{0x0b,0x20,7,0,0xe0,1,0x30,0,0,1},10,9,1},
    {{0x0b,0x20,7,0,0xe0,1,0x30,0,1,2},10,9,0},
    {{0x0b,0x20,6,0,0xe0,1,0x30,0,1},9,8,0},
    {{0x41,0x20,8,1,1,1,0,0xe0,1,0x30,0},11,4,1},
    {{0x41,0x20,8,1,1,4,0,0xe0,1,0x30,0},11,4,1},
    {{0x41,0x20,13,1,1,5,0,0xe0,1,0x30,0,0,0xe0,1,0x30,0},16,4,1},
    {{0x41,0x20,8,1,0,1,0,0xe0,1,0x30,0},11,4,0},
    {{0x41,0x20,8,1,1,5,0,0xe0,1,0x30,0},11,4,0}, /* wrong PHY length */
    {{0x41,0x20,8,1,1,2,0,0xe0,1,0x30,0},11,4,0}, /* invalid scan PHY */
    {{0x41,0x20,2,1,1},5,4,0},
    {{0x0c,0x20,2,1,2},5,4,0}, /* removed old rule stays removed when enabled */
  };
  for (int enabled = 0; enabled <= 1; ++enabled) {
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
      testLog = tmpfile(); CHECK(testLog); testCompatScanFilter = enabled;
      struct btusb *u = setup(0); enumerate(u);
      uint8_t input[16], expected[16];
      memcpy(input, cases[i].bytes, sizeof(input)); memcpy(expected, input, sizeof(input));
      if (enabled && cases[i].match) expected[cases[i].policy] = 0;
      control(u, 0, 0, 0, 0x21, input, cases[i].n);
      CHECK(F.submits == 1 && F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + cases[i].n);
      CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, expected, cases[i].n));
      CHECK(!memcmp(input, cases[i].bytes, sizeof(input)));
      txdone(u);
      uint8_t reply[] = {0x0e,4,1,input[0],input[1],0x12}, received[16] = {0};
      record(1,4,reply,sizeof(reply),0,F.gen); btusb_transport_ready(u);
      IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer,received,sizeof(received)),{0}};
      ring(u,BTUSB_EVENT_EP,m); CHECK(!memcmp(received,reply,sizeof(reply)));
      F.ep[BTUSB_EVENT_EP].next = NULL; finish(u);
      rewind(testLog); char log[4096]; size_t n = fread(log,1,sizeof(log)-1,testLog); log[n]=0;
      CHECK((strstr(log,"scanning_filter_policy 0x01->0x00") != NULL) == (enabled && cases[i].match));
      CHECK(!strstr(log,"filter_duplicates"));
      fclose(testLog); testLog = NULL; testCompatScanFilter = 0;
    }
  }
}
static void scan_enable_passthrough(void) {
  static const struct {
    uint8_t command[6];
    unsigned length;
    int rewritten;
  } cases[] = {
    {{0x0c, 0x20, 2, 0, 2}, 5, 0},
    {{0x0c, 0x20, 2, 1, 2}, 5, 0},
    {{0x0c, 0x20, 2, 0, 0}, 5, 0},
    {{0x0c, 0x20, 2, 0, 1}, 5, 0},
    {{0x0c, 0x20, 2, 1, 0}, 5, 0},
    {{0x0c, 0x20, 2, 1, 1}, 5, 0},
    {{0x0c, 0x20, 0}, 3, 0},
    {{0x0c, 0x20, 1, 2}, 4, 0},
    {{0x0c, 0x20, 3, 1, 2, 0xa5}, 6, 0},
    {{0x0b, 0x20, 2, 1, 2}, 5, 0},
    {{0x0c, 0xfc, 2, 1, 2}, 5, 0},
    {{0x0c, 0x20, 2, 0xa5, 2}, 5, 0}, /* Leave Scan_Enable to the controller. */
  };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    testLog = tmpfile(); CHECK(testLog); testVerbose = 0;
    struct btusb *u = setup(0); enumerate(u);
    uint8_t commandBytes[6], expected[6];
    memcpy(commandBytes, cases[i].command, sizeof(commandBytes));
    memcpy(expected, commandBytes, sizeof(expected));
    if (cases[i].rewritten) expected[4] = 1;
    control(u, 0, 0, 0, 0x21, commandBytes, cases[i].length);
    CHECK(F.submits == 1 && F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + cases[i].length);
    CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, expected, cases[i].length));
    CHECK(!memcmp(commandBytes, cases[i].command, sizeof(commandBytes)));
    txdone(u);
    uint8_t got[16] = {0};
    IOUSBHostCIMessage in[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, got, sizeof(got)), {0}};
    unsigned completions = F.ep[BTUSB_EVENT_EP].completions;
    ring(u, BTUSB_EVENT_EP, in);
    CHECK(F.ep[BTUSB_EVENT_EP].completions == completions); /* No synthetic reply. */
    uint8_t reply[] = {0x0e, 4, 2, commandBytes[0], commandBytes[1], i & 1 ? 0x12 : 0};
    record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, reply, sizeof(reply), 0, F.gen);
    btusb_transport_ready(u);
    CHECK(F.ep[BTUSB_EVENT_EP].completions == completions + 1);
    CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(reply) && !memcmp(got, reply, sizeof(reply)));
    F.ep[BTUSB_EVENT_EP].next = NULL;
    finish(u);
    rewind(testLog); char log[4096];
    size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
    const char *rewrite = strstr(log, "HCI compat 0x200c filter_duplicates 0x02->0x01\n");
    CHECK((rewrite != NULL) == cases[i].rewritten);
    if (rewrite) CHECK(!strstr(rewrite + 1, "HCI compat"));
    fclose(testLog); testLog = NULL;
  }
}
static void interface_commands(void) {
  for (int verbose = 0; verbose <= 1; ++verbose) {
    testLog = tmpfile();
    CHECK(testLog);
    testVerbose = verbose;
    struct btusb *u = setup(0);
    enumerate(u);
    uint8_t cmd[] = {1, 0x10, 0};
    control(u, 0, 0, 0, 0x21, cmd, sizeof(cmd));
    CHECK(F.submits == 1 && F.submittedLength == 35);
    CHECK(!memcmp(F.submitted + 32, cmd, sizeof(cmd)));
    CHECK(F.ep[0].status == IOUSBHostCIMessageStatusSuccess);
    txdone(u);
    control(u, 0, 0, 1, 0x21, cmd, sizeof(cmd));
    CHECK(F.submits == 1);
    CHECK(F.ep[0].status == IOUSBHostCIMessageStatusStallError);
    finish(u);
    rewind(testLog);
    char log[16384];
    size_t n = fread(log, 1, sizeof(log) - 1, testLog);
    log[n] = 0;
    CHECK((strstr(log, "setup bmRequestType=") != NULL) == verbose);
    if (verbose) {
      CHECK(strstr(log, "setup bmRequestType=0x21 bRequest=0x00 wValue=0x0000 wIndex=0x0000 wLength=3"));
      CHECK(strstr(log, "setup bmRequestType=0x21 bRequest=0x00 wValue=0x0000 wIndex=0x0001 wLength=3"));
    }
    fclose(testLog);
    testLog = NULL;
    testVerbose = 0;
  }
}
static void enumeration_bytes(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  struct btusb_options o = {.vid = 0x8087, .pid = 0x0037};
  uint8_t want[256], got[256];
  for (unsigned d = 1; d <= 3; d++) {
    for (unsigned idx = 0; idx < (d == 3 ? 3u : 1u); idx++) {
      size_t n = d == 1 ? btusb_device_descriptor(&o, want, sizeof(want))
                 : d == 2
                     ? btusb_config_descriptor(&o, want, sizeof(want))
                     : btusb_string_descriptor(&o, idx, want, sizeof(want));
      for (unsigned requested = 1; requested <= n; requested++) {
        memset(got, 0xa5, sizeof(got));
        control(u, 6, (d << 8) | idx, 0, 0x80, got, requested);
        CHECK(!memcmp(got, want, requested));
        CHECK(got[requested] == 0xa5);
      }
    }
  }
  finish(u);
}
static void split_command(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t cmd[] = {1, 0x10, 0};
  IOUSBHostCIMessage m[6] = {
      msg(IOUSBHostCIMessageTypeSetupTransfer, NULL, 0),
      msg(IOUSBHostCIMessageTypeNormalTransfer, cmd, 1),
      msg(IOUSBHostCIMessageTypeNormalTransfer, NULL, 0),
      msg(IOUSBHostCIMessageTypeNormalTransfer, cmd + 1, 2),
      msg(IOUSBHostCIMessageTypeStatusTransfer, NULL, 0),
      {0}};
  m[0].data1 = 0x20 | ((uint64_t)3 << 48);
  m[1].control |= IOUSBHostCIMessageControlNoResponse;
  ring(u, 0, m);
  CHECK(F.submits == 1 && !memcmp(F.submitted + 32, cmd, 3));
  CHECK(F.ep[0].advances == 5 && F.ep[0].completions == 4 &&
        F.ep[0].responses == 4);
  F.ep[0].next = NULL;
  finish(u);
}
static void outbound(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t cmd[] = {1, 0x10, 0};
  F.busy = 2;
  control(u, 0, 0, 0, 0x20, cmd, 3);
  CHECK(F.attempts == 1 && F.submits == 0);
  F.now += 50;
  btusb_tick(u);
  CHECK(F.attempts == 2);
  F.now += 50;
  btusb_tick(u);
  CHECK(F.submits == 1);
  CHECK(F.submittedLength == 35 && !memcmp(F.submitted + 32, cmd, 3));
  control(u, 0, 0, 0, 0x20, cmd, 3);
  CHECK(F.submits == 1);
  txdone(u);
  CHECK(F.submits == 2);
  txdone(u);
  uint8_t refuse[] = {0x35, 0x0c, 1, 0};
  control(u, 0, 0, 0, 0x20, refuse, 4);
  CHECK(F.submits == 2);
  uint8_t event[6] = {0};
  IOUSBHostCIMessage in[2] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, event, 6), {0}};
  ring(u, 0x81, in);
  CHECK(!memcmp(event, (uint8_t[]){0x0e, 4, 1, 0x35, 0x0c, 1}, 6));
  F.ep[0x81].next = NULL;
  uint8_t acl[BTUSB_MAX_OUT_PACKET] = {1, 0, (BTUSB_MAX_OUT_PACKET - 4) & 255,
                                       (BTUSB_MAX_OUT_PACKET - 4) >> 8};
  IOUSBHostCIMessage out[4] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, acl, 2),
      msg(IOUSBHostCIMessageTypeNormalTransfer, NULL, 0),
      msg(IOUSBHostCIMessageTypeNormalTransfer, acl + 2, sizeof(acl) - 2),
      {0}};
  ring(u, 2, out);
  CHECK(F.submittedLength == 4096);
  CHECK(!memcmp(F.submitted + 32, acl, sizeof(acl)));
  F.ep[2].next = NULL;
  txdone(u);
  finish(u);
}
static void incoming(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t packet[20] = {0xff, 18};
  for (unsigned i = 2; i < 20; i++)
    packet[i] = (uint8_t)i;
  record(1, 4, packet, 20, 0, F.gen);
  btusb_transport_ready(u);
  uint8_t b[20] = {0};
  IOUSBHostCIMessage in[3] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, b, 16),
      msg(IOUSBHostCIMessageTypeNormalTransfer, b + 16, 4),
      {0}};
  ring(u, 0x81, in);
  CHECK(!memcmp(b, packet, 20));
  CHECK(F.ep[0x81].completions == 2);
  F.ep[0x81].next = NULL;
  uint8_t acl[] = {1, 0, 4, 0, 0xaa, 0xbb, 0xcc, 0xdd};
  record(1, 2, acl, 8, 0, F.gen);
  btusb_transport_ready(u);
  IOUSBHostCIMessage ai[3] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, b, 3),
      msg(IOUSBHostCIMessageTypeNormalTransfer, b + 3, 5),
      {0}};
  ring(u, 0x82, ai);
  CHECK(!memcmp(b, acl, 8));
  F.ep[0x82].next = NULL;
  finish(u);
}
/* An interrupt transfer unit ends at an event short packet even when its
 * first buffer suppresses a response. The next event belongs to the next unit. */
static void version_roundtrip(void) {
  const unsigned capacities[] = {5, 14, 64};
  const uint8_t version[] = {0x0e, 12, 1, 1, 0x10, 0, 12, 0x34, 0x12, 12, 2, 0, 0x78, 0x56};
  for (unsigned k = 0; k < 3; ++k) {
    struct btusb *u = setup(0);
    enumerate(u);
    uint8_t cmd[] = {1, 0x10, 0};
    control(u, 0, 0, 0, 0x21, cmd, sizeof(cmd));
    CHECK(F.submits == 1 && !memcmp(F.submitted + 32, cmd, sizeof(cmd)));
    txdone(u);
    record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, version, sizeof(version), 0, F.gen);
    btusb_transport_ready(u);
    uint8_t received[14];
    unsigned offset = 0;
    while (offset < sizeof(version)) {
      uint8_t buffer[64];
      memset(buffer, 0xa5, sizeof(buffer));
      IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, buffer, capacities[k]), {0}};
      ring(u, BTUSB_EVENT_EP, m);
      unsigned n = F.ep[BTUSB_EVENT_EP].length;
      CHECK(n > 0 && n <= capacities[k] && n <= sizeof(version) - offset);
      CHECK(F.ep[BTUSB_EVENT_EP].status == IOUSBHostCIMessageStatusSuccess);
      CHECK(buffer[n] == 0xa5);
      memcpy(received + offset, buffer, n);
      offset += n;
      F.ep[BTUSB_EVENT_EP].next = NULL;
    }
    CHECK(!memcmp(received, version, sizeof(version)));
    finish(u);
  }
}
static void event_boundaries(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t version[] = {0x0e, 0x0c, 1, 0x01, 0x10, 0, 0x0c,
                       0x34, 0x12, 0x0c, 0x87, 0x80, 0x78, 0x56};
  uint8_t second[] = {0xff, 2, 0xaa, 0xbb};
  record(1, 4, version, sizeof(version), 0, F.gen);
  record(1, 4, second, sizeof(second), 0, F.gen);
  btusb_transport_ready(u);
  uint8_t first[32], boundary[16], next[16];
  memset(first, 0xa5, sizeof(first));
  memset(boundary, 0xa5, sizeof(boundary));
  memset(next, 0xa5, sizeof(next));
  IOUSBHostCIMessage m[4] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, first, sizeof(version)),
      msg(IOUSBHostCIMessageTypeNormalTransfer, boundary, sizeof(boundary)),
      msg(IOUSBHostCIMessageTypeNormalTransfer, next, sizeof(next)), {0}};
  m[0].control |= IOUSBHostCIMessageControlNoResponse;
  ring(u, BTUSB_EVENT_EP, m);
  CHECK(!memcmp(first, version, sizeof(version)) && first[14] == 0xa5);
  CHECK(boundary[0] == 0xa5);
  CHECK(!memcmp(next, second, sizeof(second)) && next[4] == 0xa5);
  CHECK(F.ep[BTUSB_EVENT_EP].completions == 2 &&
        F.ep[BTUSB_EVENT_EP].advances == 3 && F.ep[BTUSB_EVENT_EP].length == 4);
  F.ep[BTUSB_EVENT_EP].next = NULL;
  finish(u);
}
static void event_split_and_zlp(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t ev[32] = {0xff, 30}, b[48];
  for (unsigned i = 2; i < sizeof(ev); ++i) ev[i] = (uint8_t)(i + 0x30);
  record(1, 4, ev, sizeof(ev), 0, F.gen);
  btusb_transport_ready(u);
  memset(b, 0xa5, sizeof(b));
  IOUSBHostCIMessage a[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, 11), {0}};
  ring(u, BTUSB_EVENT_EP, a);
  CHECK(F.ep[BTUSB_EVENT_EP].length == 11 && !memcmp(b, ev, 11));
  IOUSBHostCIMessage c[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b + 11, 21), {0}};
  ring(u, BTUSB_EVENT_EP, c);
  CHECK(F.ep[BTUSB_EVENT_EP].length == 21 && !memcmp(b, ev, 32) && b[32] == 0xa5);
  unsigned before = F.ep[BTUSB_EVENT_EP].completions;
  IOUSBHostCIMessage z[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b + 32, 16), {0}};
  ring(u, BTUSB_EVENT_EP, z);
  CHECK(F.ep[BTUSB_EVENT_EP].completions == before + 1 &&
        F.ep[BTUSB_EVENT_EP].length == 0 && b[32] == 0xa5);
  F.ep[BTUSB_EVENT_EP].next = NULL;
  finish(u);
}
static void trace_headers_only(void) {
  for (int verbose = 0; verbose <= 1; ++verbose) {
    testLog = tmpfile(); CHECK(testLog); testVerbose = verbose;
    struct btusb *u = setup(0); enumerate(u);
    uint8_t cmd[] = {0x19, 0x20, 4, 0xde, 0xad, 0xbe, 0xef};
    control(u, 0, 0, 0, 0x20, cmd, sizeof(cmd));
    uint8_t ev[] = {0x0e, 8, 1, 0x19, 0x20, 0, 0xde, 0xad, 0xbe, 0xef};
    record(1, 4, ev, sizeof(ev), 0, F.gen); btusb_transport_ready(u);
    uint8_t cs[] = {0x0f, 4, 0x0c, 2, 1, 0x20};
    uint8_t le[] = {0x3e, 5, 2, 0xde, 0xad, 0xbe, 0xef};
    uint8_t acl[] = {1, 0, 4, 0, 0xde, 0xad, 0xbe, 0xef};
    record(1, 4, cs, sizeof(cs), 0, F.gen);
    record(1, 4, le, sizeof(le), 0, F.gen);
    record(1, 2, acl, sizeof(acl), 0, F.gen);
    btusb_transport_ready(u);
    finish(u);
    rewind(testLog); char log[32768];
    size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
    CHECK((strstr(log, "HCI receive CommandComplete") != NULL) == verbose);
    if (verbose) {
      CHECK(strstr(log, "opcode=0x2019"));
      CHECK(strstr(log, "ncmd=1"));
      CHECK(strstr(log, "CommandStatus ncmd=2 opcode=0x2001 status=0x0c"));
      CHECK(strstr(log, "LEMeta subevent=0x02"));
      CHECK(strstr(log, "ACL handle=0x001 length=4"));
      CHECK(strstr(log, "record no-event-transfer"));
      CHECK(strstr(log, "event hold depth=3 posted=0"));
      CHECK(strstr(log, "status=0x00"));
    }
    CHECK(!strstr(log, "deadbeef") && !strstr(log, "de ad be ef") &&
          !strstr(log, "0xde") && !strstr(log, "0xad"));
    fclose(testLog); testLog = NULL; testVerbose = 0;
  }
}
/* A Flex BLE notification burst larger than the ACL-in ring while the host
 * reads nothing is held in the kernel queue, not a transport stop (Linux btusb
 * leaves bulk-in unsubmitted). Once the host reads, every packet arrives in order. */
static void inbound_backpressure(void) {
  testNotificationDriven = 1;
  struct btusb *u = setup(0);
  testNotificationDriven = 0;
  enumerate(u);
  enum { BURST = BTUSB_ACL_IN_QUEUE + 100 };
  for (unsigned i = 0; i < BURST; i++) {
    uint8_t acl[] = {0x40, 0x20, 4, 0, 0x1b, (uint8_t)i, (uint8_t)(i >> 8), 0x5a};
    record(BSBT_RECORD_PACKET, BSBT_PACKET_ACL, acl, sizeof(acl), 0, F.gen);
  }
  uint8_t ev[] = {0x13, 5, 1, 0x40, 0, 1, 0};
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, ev, sizeof(ev), 0, F.gen);
  btusb_transport_ready(u);
  btusb_tick(u);
  CHECK(F.connected);
  int early = -1;
  CHECK(!btusb_finished(u, &early));
  CHECK(F.head < F.tail); /* the rest waits in the kernel queue */
  static uint8_t got[BURST][64];
  static IOUSBHostCIMessage in[BURST + 1];
  for (unsigned i = 0; i < BURST; i++)
    in[i] = msg(IOUSBHostCIMessageTypeNormalTransfer, got[i], 64);
  in[BURST] = (IOUSBHostCIMessage){0};
  ring(u, BTUSB_ACL_IN_EP, in);
  for (unsigned t = 0; t < 8 && F.ep[BTUSB_ACL_IN_EP].completions < BURST; t++) {
    F.now += BTUSB_TICK_MS;
    btusb_tick(u);
  }
  CHECK(F.ep[BTUSB_ACL_IN_EP].completions == BURST);
  for (unsigned i = 0; i < BURST; i++)
    CHECK(got[i][4] == 0x1b && got[i][5] == (uint8_t)i && got[i][6] == (uint8_t)(i >> 8));
  CHECK(F.head == F.tail);
  uint8_t e[16] = {0};
  IOUSBHostCIMessage ei[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, e, 16), {0}};
  ring(u, BTUSB_EVENT_EP, ei);
  CHECK(!memcmp(e, ev, sizeof(ev)));
  F.ep[BTUSB_ACL_IN_EP].next = F.ep[BTUSB_EVENT_EP].next = NULL;
  CHECK(F.connected);
  int code = -1;
  CHECK(!btusb_finished(u, &code));
  finish(u);
}
static void retry_limit(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  F.busy = 100;
  uint8_t c[] = {1, 0x10, 0};
  control(u, 0, 0, 0, 0x20, c, 3);
  for (unsigned i = 0; i < BSBT_SUBMIT_ATTEMPTS; i++) {
    F.now += 50;
    btusb_tick(u);
  }
  CHECK(F.attempts == BSBT_SUBMIT_ATTEMPTS && F.submits == 0);
  CHECK(!F.connected);
  finish(u);
}
static void generation_reset(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t c[] = {1, 0x10, 0};
  control(u, 0, 0, 0, 0x20, c, 3);
  CHECK(F.submits == 1);
  record(3, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
  record(2, 0, NULL, 0, F.token, F.gen);
  F.gen++;
  record(3, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
  uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0};
  record(1, 4, cc, 6, 0, F.gen);
  btusb_transport_ready(u);
  CHECK(!F.connected);
  F.now += BTUSB_RECONNECT_DELAY_MS;
  btusb_tick(u);
  CHECK(!F.connected);
  command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
  btusb_tick(u);
  CHECK(F.connected);
  finish(u);
}
/* Prepare cancels ordinary TX before publishing Recovering. The cleared USB
 * session reconnects once Online and gets a fresh host setup watch. */
static void tick_until(struct btusb *u, uint64_t until);
static void cnvi_preempts_host_command(void) {
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t version[] = {1, 0x10, 0};
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  CHECK(F.submits == 1);
  record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, F.token, F.gen);
  p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
  btusb_transport_ready(u);
  CHECK(F.connected && F.bound);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, ++F.gen);
  p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
  btusb_transport_ready(u);
  tick_until(u, F.now + BTUSB_HOST_SETUP_WAIT_MS);
  CHECK(F.connected && !F.hostRestarts);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_STARTING, NULL, 0, 0, ++F.gen);
  btusb_transport_ready(u);
  CHECK(F.connected);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  CHECK(!F.connected);
  command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
  F.now += BTUSB_RECONNECT_DELAY_MS;
  btusb_tick(u);
  CHECK(F.connected && F.bound && F.submits == 1);
  uint64_t attached = F.now;
  tick_until(u, attached + BTUSB_HOST_SETUP_WAIT_MS - 100);
  CHECK(!F.hostRestarts);
  tick_until(u, attached + 3 * BTUSB_HOST_SETUP_WAIT_MS);
  CHECK(F.hostRestarts == 1);
  finish(u);
  testService = 0;
}
/* Drive the USB control pipe while TOP Prepare owns admission. Only an
 * accepted Prepare replaces the firmware and invalidates the queued command. */
static void cnvi_refused_submit(void) {
  for (int stale = 0; stale <= 1; ++stale) {
    struct btusb *u = setup(0);
    enumerate(u);
    uint8_t version[] = {1, 0x10, 0};
    F.submitError = stale ? kIOReturnAborted : kIOReturnNotReady;
    control(u, 0, 0, 0, 0x20, version, sizeof(version));
    CHECK(F.connected && F.bound && !F.submits && F.attempts == 1);
    if (stale) {
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, ++F.gen);
      p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, ++F.gen);
      btusb_transport_ready(u);
      CHECK(!F.connected);
      command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
    } else {
      F.statusError = kIOReturnOffline;
      tick_until(u, F.now + 4000);
      CHECK(F.connected && F.attempts == 1);
    }
    F.statusError = F.submitError = 0;
    tick_until(u, F.now + BTUSB_RECONNECT_DELAY_MS + 100);
    CHECK(F.connected && F.bound);
    if (stale) {
      CHECK(!F.submits);
      enumerate(u);
      control(u, 0, 0, 0, 0x20, version, sizeof(version));
    }
    CHECK(F.submits == 1 && g64(F.submitted, 8) == F.gen);
    finish(u);
  }
}

static unsigned host_reads_event(struct btusb *u, uint8_t *b, unsigned cap);
/* A replacement radio has no HCI state. A host in initial setup, or
 * one that requests Reset, can establish it on the original USB device.
 * Run each handoff through Complete and through the local reset on Abort. */
static void top_host_setup(void) {
  for (unsigned abort = 0; abort < 2; ++abort) {
    for (unsigned mode = 0; mode < 3; ++mode) {
      struct btusb *u = setup(0);
      enumerate(u);
      control(u, 9, 1, 0, 0, NULL, 0);
      unsigned initial = 0;
      uint8_t b[32], reset[] = {3,0x0c,0};
      if (mode == 1) {
        queue_reset(u, NULL, 0);
        ++initial;
        record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, F.token, F.gen);
        p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
        btusb_transport_ready(u);
      } else if (mode == 2) {
        queue_reset(u, NULL, 0);
        complete_own_reset(u);
        ++initial;
        CHECK(host_reads_event(u, b, sizeof(b)) == 6);
      }
      CHECK(F.connected);
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, ++F.gen);
      p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
      btusb_transport_ready(u);
      CHECK(F.connected);
      uint8_t config = 0;
      control(u, 8, 0, 0, 0x80, &config, 1);
      CHECK(config == 1 && F.connected);
      IOUSBHostCIMessage request[] = {msg(IOUSBHostCIMessageTypeSetupTransfer, NULL, 0),
                                      msg(IOUSBHostCIMessageTypeNormalTransfer, reset, sizeof(reset)),
                                      msg(IOUSBHostCIMessageTypeStatusTransfer, NULL, 0), {0}};
      if (mode != 1) {
        request[0].data1 = 0x20 | (UINT64_C(3) << 48);
        ring(u, 0, request);
        CHECK(F.ep[0].next == &request[2]);
      }
      if (abort) ++F.gen;
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
      p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
      // runBoundedFirmwareStart stops the old instance again before startHardware.
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, ++F.gen);
      p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_STARTING, NULL, 0, 0, ++F.gen);
      btusb_transport_ready(u);
      CHECK(F.connected && F.submits == initial);
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
      btusb_transport_ready(u);
      CHECK(F.connected && F.submits == initial + 1 && g64(F.submitted, 8) == F.gen);
      CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, reset, 3));
      if (mode) CHECK(host_reads_event(u, b, sizeof(b)) == 5 && !memcmp(b,(uint8_t[]){14,3,0,0,0},5));
      CHECK(!host_reads_event(u, b, sizeof(b)));
      complete_own_reset(u);
      CHECK(host_reads_event(u, b, sizeof(b)) == 6 && !memcmp(b,(uint8_t[]){14,4,1,3,12,0},6));
      CHECK(F.connected && !F.hostRestarts);
      F.ep[0].next = NULL;
      finish(u);
    }
  }
}
static void enter_park(struct btusb *u) {
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDED, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
}
static void leave_park(struct btusb *u) {
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, ++F.gen);
  btusb_transport_ready(u);
}

/* suspendHardware drains real HCI replies. Check the host's command credits
 * and its reply to a Read Local Version racing the credit withdrawal. */
static void retained_suspend(void) {
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t version[] = {1, 0x10, 0}, b[16];
  uint8_t reply[] = {0x0e, 12, 1, 1, 0x10, 0, 12, 1, 0, 12, 2, 0, 1, 0};
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, F.token, F.gen);
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, reply, sizeof(reply), 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDED, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  CHECK(host_reads_event(u, b, sizeof(b)) == sizeof(reply) && !memcmp(b, reply, sizeof(reply)));
  CHECK(host_reads_event(u, b, sizeof(b)) == 5 && !memcmp(b, (uint8_t[]){14,3,0,0,0}, 5));
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  reply[2] = 0;
  CHECK(host_reads_event(u, b, sizeof(b)) == sizeof(reply) && !memcmp(b, reply, sizeof(reply)));
  F.now += 660000;
  btusb_tick(u);
  CHECK(F.connected && F.bound && !F.hostRestarts && !F.wakes && F.submits == 1);
  leave_park(u);
  CHECK(host_reads_event(u, b, sizeof(b)) == 5 && !memcmp(b, (uint8_t[]){14,3,1,0,0}, 5));
  finish(u);
  testService = 0;
}

/* A command already sent by the host may race zero credits before the first
 * real version reply. The power owner can restore D0, or fail to restore it. */
static void retained_wake_demand(void) {
  for (int restored = 0; restored <= 1; ++restored) {
    struct btusb *u = setup(0);
    enumerate(u);
    enter_park(u);
    uint8_t cmd[] = {1, 0x10, 0};
    IOUSBHostCIMessage request[] = {msg(IOUSBHostCIMessageTypeSetupTransfer, NULL, 0),
                                    msg(IOUSBHostCIMessageTypeNormalTransfer, cmd, sizeof(cmd)),
                                    msg(IOUSBHostCIMessageTypeStatusTransfer, NULL, 0), {0}};
    request[0].data1 = 0x20 | (UINT64_C(3) << 48);
    ring(u, 0, request);
    CHECK(F.wakes == 1 && !F.submits && F.ep[0].completions == 2);
    if (restored) {
      leave_park(u);
      CHECK(F.connected && F.submits == 1 && g64(F.submitted, 8) == F.gen);
      CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, cmd, sizeof(cmd)));
      CHECK(F.ep[0].completions == 3 && F.ep[0].status == IOUSBHostCIMessageStatusSuccess);
      uint8_t result[16];
      CHECK(host_reads_event(u, result, sizeof(result)) == 5 && result[2] == 0);
      CHECK(host_reads_event(u, result, sizeof(result)) == 5 && result[2] == 1);
      const uint8_t reply[] = {14,12,1,1,16,0,12,1,0,12,2,0,1,0};
      record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, F.token, F.gen);
      record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, reply, sizeof(reply), 0, F.gen);
      btusb_transport_ready(u);
      CHECK(host_reads_event(u, result, sizeof(result)) == sizeof(reply) && !memcmp(result, reply, sizeof(reply)));
    } else {
      tick_until(u, F.now + 900);
      CHECK(F.ep[0].completions == 2 && !F.submits);
      tick_until(u, F.now + 100);
      CHECK(F.connected && !F.submits && F.wakes == 1);
      CHECK(F.ep[0].completions == 3 && F.ep[0].status == IOUSBHostCIMessageStatusTransactionError);
      leave_park(u);
      CHECK(!F.submits);
    }
    F.ep[0].next = NULL;
    finish(u);
  }
}
static void refused_deadline(void) {
  for (int offline = 0; offline <= 1; ++offline) {
    struct btusb *u = setup(0);
    enumerate(u);
    F.submitError = kIOReturnNotReady;
    F.statusError = offline ? kIOReturnOffline : 0;
    uint8_t cmd[] = {1, 0x10, 0};
    control(u, 0, 0, 0, 0x20, cmd, sizeof(cmd));
    tick_until(u, F.now + BSBT_DEFAULT_TIMEOUT_MS);
    CHECK(!F.connected && !F.submits);
    finish(u);
  }
}
static void retained_quiet_watch(void) {
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  tick_until(u, F.now + 2000);
  enter_park(u);
  F.now += 660000;
  leave_park(u);
  tick_until(u, F.now + BTUSB_HOST_SETUP_WAIT_MS - 100);
  CHECK(F.connected && !F.hostRestarts);
  tick_until(u, F.now + 200);
  CHECK(F.hostRestarts == 1);
  finish(u);
  testService = 0;
}

/* The firmware can lose its image while parked. Its subsequent aborted
 * Recovering record invalidates the old HCI links, even after a retained entry. */
static void cold_resume_after_refused_submit(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  F.submitError = kIOReturnNotReady;
  uint8_t cmd[] = {1, 0x10, 0};
  control(u, 0, 0, 0, 0x20, cmd, sizeof(cmd));
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDED, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  F.submitError = 0;
  F.now += 2000;
  btusb_tick(u);
  CHECK(F.connected && F.attempts == 1 && !F.submits);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, ++F.gen);
  p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnAborted);
  btusb_transport_ready(u);
  CHECK(F.connected);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, ++F.gen);
  btusb_transport_ready(u);
  CHECK(!F.connected);
  command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
  F.now += BTUSB_RECONNECT_DELAY_MS;
  btusb_tick(u);
  CHECK(F.connected && !F.submits);
  finish(u);
}

static void halt_clear(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t bad[BTUSB_MAX_OUT_PACKET + 1] = {1, 0, 0xdd, 0x0f};
  IOUSBHostCIMessage m[2] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, bad, sizeof(bad)), {0}};
  ring(u, 2, m);
  CHECK(F.ep[2].state == IOUSBHostCIEndpointStateHalted);
  F.ep[2].next = NULL;
  uint8_t status[2] = {99, 99};
  control(u, 0, 0, 2, 0x82, status, 2);
  CHECK(status[0] == 1 && status[1] == 0);
  control(u, 1, 0, 2, 2, NULL, 0);
  command(u, IOUSBHostCIMessageTypeEndpointReset, 2, 1);
  CHECK(F.ep[2].state == IOUSBHostCIEndpointStatePaused);
  control(u, 0, 0, 2, 0x82, status, 2);
  CHECK(status[0] == 0 && status[1] == 0);
  finish(u);
}
static void signal_shutdown(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  F.interrupt = 1;
  btusb_tick(u);
  CHECK(!F.connected && F.closes == 0);
  int code = 99;
  CHECK(!btusb_finished(u, &code));
  F.now += BTUSB_TEARDOWN_GRACE_MS - 1;
  CHECK(!btusb_finished(u, &code));
  F.now++;
  CHECK(btusb_finished(u, &code) && code == 0);
  finish(u);
}
static void command_overflow(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t b[] = {1, 0x10, 0};
  for (unsigned i = 0; i < BTUSB_COMMAND_QUEUE + 2; i++)
    control(u, 0, 0, 0, 0x20, b, sizeof(b));
  CHECK(F.submits == 1 && !F.connected);
  F.now += BTUSB_TEARDOWN_GRACE_MS;
  int code = 0;
  CHECK(btusb_finished(u, &code) && code == BSBT_EXIT_TRANSPORT);
  finish(u);
}
static void oversized_acl(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t b[BTUSB_MAX_OUT_PACKET + 1] = {1, 0, (BTUSB_MAX_OUT_PACKET - 3) & 255,
                                         (BTUSB_MAX_OUT_PACKET - 3) >> 8};
  IOUSBHostCIMessage m[2] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, b, sizeof(b)), {0}};
  ring(u, 2, m);
  CHECK(F.submits == 0);
  CHECK(F.ep[2].status == IOUSBHostCIMessageStatusStallError);
  CHECK(F.ep[2].state == IOUSBHostCIEndpointStateHalted);
  F.ep[2].next = NULL;
  finish(u);
}
static void exact_mps(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t acl[64] = {1, 0, 60, 0}, b[128] = {0};
  record(1, 2, acl, 64, 0, F.gen);
  btusb_transport_ready(u);
  IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, 64),
                             {0}};
  ring(u, 0x82, m);
  CHECK(F.ep[0x82].length == 64);
  unsigned before = F.ep[0x82].completions;
  IOUSBHostCIMessage z[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, 64),
                             {0}};
  ring(u, 0x82, z);
  CHECK(F.ep[0x82].completions == before + 1 && F.ep[0x82].length == 0);
  F.ep[0x82].next = NULL;
  finish(u);
}
static void option_bounds(void) {
  FILE *f = fopen("/dev/null", "w");
  CHECK(f);
  struct btusb_options o;
  char *args[] = {"btusb", "--dummy", "--max-seconds", "121"};
  CHECK(btusb_parse_options(4, args, &o, f) == BSBT_EXIT_USAGE);
  fclose(f);
}
static int digit(char c) { return c >= '0' && c <= '9'; }
static int timestamped(const char *s) {
  size_t n = strlen(s);
  if (n < 29 || !digit(s[0]) || !digit(s[1]) || !digit(s[2]) || !digit(s[3]) || s[4] != '-' ||
      !digit(s[5]) || !digit(s[6]) || s[7] != '-' || !digit(s[8]) || !digit(s[9]) || s[10] != 'T' ||
      !digit(s[11]) || !digit(s[12]) || s[13] != ':' || !digit(s[14]) || !digit(s[15]) || s[16] != ':' ||
      !digit(s[17]) || !digit(s[18]) || s[19] != '.' || !digit(s[20]) || !digit(s[21]) || !digit(s[22]) ||
      (s[23] != '+' && s[23] != '-') || !digit(s[24]) || !digit(s[25]) || !digit(s[26]) || !digit(s[27]) ||
      s[28] != ' ')
    return 0;
  return 1;
}
static void service_option(void) {
  FILE *err = tmpfile(); CHECK(err);
  struct btusb_options o;
  char *plain[] = {"btusb"};
  CHECK(btusb_parse_options(1, plain, &o, err) == 0);
  CHECK(!o.service && !o.compatStaticRandom && o.maxSeconds == BTUSB_BRIDGE_MAX_SECONDS);
  char *service[] = {"btusb", "--service"};
  CHECK(btusb_parse_options(2, service, &o, err) == 0);
  CHECK(o.service && o.compatStaticRandom && o.maxSeconds == 0);
  char *both[] = {"btusb", "--service", "--max-seconds", "60"};
  CHECK(btusb_parse_options(4, both, &o, err) == BSBT_EXIT_USAGE);
  char *reverse[] = {"btusb", "--max-seconds", "60", "--service"};
  CHECK(btusb_parse_options(4, reverse, &o, err) == BSBT_EXIT_USAGE);
  fclose(err);

  FILE *out = tmpfile(); CHECK(out);
  int saved = dup(STDOUT_FILENO); CHECK(saved >= 0);
  CHECK(dup2(fileno(out), STDOUT_FILENO) >= 0);
  char *help[] = {"btusb", "--help"};
  int r = btusb_parse_options(2, help, &o, stderr);
  fflush(stdout);
  CHECK(dup2(saved, STDOUT_FILENO) >= 0);
  close(saved);
  CHECK(r == 0 && o.help);
  rewind(out);
  char text[2048];
  size_t n = fread(text, 1, sizeof(text) - 1, out); text[n] = 0;
  CHECK(strstr(text, "--service") && strstr(text, "--max-seconds") && strstr(text, "--help"));
  fclose(out);
}
static void service_startup_retry(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  startupOpenFailures = 2;
  struct btusb *u = setup(0);
  startupOpenFailures = 0;
  CHECK(F.opened && F.bound && F.now == BTUSB_SERVICE_RETRY_MS * 3);
  finish(u);
  rewind(testLog);
  char log[8192]; size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  CHECK(timestamped(log));
  CHECK(strstr(log, "service mode: no time limit; --compat-static-random enabled"));
  CHECK(strstr(log, "service attach attempt 1 failed") != NULL);
  CHECK(strstr(log, "service attach succeeded on attempt 3") != NULL);
  CHECK(strstr(log, "attach step open failed: status unavailable stage=? elapsed=0 ms") != NULL);
  CHECK(strstr(log, "attach step open failed: status unavailable stage=? elapsed=1000 ms") != NULL);
  fclose(testLog); testLog = NULL; testService = 0;
}
/* #793: after a bridge relaunch the running bluetoothd registers the new
 * controller and never configures it (2026-11-18 17:41:49 and 17:54:08).
 * The service bridge restarts bluetoothd once when no HCI command came 15 s
 * after controller ready with the registry quiet 10 s; never while the
 * registry is busy (bluetoothd still in IOKitWaitQuiet at boot), and never
 * once bluetoothd has sent a command. */
static void read_log(char *log, size_t size);
static void tick_until(struct btusb *u, uint64_t until) {
  while (F.now < until) {
    F.now += 100;
    btusb_tick(u);
  }
}
static void host_setup_restarts_bluetoothd_once(void) {
  char log[16384];
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  uint64_t ready = F.now;
  tick_until(u, ready + BTUSB_HOST_SETUP_WAIT_MS - 100);
  CHECK(F.hostRestarts == 0);
  tick_until(u, ready + BTUSB_HOST_SETUP_WAIT_MS + 200);
  CHECK(F.hostRestarts == 1);
  tick_until(u, ready + 4 * BTUSB_HOST_SETUP_WAIT_MS);
  CHECK(F.hostRestarts == 1);
  read_log(log, sizeof(log));
  CHECK(strstr(log, "restarting bluetoothd (#793)") != NULL);
  finish(u);
  fclose(testLog);

  /* Registry busy for 30 s (boot): the wait counts from quiet. */
  testLog = tmpfile(); CHECK(testLog);
  u = setup(0);
  enumerate(u);
  ready = F.now;
  F.registryBusy = 1;
  tick_until(u, ready + 30000);
  CHECK(F.hostRestarts == 0);
  F.registryBusy = 0;
  tick_until(u, ready + 30000 + BTUSB_HOST_SETUP_QUIET_MS - 200);
  CHECK(F.hostRestarts == 0);
  F.registryBusy = 1; /* a busy spell restarts the quiet interval */
  tick_until(u, ready + 30000 + BTUSB_HOST_SETUP_QUIET_MS);
  F.registryBusy = 0;
  tick_until(u, ready + 30000 + 2 * BTUSB_HOST_SETUP_QUIET_MS - 300);
  CHECK(F.hostRestarts == 0);
  tick_until(u, ready + 30000 + 2 * BTUSB_HOST_SETUP_QUIET_MS + 200);
  CHECK(F.hostRestarts == 1);
  finish(u);
  fclose(testLog);

  /* bluetoothd configured the controller: no restart. */
  testLog = tmpfile(); CHECK(testLog);
  u = setup(0);
  enumerate(u);
  ready = F.now;
  tick_until(u, ready + 2000);
  uint8_t scan[] = {0x0c, 0x20, 2, 0, 0};
  control(u, 0, 0, 0, 0x21, scan, sizeof(scan));
  CHECK(F.submits == 1);
  txdone(u);
  tick_until(u, ready + 4 * BTUSB_HOST_SETUP_WAIT_MS);
  CHECK(F.hostRestarts == 0);
  read_log(log, sizeof(log));
  CHECK(strstr(log, "stop:") == NULL); /* the watch ran the whole time */
  finish(u);
  fclose(testLog);
  testLog = NULL; testService = 0;

  /* Not a service bridge: never. */
  u = setup(0);
  enumerate(u);
  tick_until(u, F.now + 4 * BTUSB_HOST_SETUP_WAIT_MS);
  CHECK(F.hostRestarts == 0);
  finish(u);
}
static void service_startup_bind_exclusive(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  startupBindFailures = 1;
  startupBindError = kIOReturnExclusiveAccess;
  struct btusb *u = setup(0);
  startupBindFailures = startupBindError = 0;
  CHECK(F.opened && F.bound && F.now == BTUSB_SERVICE_RETRY_MS);
  finish_closes(u, 2); /* The failed bind attempt closed its transport. */
  rewind(testLog);
  char log[8192]; size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  CHECK(strstr(log, "service attach attempt 1 failed") != NULL);
  CHECK(strstr(log, "service attach succeeded on attempt 2") != NULL);
  fclose(testLog); testLog = NULL; testService = 0;
}
static void read_log(char *log, size_t size) {
  fflush(testLog);
  rewind(testLog);
  size_t n = fread(log, 1, size - 1, testLog);
  log[n] = 0;
}
/* #701: the previous bridge's exit made the kernel reset the controller, so
 * this start finds it Failed and the firmware reload takes 25 s. The attach
 * waits in-process for the kernel's start to end, as hci_dev_open waits in
 * hdev->setup, instead of abandoning it after 1 s and backing off. */
static void service_waits_for_firmware_start(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  startupInitialState = BSBT_STATE_FAILED;
  startupMode = 5;
  testStartMs = 25000;
  struct btusb *u = setup(0);
  CHECK(F.powerCalls == 1 && F.bound && F.closes == 0 && F.now == 25000);
  btusb_controller_ready(u, "test");
  finish(u);
  static char log[65536];
  read_log(log, sizeof(log));
  CHECK(strstr(log, "service attach attempt 2") == NULL);
  CHECK(strstr(log, "controller start state=Failed stage=iml-secure-download generation=7 elapsed=0 ms") != NULL);
  CHECK(strstr(log, "controller start state=Starting stage=iml-secure-download generation=7 elapsed=50 ms") != NULL);
  CHECK(strstr(log, "controller start state=Starting stage=operational-secure-download generation=7 elapsed=12500 ms") != NULL);
  CHECK(strstr(log, "controller start state=Online generation=7 elapsed=25000 ms") != NULL);
  CHECK(strstr(log, "service attach succeeded on attempt 1 elapsed=25000 ms") != NULL);
  CHECK(strstr(log, "controller ready uuid=test elapsed=25000 ms") != NULL);
  fclose(testLog); testLog = NULL;
  testService = startupMode = 0; startupInitialState = 0; testStartMs = 0;
}
/* The boot event never comes and the kernel never publishes Failed: the
 * attempt ends at the driver's own firmware deadline and names the step. */
static void service_boot_event_never(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  startOffline = 1;
  startupMode = 5;
  testStartMs = UINT32_MAX; /* never Online */
  testInterruptAt = BTUSB_SERVICE_START_WAIT_MS + 500;
  struct btusb *u = setup(0);
  CHECK(F.powerCalls == 1 && !F.bound && F.closes == 1);
  int code = -1;
  CHECK(btusb_finished(u, &code) && code == BSBT_EXIT_OK);
  btusb_destroy(u);
  static char log[65536];
  read_log(log, sizeof(log));
  char want[160];
  snprintf(want, sizeof(want),
           "attach step wait-online failed: state=Starting generation=7 lastError=0x00000000 "
           "stage=iml-secure-download elapsed=%u ms", BTUSB_SERVICE_START_WAIT_MS);
  CHECK(strstr(log, want) != NULL);
  CHECK(strstr(log, "service attach attempt 1 failed (exit 3); retrying in 1000 ms") != NULL);
  fclose(testLog); testLog = NULL;
  testService = startupMode = startOffline = 0; testStartMs = testInterruptAt = 0;
}
/* The boot event is late: the kernel's start times out and publishes Failed;
 * the next attempt re-arms the start, which succeeds. */
static void service_boot_event_late(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  startOffline = 1;
  startupMode = 6;
  testStartMs = 5000;
  struct btusb *u = setup(0);
  CHECK(F.powerCalls == 2 && F.bound && F.closes == 1);
  CHECK(F.now == 5000 + BTUSB_SERVICE_RETRY_MS + 5000);
  btusb_controller_ready(u, "test");
  finish_closes(u, 2); /* attempt 1 closed its transport */
  static char log[65536];
  read_log(log, sizeof(log));
  CHECK(strstr(log, "startup firmware Failed lastError=0xe00002d6") != NULL);
  CHECK(strstr(log, "attach step firmware-start failed: state=Failed generation=7 lastError=0xe00002d6 "
                    "stage=operational-boot-and-d0 elapsed=5000 ms") != NULL);
  CHECK(strstr(log, "service attach succeeded on attempt 2 elapsed=11000 ms") != NULL);
  fclose(testLog); testLog = NULL;
  testService = startupMode = startOffline = 0; testStartMs = 0;
}
/* IOUSBHostControllerInterface creation failing keeps the kernel binding and
 * is retried, bounded; the transport is drained meanwhile. */
static void controller_creation_retry(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  struct btusb *u = setup(0);
  CHECK(F.bound);
  for (unsigned a = 1; a < BTUSB_HOSTCI_ATTEMPTS; ++a)
    CHECK(btusb_controller_create_failed(u, a, "Failed to create IOUSBHostControllerInterface.") ==
          BTUSB_HOSTCI_RETRY_MS);
  CHECK(F.bound && F.closes == 0);
  CHECK(btusb_controller_create_failed(u, BTUSB_HOSTCI_ATTEMPTS, NULL) == 0);
  CHECK(F.bound && F.closes == 0); /* the caller's exit path closes it */
  btusb_request_stop(u, BSBT_EXIT_OK, "test");
  CHECK(btusb_controller_create_failed(u, 1, "x") == 0);
  btusb_destroy(u);
  static char log[65536];
  read_log(log, sizeof(log));
  CHECK(strstr(log, "controller creation attempt 1 failed: Failed to create IOUSBHostControllerInterface. "
                    "elapsed=0 ms; retrying in 1000 ms") != NULL);
  char want[96];
  snprintf(want, sizeof(want), "controller creation attempt %u failed: unknown error elapsed=0 ms; giving up",
           BTUSB_HOSTCI_ATTEMPTS);
  CHECK(strstr(log, want) != NULL);
  fclose(testLog); testLog = NULL; testService = 0;
}
static void service_failed_recovery(void) {
  testLog = tmpfile(); CHECK(testLog);
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  CHECK(F.connected && F.bound);
  unsigned binds = F.binds, powers = F.powerCalls;
  F.transportState = BSBT_STATE_FAILED;
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_FAILED, NULL, 0, 0, F.gen);
  CHECK(btusb_transport_ready(u) == 0);
  CHECK(!F.connected);
  int code = -1;
  CHECK(!btusb_finished(u, &code));
  CHECK(F.powerCalls == powers);
  btusb_tick(u);
  CHECK(F.powerCalls == powers + 1 && F.transportState == BSBT_STATE_STARTING);
  F.transportState = BSBT_STATE_ONLINE;
  F.now += BTUSB_SERVICE_RETRY_MS;
  btusb_tick(u);
  CHECK(F.binds == binds + 1);
  CHECK(!F.connected);
  command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
  CHECK(!F.device);
  F.now += BTUSB_RECONNECT_DELAY_MS;
  btusb_tick(u);
  CHECK(F.connected);
  finish(u);
  rewind(testLog);
  char log[16384]; size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
  CHECK(strstr(log, "service recovery: requested power on") != NULL);
  CHECK(strstr(log, "service recovery attempt 1 failed: transport not Online") != NULL);
  CHECK(strstr(log, "service recovery: rebound generation=7") != NULL);
  fclose(testLog); testLog = NULL; testService = 0;
}
/* The kernel keeps the consumer across a firmware failure, so our own bind
 * returns ExclusiveAccess; that retained binding is accepted while recovering. */
static void service_recovery_retained_binding(void) {
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  unsigned binds = F.binds;
  F.transportState = BSBT_STATE_FAILED;
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_FAILED, NULL, 0, 0, F.gen);
  CHECK(btusb_transport_ready(u) == 0);
  btusb_tick(u);
  F.transportState = BSBT_STATE_ONLINE;
  F.bindFailures = 1;
  F.bindError = kIOReturnExclusiveAccess;
  F.now += BTUSB_SERVICE_RETRY_MS;
  btusb_tick(u);
  CHECK(F.binds == binds && F.now == BTUSB_SERVICE_RETRY_MS);
  command(u, IOUSBHostCIMessageTypeDeviceDestroy, 0, 0);
  F.now += BTUSB_RECONNECT_DELAY_MS;
  btusb_tick(u);
  CHECK(F.connected);
  F.bindFailures = F.bindError = 0;
  finish(u);
  testService = 0;
}
static void service_no_time_limit(void) {
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  F.now += (uint64_t)BTUSB_LIMIT_SECONDS * 1000 + 1;
  btusb_tick(u);
  int code = -1;
  CHECK(!btusb_finished(u, &code));
  finish(u);
  testService = 0;
}
static void service_sigterm_startup(void) {
  testService = 1;
  startupOpenFailures = 1;
  startupMode = 1;
  struct btusb *u = setup(0);
  CHECK(!F.opened && !F.bound);
  int code = -1;
  CHECK(btusb_finished(u, &code) && code == BSBT_EXIT_OK);
  btusb_destroy(u);
  startupMode = 0;
  startupOpenFailures = 0;
  testService = 0;
}
static void service_sigterm_recovery(void) {
  testService = 1;
  struct btusb *u = setup(0);
  enumerate(u);
  F.transportState = BSBT_STATE_FAILED;
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_FAILED, NULL, 0, 0, F.gen);
  CHECK(btusb_transport_ready(u) == 0);
  btusb_tick(u);
  F.interrupt = 1;
  btusb_tick(u);
  CHECK(!F.connected);
  int code = -1;
  F.now += BTUSB_TEARDOWN_GRACE_MS;
  CHECK(btusb_finished(u, &code) && code == BSBT_EXIT_OK);
  finish(u);
  testService = 0;
}
static void startup_power(void) {
  startOffline = 1;
  struct btusb *u = setup(0);
  startOffline = 0;
  CHECK(F.powerCalls == 1 && F.now >= 100 && F.bound);
  finish(u);
}
static void resource_retry(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  F.noResources = 1;
  uint8_t b[] = {1, 0x10, 0};
  control(u, 0, 0, 0, 0x20, b, 3);
  CHECK(F.attempts == 1 && F.submits == 0);
  F.now += BSBT_RETRY_DELAY_MS;
  btusb_tick(u);
  CHECK(F.attempts == 2 && F.submits == 1);
  finish(u);
}
/* Saturate the controller with one multi-packet bulk descriptor parked at
 * entry. Each TX completion must free the next packet in byte order. */
static void acl_queues(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  enter_park(u);
  uint8_t packets[BTUSB_ACL_OUT_QUEUE + 3][5];
  for (unsigned i = 0; i < sizeof(packets)/sizeof(packets[0]); ++i)
    memcpy(packets[i], (uint8_t[]){1,0,1,0,(uint8_t)i}, 5);
  IOUSBHostCIMessage batch[] = {msg(IOUSBHostCIMessageTypeNormalTransfer, packets, sizeof(packets)), {0}};
  ring(u, BTUSB_ACL_OUT_EP, batch);
  CHECK(F.connected && !F.submits && !F.ep[2].completions);
  F.now += 6600;
  leave_park(u);
  for (unsigned i = 0; i < sizeof(packets)/sizeof(packets[0]); ++i) {
    CHECK(F.submits == i + 1 && !memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, packets[i], 5));
    txdone(u);
  }
  CHECK(F.connected && F.ep[2].completions == 1 && F.ep[2].length == sizeof(packets));
  F.ep[2].next = NULL;
  finish(u);
}
/* A CI transfer structure describes a complete buffer, not one USB packet. */
static void large_in_buffers(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t ev[40] = {0xff, 38}, acl[128] = {1, 0, 124, 0}, b[256];
  for (unsigned i = 2; i < 40; i++)
    ev[i] = (uint8_t)i;
  for (unsigned i = 4; i < 128; i++)
    acl[i] = (uint8_t)i;
  record(1, 4, ev, 40, 0, F.gen);
  record(1, 2, acl, 128, 0, F.gen);
  btusb_transport_ready(u);
  memset(b, 0xa5, sizeof(b));
  IOUSBHostCIMessage m[2] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, b, sizeof(b)), {0}};
  ring(u, 0x81, m);
  CHECK(F.ep[0x81].length == 40 && !memcmp(b, ev, 40) && b[40] == 0xa5);
  F.ep[0x81].next = NULL;
  memset(b, 0xa5, sizeof(b));
  ring(u, 0x82, m);
  CHECK(F.ep[0x82].length == 128 && !memcmp(b, acl, 128) && b[128] == 0xa5);
  unsigned before = F.ep[0x82].completions;
  ring(u, 0x82, m);
  CHECK(F.ep[0x82].completions == before);
  F.ep[0x82].next = NULL;
  finish(u);
}
static void pause_destroy(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t b[64];
  IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, 64),
                             {0}};
  ring(u, 0x82, m);
  CHECK(F.ep[0x82].completions == 0);
  command(u, IOUSBHostCIMessageTypeEndpointPause, 0x82, 0);
  CHECK(F.ep[0x82].completions == 0);
  CHECK(F.ep[0x82].state == IOUSBHostCIEndpointStatePaused);
  F.ep[0x82].next = NULL;
  command(u, IOUSBHostCIMessageTypeEndpointSetNextTransfer, 0x82,
          (uint64_t)(uintptr_t)m);
  IOUSBHostCIDoorbell d = 1 | (0x82 << 8);
  btusb_doorbells(u, &d, 1);
  command(u, IOUSBHostCIMessageTypeEndpointDestroy, 0x82, 0);
  CHECK(!F.ep[0x82].exists);
  finish(u);
}
static void startup_failures(void) {
  startOffline = 1;
  startupMode = 1;
  struct btusb *u = setup(0);
  int code = 99;
  CHECK(btusb_finished(u, &code) && code == 0);
  CHECK(F.closes == 1 && !F.bound && !F.connected);
  btusb_destroy(u);
  startupMode = 2;
  startupExpected = BSBT_EXIT_TRANSPORT;
  u = setup(0);
  CHECK(F.now == BSBT_MAX_TIMEOUT_MS && F.closes == 1 && !F.bound);
  btusb_destroy(u);
  startupExpected = startupMode = startOffline = 0;
}
static void stale_packets(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t e[] = {0xff, 0};
  record(1, 4, e, 2, 0, F.gen - 1);
  btusb_transport_ready(u);
  uint8_t b[64];
  memset(b, 0xa5, sizeof(b));
  IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, 64),
                             {0}};
  ring(u, 0x81, m);
  CHECK(F.ep[0x81].completions == 0 && b[0] == 0xa5);
  F.ep[0x81].next = NULL;
  finish(u);
}
static void noresponse_wait(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t cmd[] = {1, 0x10, 0};
  IOUSBHostCIMessage m[4] = {msg(IOUSBHostCIMessageTypeSetupTransfer, NULL, 0),
                             msg(IOUSBHostCIMessageTypeNormalTransfer, cmd, 3),
                             {0},
                             {0}};
  m[0].data1 = 0x20 | ((uint64_t)3 << 48);
  m[0].control |= IOUSBHostCIMessageControlNoResponse;
  m[1].control |= IOUSBHostCIMessageControlNoResponse;
  ring(u, 0, m);
  CHECK(F.submits == 0 && F.ep[0].completions == 0);
  btusb_tick(u);
  CHECK(F.submits == 0 && F.ep[0].completions == 0);
  m[2] = msg(IOUSBHostCIMessageTypeStatusTransfer, NULL, 0);
  IOUSBHostCIDoorbell d = 1;
  btusb_doorbells(u, &d, 1);
  CHECK(F.submits == 1 && F.ep[0].completions == 1);
  CHECK(F.submittedLength == 35 && !memcmp(F.submitted + 32, cmd, 3));
  F.ep[0].next = NULL;
  finish(u);
}
static void noresponse_error(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  IOUSBHostCIMessage m[4] = {
      msg(IOUSBHostCIMessageTypeSetupTransfer, NULL, 0),
      msg(IOUSBHostCIMessageTypeNormalTransfer, (void *)(uintptr_t)1, 64),
      msg(IOUSBHostCIMessageTypeStatusTransfer, NULL, 0),
      {0}};
  m[0].data1 = 0xff | ((uint64_t)64 << 48);
  m[0].control |= IOUSBHostCIMessageControlNoResponse;
  m[1].control |= IOUSBHostCIMessageControlNoResponse;
  ring(u, 0, m);
  CHECK(F.ep[0].completions == 1 && F.ep[0].advances == 3);
  CHECK(F.ep[0].status == IOUSBHostCIMessageStatusStallError);
  CHECK(F.ep[0].state == IOUSBHostCIEndpointStateHalted && F.submits == 0);
  F.ep[0].next = NULL;
  finish(u);
}
static void own_reset(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t reset[] = {3, 0x0c, 0}, next[] = {1, 0x10, 0};
  control(u, 0, 0, 0, 0x20, reset, 3);
  control(u, 0, 0, 0, 0x20, next, 3);
  uint8_t acl[] = {1, 0, 2, 0, 0xaa, 0xbb};
  IOUSBHostCIMessage out[2] = {
      msg(IOUSBHostCIMessageTypeNormalTransfer, acl, sizeof(acl)), {0}};
  ring(u, 2, out);
  F.ep[2].next = NULL;
  CHECK(F.submits == 1);
  record(3, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  CHECK(F.connected && F.submits == 1);
  record(2, 0, NULL, 0, F.token, F.gen);
  btusb_transport_ready(u);
  CHECK(F.connected && F.submits == 1);
  F.gen++;
  record(3, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  CHECK(F.connected && F.submits == 1);
  uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0}, got[6] = {0};
  record(1, 4, cc, 6, 0, F.gen);
  btusb_transport_ready(u);
  CHECK(F.connected && F.submits == 2);
  CHECK(g64(F.submitted, 8) == F.gen && !memcmp(F.submitted + 32, next, 3));
  IOUSBHostCIMessage m[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, got, 6),
                             {0}};
  ring(u, 0x81, m);
  CHECK(!memcmp(got, cc, 6));
  F.ep[0x81].next = NULL;
  txdone(u);
  CHECK(F.submits == 3 && g64(F.submitted, 8) == F.gen);
  CHECK(F.submittedLength == sizeof(acl) + BSBT_SUBMIT_HEADER_SIZE &&
        !memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, acl, sizeof(acl)));
  finish(u);
}
static void repeated_reset_preserves_events(void) {
  struct btusb *u = setup(0); enumerate(u);
  uint8_t reset[] = {3, 0x0c, 0}, cmd[] = {1, 0x10, 0};
  for (unsigned cycle = 0; cycle < 2; ++cycle) {
    unsigned submitted = F.submits;
    control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
    CHECK(F.submits == submitted + 1);
    control(u, 0, 0, 0, 0x20, cmd, sizeof(cmd));
    uint8_t early[] = {0x0e, 4, 1, 1, 0x10, (uint8_t)cycle};
    record(1, 4, early, sizeof(early), 0, F.gen);
    record(3, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
    record(2, 0, NULL, 0, F.token, F.gen);
    ++F.gen;
    record(3, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
    uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0};
    record(1, 4, cc, sizeof(cc), 0, F.gen);
    btusb_transport_ready(u);
    CHECK(F.connected && F.submits == submitted + 2);
    CHECK(g64(F.submitted, 8) == F.gen && !memcmp(F.submitted + 32, cmd, sizeof(cmd)));
    uint8_t got[16] = {0};
    IOUSBHostCIMessage a[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, got, sizeof(got)), {0}};
    ring(u, BTUSB_EVENT_EP, a);
    CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(early) && !memcmp(got, early, sizeof(early)));
    memset(got, 0, sizeof(got));
    ring(u, BTUSB_EVENT_EP, a);
    CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(cc) && !memcmp(got, cc, sizeof(cc)));
    F.ep[BTUSB_EVENT_EP].next = NULL;
    txdone(u);
  }
  finish(u);
}
static void reset_failures(void) {
  for (unsigned mode = 0; mode < 10; ++mode) {
    struct btusb *u = setup(0);
    enumerate(u);
    uint8_t reset[] = {3, 0x0c, 0};
    control(u, 0, 0, 0, 0x20, reset, 3);
    uint64_t old = F.gen;
    if (mode == 0) { /* Online without Recovering/TX. */
      record(3, BSBT_STATE_ONLINE, NULL, 0, 0, old + 1);
    } else if (mode == 1) { /* Unexpected generation in Recovering. */
      record(3, BSBT_STATE_RECOVERING, NULL, 0, 0, old + 1);
    } else if (mode == 6) { /* No reset completion before bounded deadline. */
      F.now += BSBT_DEFAULT_RESET_TIMEOUT_MS + 1;
      btusb_tick(u);
    } else {
      record(3, BSBT_STATE_RECOVERING, NULL, 0, 0, old);
      record(2, 0, NULL, 0, F.token + (mode == 2), old);
      if (mode == 3)
        p32(F.q[F.tail - 1].b, 32, kIOReturnError);
      record(3, BSBT_STATE_ONLINE, NULL, 0, 0, old + (mode == 4 ? 2 : 1));
      if (mode == 5 || mode == 7 || mode == 8) {
        uint8_t cc[] = {0x0e, 4, 1, 3, 0x0c, 0};
        if (mode == 5)
          cc[5] = 1;
        if (mode == 7)
          cc[3] = 1;
        record(1, 4, cc, 6, 0, old + (mode == 8 ? 0 : 1));
      }
    }
    btusb_transport_ready(u);
    if (mode == 8 || mode == 9) {
      F.now += BSBT_DEFAULT_RESET_TIMEOUT_MS + 1;
      btusb_tick(u);
    }
    CHECK(!F.connected);
    CHECK(F.submits == 1);
    finish(u);
  }
}
/* Firmware failures are terminal; old Failed status during asynchronous
 * explicit power-on must not be confused with a newly failed start. */
static void firmware_terminal_states(void) {
  unsigned states[] = {BSBT_STATE_FAILED, BSBT_STATE_STOPPED};
  for (unsigned i = 0; i < 2; i++) {
    struct btusb *u = setup(0);
    enumerate(u);
    record(BSBT_RECORD_STATE_CHANGED, states[i], NULL, 0, 0, F.gen);
    p32(F.q[F.tail - 1].b, 32, (uint32_t)kIOReturnError);
    CHECK(btusb_transport_ready(u) == 0);
    CHECK(!F.connected && F.opened && F.closes == 0);
    int exitCode = -1;
    CHECK(!btusb_finished(u, &exitCode));
    F.now += BTUSB_TEARDOWN_GRACE_MS;
    CHECK(btusb_finished(u, &exitCode) && exitCode == BSBT_EXIT_TRANSPORT);
    finish(u);
  }
  startupInitialState = BSBT_STATE_FAILED;
  startupMode = 3;
  struct btusb *u = setup(0);
  CHECK(F.powerCalls == 1 && F.now == 100 && F.bound);
  btusb_destroy(u);
  startupInitialState = 0;
  startOffline = 1;
  startupMode = 4;
  startupExpected = BSBT_EXIT_TRANSPORT;
  u = setup(0);
  CHECK(F.powerCalls == 1 && F.now == 50 && !F.bound && F.closes == 1);
  btusb_destroy(u);
  startupMode = startOffline = startupExpected = 0;
}
/* Num_HCI_Command_Packets is a reported controller credit, not a constant
 * identifying Reset. The opcode, event framing and status remain strict. */
static void own_reset_command_credits(void) {
  const uint8_t credits[] = {0, 2, 255};
  for (unsigned i = 0; i < sizeof(credits); i++)
    for (unsigned failed = 0; failed < 2; failed++) {
      struct btusb *u = setup(0);
      enumerate(u);
      uint8_t reset[] = {3, 0x0c, 0};
      control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0,
             F.gen);
      record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, F.token, F.gen);
      ++F.gen;
      record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
      uint8_t cc[] = {0x0e, 4, credits[i], 3, 0x0c, failed ? 0x0c : 0};
      record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, cc, sizeof(cc), 0, F.gen);
      CHECK(btusb_transport_ready(u) == 0);
      CHECK(F.connected == !failed);
      if (!failed) {
        uint8_t bytes[16] = {0};
        IOUSBHostCIMessage m[2] = {
            msg(IOUSBHostCIMessageTypeNormalTransfer, bytes, sizeof(bytes)),
            {0}};
        ring(u, BTUSB_EVENT_EP, m);
        CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(cc) &&
              !memcmp(bytes, cc, sizeof(cc)));
        F.ep[BTUSB_EVENT_EP].next = NULL;
      }
      finish(u);
    }
}
static void notification_driven_batches(void) {
  testNotificationDriven = 1;
  struct btusb *u = setup(0);
  testNotificationDriven = 0;
  enumerate(u);
  uint8_t ev[] = {0x0e, 4, 1, 1, 0x10, 0};
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, ev, sizeof(ev), 0, F.gen);
  unsigned before = F.head;
  btusb_tick(u);
  CHECK(F.head == before);
  CHECK(btusb_transport_ready(u) == 0 && F.head == F.tail);
  for (unsigned i = 0; i < 600; i++)
    record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, F.gen);
  before = F.head;
  CHECK(btusb_transport_ready(u) == 1 && F.head == before + 512);
  CHECK(btusb_transport_ready(u) == 0 && F.head == F.tail);
  finish(u);
}

/* ---- Flex split pairing through the production core ---- */
static unsigned aclSubmits;
static void controller_event(struct btusb *u, const uint8_t *e, unsigned n) {
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, e, n, 0, F.gen);
  btusb_transport_ready(u);
}
static unsigned host_reads_event(struct btusb *u, uint8_t *b, unsigned cap) {
  IOUSBHostCIMessage in[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, cap), {0}};
  unsigned before = F.ep[0x81].completions;
  ring(u, 0x81, in);
  F.ep[0x81].next = NULL;
  return F.ep[0x81].completions == before ? 0 : F.ep[0x81].length;
}
static char flexStateRoot[1024];
static void flex_state_make(int stale) {
  const char *bases[] = {getenv("TMPDIR"), getenv("HOME")};
  int made = 0;
  for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
    char real[960];
    if (!bases[i] || !*bases[i] || !realpath(bases[i], real))
      continue;
    (void)snprintf(flexStateRoot, sizeof(flexStateRoot), "%s/btusb-core.XXXXXX", real);
    if (!mkdtemp(flexStateRoot))
      continue;
    if (chmod(flexStateRoot, 0755))
      continue;
    int dir = btusb_store_open(flexStateRoot);
    if (dir >= 0) {
      struct btusb_keyboard_record r = {.valid = 1, .stale = stale,
                                        .address = {0x11, 0x22, 0x33, 0x44, 0x55, 0xc6},
                                        .type = 1};
      CHECK(!btusb_store_save_keyboard(dir, &r));
      close(dir);
      made = 1;
      break;
    }
    char sub[1200];
    (void)snprintf(sub, sizeof(sub), "%s/%s", flexStateRoot, BTUSB_STATE_SUBDIR);
    (void)rmdir(sub);
    (void)rmdir(flexStateRoot);
  }
  CHECK(made);
  testStateRoot = flexStateRoot;
}
static void flex_state_remove(void) {
  char path[1200];
  (void)snprintf(path, sizeof(path), "%s/%s/%s", flexStateRoot, BTUSB_STATE_SUBDIR, BTUSB_STORE_KEYBOARD);
  CHECK(!unlink(path));
  (void)snprintf(path, sizeof(path), "%s/%s", flexStateRoot, BTUSB_STATE_SUBDIR);
  CHECK(!rmdir(path) && !rmdir(flexStateRoot));
  testStateRoot = NULL;
}
static void host_command(struct btusb *u, uint8_t *c, unsigned n) {
  unsigned before = F.submits;
  control(u, 0, 0, 0, 0x20, c, n);
  CHECK(F.submits == before + 1);
  CHECK(F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + n);
  memcpy(c, F.submitted + BSBT_SUBMIT_HEADER_SIZE, n); /* what the controller got */
  txdone(u);
}
/* bluetoothd sends one ACL packet; returns what the controller received. */
static unsigned host_acl(struct btusb *u, uint8_t *b, unsigned n) {
  unsigned before = F.submits;
  IOUSBHostCIMessage out[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, n), {0}};
  ring(u, 2, out);
  F.ep[2].next = NULL;
  CHECK(F.submits == before + 1);
  ++aclSubmits;
  unsigned got = (unsigned)F.submittedLength - BSBT_SUBMIT_HEADER_SIZE;
  memcpy(b, F.submitted + BSBT_SUBMIT_HEADER_SIZE, got);
  txdone(u);
  return got;
}
/* The keyboard sends one ACL packet; returns what bluetoothd read. */
static unsigned controller_acl(struct btusb *u, uint8_t *b, unsigned n) {
  record(BSBT_RECORD_PACKET, BSBT_PACKET_ACL, b, n, 0, F.gen);
  btusb_transport_ready(u);
  IOUSBHostCIMessage in[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, b, 64), {0}};
  ring(u, 0x82, in);
  F.ep[0x82].next = NULL;
  return F.ep[0x82].length;
}
static void runtime_flex_connect(struct btusb *u) {
  static const uint8_t kbd[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0xc6};
  uint8_t tk[16] = {0};
  struct btusb_flex *f = btusb_flex_of(u);
  uint8_t publicAddress[12] = {0x0e, 10, 1, 0x09, 0x10, 0, 0xc5, 0xa7, 0xf5, 0xeb, 0x65, 0x9c};
  btusb_flex_controller_event(f, publicAddress, sizeof(publicAddress));
  CHECK(!btusb_flex_arm(f, kbd, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
  uint8_t create[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
  memcpy(create + 9, kbd, 6);
  btusb_flex_host_command(f, create, sizeof(create));
  uint8_t connected[21] = {0x3e, 19, 1, 0, 0x40, 0, 0, 1};
  memcpy(connected + 8, kbd, 6);
  controller_event(u, connected, sizeof(connected));
  uint8_t discard[64];
  CHECK(host_reads_event(u, discard, sizeof(discard)) == sizeof(connected));
}
static void runtime_bonded_flex_connect(struct btusb *u) {
  static const uint8_t kbd[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0xc6};
  struct btusb_flex *f = btusb_flex_of(u);
  uint8_t create[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
  memcpy(create + 9, kbd, 6);
  btusb_flex_host_command(f, create, sizeof(create));
  uint8_t connected[21] = {0x3e, 19, 1, 0, 0x40, 0, 0, 1};
  memcpy(connected + 8, kbd, 6);
  controller_event(u, connected, sizeof(connected));
  uint8_t discard[64];
  CHECK(host_reads_event(u, discard, sizeof(discard)) == sizeof(connected));
}
static struct btusb *bonded_flex_core(int linked, int stale) {
  flex_state_make(stale);
  struct btusb *u = setup(0);
  enumerate(u);
  if (linked)
    runtime_bonded_flex_connect(u);
  return u;
}
static void bonded_flex_core_done(struct btusb *u) {
  finish(u);
  flex_state_remove();
}
static void expect_flex_disconnect_status(struct btusb *u) {
  uint8_t got[16] = {0};
  static const uint8_t status[6] = {0x0f, 4, 0, 1, 0x06, 0x04};
  CHECK(host_reads_event(u, got, sizeof(got)) == sizeof(status) && !memcmp(got, status, sizeof(status)));
}
static void submit_flex_disconnect(struct btusb *u, unsigned handle, unsigned reason) {
  uint8_t disc[6] = {0x06, 0x04, 3, (uint8_t)handle, (uint8_t)(handle >> 8), (uint8_t)reason};
  control(u, 0, 0, 0, 0x20, disc, sizeof(disc));
}
static int log_has(const char *needle);
/* The production USB path receives both the simple Disconnect->Reset shutdown
 * and the 25G241 shutdown with scan-disable (0x200c 00 01) and another-handle
 * Disconnect in between. Both drop the Flex Disconnect, log the held-and-
 * dropped readout, preserve the new bluetoothd's start Reset, and repeat
 * cleanly across a second full restart and stored-bond reconnect cycle. */
static void flex_shutdown_disconnect_reset(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = bonded_flex_core(1, 0);
  unsigned before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before);
  expect_flex_disconnect_status(u);
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before);
  expect_flex_disconnect_status(u);
  btusb_flex_ownership(btusb_flex_of(u), 1);
  btusb_flex_ownership(btusb_flex_of(u), 0);
  F.now += 25;
  uint8_t reset[3] = {0x03, 0x0c, 0};
  control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
  CHECK(F.submits == before + 1);
  CHECK(F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + sizeof(reset));
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, reset, sizeof(reset)));
  complete_own_reset(u);
  uint8_t event[32];
  CHECK(host_reads_event(u, event, sizeof(event)) == 6);
  CHECK(log_has("flex reconnect readout: host Reset; keyboard link up, reason-0x13 Disconnect was held and dropped"));
  /* Second bluetoothd start Reset 4 s later passes through and reconnects. */
  F.now += 4000;
  control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, reset, sizeof(reset)));
  complete_own_reset(u);
  CHECK(host_reads_event(u, event, sizeof(event)) == 6);
  CHECK(log_has("host Reset again 4000 ms after the first; times stay from the first"));
  runtime_bonded_flex_connect(u);
  uint8_t enc[31] = {0x19, 0x20, 28, 0x40, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  host_command(u, enc, sizeof(enc));
  uint8_t encAck[6] = {0x0f, 4, 0, 1, 0x19, 0x20};
  controller_event(u, encAck, sizeof(encAck));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(encAck));
  uint8_t encChange[6] = {0x08, 4, 0, 0x40, 0, 1};
  controller_event(u, encChange, sizeof(encChange));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(encChange));
  CHECK(log_has("flex keyboard reconnected with the stored bond"));
  /* Cycle 2: 25G241 shutdown with scan-disable and another-handle Disconnect. */
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += 14;
  uint8_t scanOff[5] = {0x0c, 0x20, 2, 0x00, 0x01};
  control(u, 0, 0, 0, 0x20, scanOff, sizeof(scanOff));
  CHECK(F.submits == before + 1);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, scanOff, sizeof(scanOff)));
  txdone(u);
  uint8_t scanCC[6] = {0x0e, 4, 1, 0x0c, 0x20, 0};
  controller_event(u, scanCC, sizeof(scanCC));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(scanCC));
  F.now += 6;
  submit_flex_disconnect(u, 0x41, 0x13);
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x41, 0, 0x13}, 6));
  txdone(u);
  uint8_t otherCS[6] = {0x0f, 4, 0, 1, 0x06, 0x04};
  controller_event(u, otherCS, sizeof(otherCS));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(otherCS));
  F.now += 5;
  control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
  CHECK(F.submits == before + 3);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, reset, sizeof(reset)));
  complete_own_reset(u);
  CHECK(host_reads_event(u, event, sizeof(event)) == 6);
  bonded_flex_core_done(u);
  fclose(testLog); testLog = NULL;
}
/* With no Reset, the genuine Settings-style Disconnect is submitted at 100 ms.
 * A duplicate in READY or RESPONSE is coalesced; a second 0x0406 after the
 * real status retires it on the same link passes straight through; and an
 * in-flight non-Flex teardown command finishes before READY submits. */
static void flex_disconnect_deadline_order(void) {
  struct btusb *u = bonded_flex_core(1, 0);
  unsigned before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS - 1;
  btusb_tick(u);
  CHECK(F.submits == before && btusb_tick_interval_ms(u) == 1);
  ++F.now;
  btusb_tick(u);
  CHECK(F.submits == before + 1);
  CHECK(F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + 6);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x40, 0, 0x13}, 6));
  /* Duplicate while in RESPONSE is coalesced; host sees synthetic status only. */
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before + 1);
  expect_flex_disconnect_status(u);
  txdone(u);
  uint8_t cs[6] = {0x0f, 4, 0, 2, 0x06, 0x04};
  controller_event(u, cs, sizeof(cs));
  uint8_t event[16];
  CHECK(!host_reads_event(u, event, sizeof(event)));
  /* After the real status retires, a subsequent 0x0406 passes directly. */
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before + 2);
  bonded_flex_core_done(u);

  /* Another-handle teardown Disconnect still awaiting its reply at 100 ms
   * retires cleanly before the held Flex Disconnect submits. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  submit_flex_disconnect(u, 0x41, 0x13);
  CHECK(F.submits == before + 1);
  txdone(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  CHECK(F.submits == before + 1); /* waits for 0x41's 0x0f so opcodes never collide */
  /* Duplicate while READY is coalesced without extra submit. */
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  CHECK(F.submits == before + 1);
  uint8_t otherCS[6] = {0x0f, 4, 0, 1, 0x06, 0x04};
  controller_event(u, otherCS, sizeof(otherCS));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(otherCS));
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x40, 0, 0x13}, 6));
  txdone(u);
  controller_event(u, (uint8_t[]){0x0f, 4, 0, 1, 0x06, 0x04}, 6);
  CHECK(!host_reads_event(u, event, sizeof(event)));
  bonded_flex_core_done(u);
}
/* An intervening same-handle or non-teardown command ends the hold immediately
 * ahead of it so a following Reset cannot drop the held Disconnect; a Reset at
 * the 100 ms deadline also keeps the Disconnect ahead of Reset. */
static void flex_disconnect_early_and_reset(void) {
  struct btusb *u = bonded_flex_core(1, 0);
  unsigned before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += 10;
  submit_flex_disconnect(u, 0x40, 0x16); /* same handle, different reason */
  CHECK(F.submits == before + 1);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x40, 0, 0x13}, 6));
  F.now += 15;
  uint8_t reset[3] = {0x03, 0x0c, 0};
  control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
  txdone(u);
  CHECK(F.submits == before + 1);
  uint8_t cs[6] = {0x0f, 4, 0, 1, 0x06, 0x04};
  controller_event(u, cs, sizeof(cs));
  uint8_t event[16];
  CHECK(!host_reads_event(u, event, sizeof(event)));
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x40, 0, 0x16}, 6));
  txdone(u);
  controller_event(u, cs, sizeof(cs));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(cs));
  CHECK(F.submits == before + 3);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, reset, sizeof(reset)));
  bonded_flex_core_done(u);

  /* Same-handle non-0x0406 command (0x2013) or non-teardown command (0x1001)
   * also promotes immediately and keeps Disconnect first before Reset. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  uint8_t version[3] = {0x01, 0x10, 0};
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  CHECK(F.submits == before + 1);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x40, 0, 0x13}, 6));
  txdone(u);
  controller_event(u, cs, sizeof(cs));
  CHECK(!host_reads_event(u, event, sizeof(event)));
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, version, sizeof(version)));
  bonded_flex_core_done(u);

  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  control(u, 0, 0, 0, 0x20, reset, sizeof(reset));
  CHECK(F.submits == before + 1);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, (uint8_t[]){0x06, 0x04, 3, 0x40, 0, 0x13}, 6));
  txdone(u);
  controller_event(u, cs, sizeof(cs));
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, reset, sizeof(reset)));
  bonded_flex_core_done(u);
}
/* Real controller Command Status outcomes on delayed forward: ncmd=0 blocks
 * queued commands until NOP credits return; nonzero rejection without prior
 * Disconnection Complete tears down the USB binding; Disconnection Complete
 * before status 0x02 keeps the bridge up; missing status times out. */
static void flex_disconnect_controller_responses(void) {
  /* 1. ncmd=0 enters credit wait, blocks 0x1001, then NOP ncmd=1 releases it. */
  struct btusb *u = bonded_flex_core(1, 0);
  unsigned before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  CHECK(F.submits == before + 1);
  txdone(u);
  uint8_t version[3] = {0x01, 0x10, 0};
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  CHECK(F.submits == before + 1);
  uint8_t csZero[6] = {0x0f, 4, 0, 0, 0x06, 0x04};
  controller_event(u, csZero, sizeof(csZero));
  uint8_t event[16];
  CHECK(!host_reads_event(u, event, sizeof(event)));
  CHECK(F.submits == before + 1);
  uint8_t nopZero[6] = {0x0e, 4, 0, 0, 0, 0};
  controller_event(u, nopZero, sizeof(nopZero));
  CHECK(!host_reads_event(u, event, sizeof(event)));
  CHECK(F.submits == before + 1);
  uint8_t nopOne[6] = {0x0e, 4, 1, 0, 0, 0};
  controller_event(u, nopOne, sizeof(nopOne));
  CHECK(!host_reads_event(u, event, sizeof(event)));
  CHECK(F.submits == before + 2);
  CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, version, sizeof(version)));
  bonded_flex_core_done(u);

  /* 2. ncmd=0 without replenishment stops at BSBT_DEFAULT_TIMEOUT_MS. */
  u = bonded_flex_core(1, 0);
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  txdone(u);
  controller_event(u, csZero, sizeof(csZero));
  F.now += BSBT_DEFAULT_TIMEOUT_MS;
  btusb_tick(u);
  CHECK(!F.connected);
  int exitCode = -1;
  F.now += BTUSB_TEARDOWN_GRACE_MS;
  CHECK(btusb_finished(u, &exitCode) && exitCode == BSBT_EXIT_TIMEOUT);
  bonded_flex_core_done(u);

  /* 3. Nonzero controller rejection (0x0c) without 0x05 tears down USB binding. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  txdone(u);
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  uint8_t csFail[6] = {0x0f, 4, 0x0c, 1, 0x06, 0x04};
  controller_event(u, csFail, sizeof(csFail));
  CHECK(!F.connected && F.submits == before + 1);
  CHECK(!host_reads_event(u, event, sizeof(event)));
  exitCode = -1;
  F.now += BTUSB_TEARDOWN_GRACE_MS;
  CHECK(btusb_finished(u, &exitCode) && exitCode == BSBT_EXIT_HCI);
  bonded_flex_core_done(u);

  /* 4. Disconnection Complete 0x05 before status 0x02 keeps bridge healthy. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  txdone(u);
  uint8_t down[6] = {0x05, 4, 0, 0x40, 0, 0x08};
  controller_event(u, down, sizeof(down));
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(down) && !memcmp(event, down, sizeof(down)));
  uint8_t csUnknown[6] = {0x0f, 4, 0x02, 1, 0x06, 0x04};
  controller_event(u, csUnknown, sizeof(csUnknown));
  CHECK(F.connected && !btusb_finished(u, &exitCode));
  CHECK(!host_reads_event(u, event, sizeof(event)));
  control(u, 0, 0, 0, 0x20, version, sizeof(version));
  CHECK(F.submits == before + 2);
  bonded_flex_core_done(u);

  /* 5. Missing real Command Status stops after BSBT_DEFAULT_TIMEOUT_MS. */
  u = bonded_flex_core(1, 0);
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  txdone(u);
  F.now += BSBT_DEFAULT_TIMEOUT_MS;
  btusb_tick(u);
  F.now += BTUSB_TEARDOWN_GRACE_MS;
  CHECK(btusb_finished(u, &exitCode) && exitCode == BSBT_EXIT_TIMEOUT);
  bonded_flex_core_done(u);
}
/* Scope and generation races: non-0x13, non-Flex handle, unlinked, stale bond,
 * and prior ncmd=0 pass through; Disconnection Complete during HELD or READY
 * cancels immediately before same-handle reuse; teardown emits no late command. */
static void flex_disconnect_scope_and_races(void) {
  struct btusb *u = bonded_flex_core(1, 0);
  unsigned before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x16);
  CHECK(F.submits == before + 1);
  bonded_flex_core_done(u);

  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x41, 0x13);
  CHECK(F.submits == before + 1);
  bonded_flex_core_done(u);

  u = bonded_flex_core(0, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before + 1);
  bonded_flex_core_done(u);

  u = bonded_flex_core(1, 1); /* stale bond: never deferred */
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before + 1);
  bonded_flex_core_done(u);

  /* Prior ncmd=0 leaves controllerNoCredit=1 so no synthetic ncmd=1 escapes. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  uint8_t zeroCredit[6] = {0x0e, 4, 0, 0x01, 0x10, 0};
  controller_event(u, zeroCredit, sizeof(zeroCredit));
  uint8_t event[16];
  CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(zeroCredit));
  submit_flex_disconnect(u, 0x40, 0x13);
  CHECK(F.submits == before);
  CHECK(!host_reads_event(u, event, sizeof(event)));
  uint8_t nop[6] = {0x0e, 4, 1, 0, 0, 0};
  controller_event(u, nop, sizeof(nop));
  CHECK(F.submits == before + 1);
  bonded_flex_core_done(u);

  /* Link loss + immediate same-handle reuse in one drain during HELD. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  uint8_t down[6] = {0x05, 4, 0, 0x40, 0, 0x08};
  uint8_t connected[21] = {0x3e, 19, 1, 0, 0x40, 0, 0, 1,
                           0x11, 0x22, 0x33, 0x44, 0x55, 0xc6};
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, down, sizeof(down), 0, F.gen);
  record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, connected, sizeof(connected), 0, F.gen);
  btusb_transport_ready(u);
  CHECK(F.submits == before);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u);
  CHECK(F.submits == before);
  bonded_flex_core_done(u);

  /* Link loss during READY while waiting on flight cancels before submit. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  F.now += 14;
  uint8_t scanOff[5] = {0x0c, 0x20, 2, 0x00, 0x01};
  control(u, 0, 0, 0, 0x20, scanOff, sizeof(scanOff));
  CHECK(F.submits == before + 1);
  txdone(u);
  F.now += BTUSB_FLEX_DISCONNECT_HOLD_MS;
  btusb_tick(u); /* now READY, waiting on scanOff's 0x0e (hostCommands=1) */
  CHECK(F.submits == before + 1);
  controller_event(u, down, sizeof(down));
  controller_event(u, (uint8_t[]){0x0e, 4, 1, 0x0c, 0x20, 0}, 6);
  CHECK(F.submits == before + 1);
  bonded_flex_core_done(u);

  /* Teardown during HELD emits no late controller submission. */
  u = bonded_flex_core(1, 0);
  before = F.submits;
  submit_flex_disconnect(u, 0x40, 0x13);
  expect_flex_disconnect_status(u);
  bonded_flex_core_done(u);
  CHECK(F.submits == before);
}
static void runtime_flex_control(void) {
  char reply[BSBT_FLEX_CONTROL_REPLY]; int status;
  /* Disconnected selection delivers no packet. */
  struct btusb *u = setup(0); enumerate(u);
  CHECK(!btusb_flex_control(u, BSBT_FLEX_CONTROL_STATUS, 0, reply, sizeof(reply), &status) && !status &&
        !strcmp(reply, "keyboardConnected=0 keyboardBonded=0") && !F.submits);
  CHECK(!btusb_flex_control(u, BSBT_FLEX_CONTROL_STATUS, 1, reply, sizeof(reply), &status) &&
        status == BSBT_EXIT_USAGE);
  CHECK(!btusb_flex_control(u, BSBT_FLEX_CONTROL_LATENCY, 0, reply, sizeof(reply), &status) && !status && !F.submits);
  CHECK(!btusb_flex_control(u, BSBT_FLEX_CONTROL_HONOR_PEER, 1, reply, sizeof(reply), &status) && !status && !F.submits);
  CHECK(!btusb_flex_control(u, 99, 0, reply, sizeof(reply), &status) && status == BSBT_EXIT_USAGE);
  finish(u);
  for (unsigned mode = 0; mode < 5; ++mode) {
    u = setup(0); enumerate(u); runtime_flex_connect(u);
    CHECK(!btusb_flex_control(u, BSBT_FLEX_CONTROL_STATUS, 0, reply, sizeof(reply), &status) && !status &&
          !strcmp(reply, "keyboardConnected=1 keyboardBonded=0"));
    uint8_t version[3] = {1, 0x10, 0};
    host_command(u, version, sizeof(version)); /* TX done, but host response still outstanding */
    unsigned before = F.submits;
    CHECK(btusb_flex_control(u, BSBT_FLEX_CONTROL_LATENCY, 0, reply, sizeof(reply), &status) == 1);
    CHECK(!btusb_flex_control(u, BSBT_FLEX_CONTROL_LATENCY, 4, reply, sizeof(reply), &status) && status == BSBT_EXIT_TRANSPORT);
    btusb_tick(u); CHECK(F.submits == before); /* cannot steal an outstanding host credit */
    uint8_t cc[6] = {0x0e, 4, 1, 1, 0x10, 0};
    if (mode == 3) {
      uint8_t disc[6] = {5, 4, 0, 0x40, 0, 0x13};
      controller_event(u, disc, sizeof(disc));
      uint8_t discard[64]; CHECK(host_reads_event(u, discard, sizeof(discard)) == sizeof(disc));
    }
    controller_event(u, cc, sizeof(cc));
    uint8_t event[64]; CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(cc) && !memcmp(event, cc, sizeof(cc)));
    if (mode == 3) {
      /* Disconnect + reuse of exactly the same handle in a single drain/tick. */
      runtime_flex_connect(u); btusb_tick(u);
      CHECK(F.submits == before);
      CHECK(!btusb_flex_control_result(u, reply, sizeof(reply), &status) && status == BSBT_EXIT_TRANSPORT);
      finish(u); continue;
    }
    btusb_tick(u);
    CHECK(F.submits == before + 1 && F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + 17);
    const uint8_t expected[17] = {0x13, 0x20, 14, 0x40, 0, 6, 0, 9, 0, 0, 0, 200, 0, 0, 0, 0, 0};
    CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, expected, sizeof(expected)));
    uint64_t privateToken = F.token;
    /* bluetoothd queues the same opcode while our update owns the response. */
    uint8_t hostUpdate[17] = {0x13, 0x20, 14, 0x41, 0, 8, 0, 24, 0, 0, 0, 72, 0};
    control(u, 0, 0, 0, 0x20, hostUpdate, sizeof(hostUpdate));
    CHECK(F.submits == before + 1);
    if (mode == 4) {
      F.now += BSBT_FLEX_CONTROL_TIMEOUT_MS;
      btusb_tick(u);
      CHECK(!btusb_flex_control_result(u, reply, sizeof(reply), &status) && status == BSBT_EXIT_TIMEOUT);
      CHECK(F.submits == before + 1); /* timed-out private command never releases queued host command */
      finish(u); continue;
    }
    uint8_t cs[6] = {0x0f, 4, mode == 2 ? 0x0c : 0, 1, 0x13, 0x20};
    if (mode == 1) {
      record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, privateToken, F.gen); btusb_transport_ready(u);
      CHECK(btusb_flex_control_result(u, reply, sizeof(reply), &status) == 1);
    }
    controller_event(u, cs, sizeof(cs));
    CHECK(!host_reads_event(u, event, sizeof(event))); /* private status, including credits, stays private */
    if (mode != 1) {
      CHECK(btusb_flex_control_result(u, reply, sizeof(reply), &status) == 1);
      record(BSBT_RECORD_TX_COMPLETE, 0, NULL, 0, privateToken, F.gen); btusb_transport_ready(u);
    }
    CHECK(!btusb_flex_control_result(u, reply, sizeof(reply), &status) && status == (mode == 2 ? BSBT_EXIT_HCI : 0));
    btusb_tick(u);
    CHECK(F.submits == before + 2 && !memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, hostUpdate, sizeof(hostUpdate)));
    txdone(u);
    controller_event(u, cs, sizeof(cs)); /* same opcode now belongs to host */
    CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(cs) && !memcmp(event, cs, sizeof(cs)));
    uint8_t complete[12] = {0x3e, 10, 3, 0, 0x40, 0, 9, 0, 0, 0, 200, 0};
    controller_event(u, complete, sizeof(complete));
    CHECK(host_reads_event(u, event, sizeof(event)) == sizeof(complete) && !memcmp(event, complete, sizeof(complete)));
    CHECK(F.submits == before + 2); /* no private retry, even on command rejection */
    finish(u);
  }
}
static void passive_submit_boundary(void) {
  const int completions[]={kIOReturnSuccess,kIOReturnError,kIOReturnAborted};
  for (unsigned i=0; i<sizeof(completions)/sizeof(completions[0]); ++i) {
    const int completion=completions[i];
    struct btusb *u=setup(0); enumerate(u);
    static const uint8_t keyboard[6]={0x11,0x22,0x33,0x44,0x55,0xc6};
    uint8_t publicAddress[12]={0x0e,10,1,9,0x10,0,1,2,3,4,5,6},tk[16]={0};
    struct btusb_flex *f=btusb_flex_of(u);
    btusb_flex_controller_event(f,publicAddress,sizeof(publicAddress));
    CHECK(!btusb_flex_arm(f,keyboard,1,tk,30,BTUSB_FLEX_JUST_WORKS));
    uint8_t version[]={1,0x10,0}; control(u,0,0,0,0x20,version,sizeof(version));
    uint8_t create[28]={0x0d,0x20,25,0x60,0,0x30,0,0,1}; memcpy(create+9,keyboard,6);create[15]=3;
    control(u,0,0,0,0x20,create,sizeof(create));
    struct btusb_flex_attempt_record r;
    CHECK(!btusb_flex_attempt_readout(f,&r)); /* queued behind another USB TX */
    txdone(u); btusb_tick(u);
    CHECK(btusb_flex_attempt_readout(f,&r) && r.create_tx==1 && r.own_type==0 && r.peer_type==1);
    /* Original status may precede USB TX completion and is consumed once. */
    uint8_t status[]={0x0f,4,0,1,0x0d,0x20}; controller_event(u,status,sizeof(status));
    CHECK(btusb_flex_attempt_readout(f,&r) && r.create_reply.status_seen && r.create_tx==1);
    record(BSBT_RECORD_TX_COMPLETE,0,NULL,0,F.token,F.gen);
    p32(F.q[F.tail-1].b,32,(uint32_t)completion);
    btusb_transport_ready(u);
    CHECK(btusb_flex_attempt_readout(f,&r) && r.create_tx==(completion?3:2) && r.create_reply.status_seen);
    if(completion) CHECK(r.terminal);
    if(completion==kIOReturnAborted) {
      int exitCode=0;
      CHECK(F.connected && !btusb_finished(u,&exitCode));
    }
    finish(u);
  }
}
static void flex_core_transcript(void) {
  testLog = tmpfile(); CHECK(testLog);
  testCompatStaticRandom = 1;
  aclSubmits = 0;
  struct btusb *u = setup(0); enumerate(u);
  static const uint8_t pub[6] = {0xc5, 0xa7, 0xf5, 0xeb, 0x65, 0x9c};
  static const uint8_t kbd[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0xc6};
  uint8_t ev[64];
  uint8_t bd[12] = {0x0e, 10, 1, 0x09, 0x10, 0};
  memcpy(bd + 6, pub, 6);
  controller_event(u, bd, sizeof(bd));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == sizeof(bd) && !memcmp(ev, bd, sizeof(bd)));
  struct o_keyboard k; memset(&k, 0, sizeof(k));
  arc4random_buf(k.tk, 16); memcpy(k.addr, kbd, 6); memcpy(k.ia, pub, 6);
  arc4random_buf(k.ltk, 16); arc4random_buf(k.irk, 16); arc4random_buf(k.rnd, 8);
  CHECK(!btusb_flex_arm(btusb_flex_of(u), kbd, 1, k.tk, 0, BTUSB_FLEX_JUST_WORKS));
  /* Scanning: synthetic reports reach bluetoothd on the next tick. */
  uint8_t scan[5] = {0x0c, 0x20, 2, 1, 0};
  host_command(u, scan, sizeof(scan));
  btusb_tick(u);
  unsigned n = host_reads_event(u, ev, sizeof(ev));
  CHECK(n > 14 && ev[0] == 0x3e && ev[2] == 0x02 && !memcmp(ev + 6, kbd, 6));
  CHECK(host_reads_event(u, ev, sizeof(ev)) > 14 && ev[4] == 0x04);
  /* Create Connection: the controller receives own address type public. */
  uint8_t cc[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
  memcpy(cc + 9, kbd, 6); cc[15] = 1;
  host_command(u, cc, sizeof(cc));
  CHECK(cc[15] == 0);
  uint8_t done[21] = {0x3e, 19, 0x01, 0, 0x40, 0, 0, 1};
  memcpy(done + 8, kbd, 6);
  controller_event(u, done, sizeof(done));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == sizeof(done) && !memcmp(ev, done, sizeof(done)));
  /* bluetoothd's own random address: the bridge's injected one (none here
   * without a Reset), so it predicts public; use public. */
  struct o_host h; memset(&h, 0, sizeof(h));
  memcpy(h.ia, pub, 6); h.iat = 0; memcpy(h.ra, kbd, 6); h.rat = 1; arc4random_buf(h.irk, 16);
  uint8_t pdu[32], acl[64], reply[32];
  unsigned hostPackets = 0;
  unsigned m = o_host_request(&h, pdu);
  while (m) {
    unsigned len = o_acl(0x40, 0, pdu, m, acl);
    ++hostPackets;
    len = host_acl(u, acl, len);
    unsigned r = o_keyboard_rx(&k, acl + 8, len - 8, reply);
    if (!r) break;
    len = o_acl(0x40, 2, reply, r, acl);
    len = controller_acl(u, acl, len);
    m = o_host_rx(&h, acl + 8, len - 8, pdu);
  }
  CHECK(h.ready && !h.failed && !k.failed);
  CHECK(hostPackets == 3 && aclSubmits == hostPackets);
  /* Number Of Completed Packets for those three passes through unchanged. */
  uint8_t nocp[7] = {0x13, 5, 1, 0x40, 0, 3, 0};
  controller_event(u, nocp, sizeof(nocp));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == sizeof(nocp) && !memcmp(ev, nocp, sizeof(nocp)));
  uint8_t enc[31] = {0x19, 0x20, 28, 0x40, 0};
  memcpy(enc + 15, h.stk, 16);
  host_command(u, enc, sizeof(enc));
  CHECK(!memcmp(enc + 15, k.stk, 16));
  uint8_t change[6] = {0x08, 4, 0, 0x40, 0, 1};
  controller_event(u, change, sizeof(change));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == sizeof(change));
  for (unsigned i = 0; (m = o_keyboard_dist(&k, i, pdu)); ++i) {
    unsigned len = o_acl(0x40, 2, pdu, m, acl);
    CHECK(controller_acl(u, acl, len) == len && !memcmp(acl + 8, pdu, m));
  }
  for (unsigned i = 0; (m = o_host_dist(&h, i, pdu)); ++i) {
    unsigned len = o_acl(0x40, 0, pdu, m, acl);
    ++hostPackets;
    CHECK(host_acl(u, acl, len) == len && !memcmp(acl + 8, pdu, m));
  }
  CHECK(aclSubmits == hostPackets);
  struct btusb_flex_status st;
  btusb_flex_status(btusb_flex_of(u), &st);
  CHECK(st.lastResult == BTUSB_FLEX_RESULT_BONDED && st.recordValid);
  CHECK(btusb_flex_secrets_clear(btusb_flex_of(u)));
  finish(u);
  rewind(testLog); static char log[65536];
  size_t got = fread(log, 1, sizeof(log) - 1, testLog); log[got] = 0;
  CHECK(strstr(log, "HCI params 0x2019 plen=28 redacted"));
  CHECK(strstr(log, "flex compat 0x200d own_address_type 0x01->0x00 (keyboard)"));
  CHECK(strstr(log, "flex compat 0x2019 STK replaced"));
  CHECK(strstr(log, "flex pairing bonded keyboard C6:55:44:33:22:11 (random)"));
  const uint8_t *secrets[] = {k.tk, k.stk, k.ltk, k.irk, h.irk, h.stk, h.mrand, k.srand};
  for (unsigned i = 0; i < sizeof(secrets) / sizeof(secrets[0]); ++i) {
    char a[40], b[64];
    for (unsigned j = 0; j < 16; ++j) {
      (void)snprintf(a + 2 * j, 3, "%02x", secrets[i][j]);
      (void)snprintf(b + 3 * j, 4, " %02x", secrets[i][j]);
    }
    CHECK(!strstr(log, a) && !strstr(log, b));
  }
  fclose(testLog); testLog = NULL; testCompatStaticRandom = 0;
}
/* bluetoothd masks LE PHY Update Complete, so the PHY features that would
 * make it wait for one are hidden from it; DLE stays visible. */
static void le_event_mask_compat(void) {
  static const struct { uint8_t command[11]; unsigned length; int rewritten; } cases[] = {
    {{0x01, 0x20, 8, 0x1f, 0, 0, 0, 0, 0, 0, 0}, 11, 1},
    {{0x01, 0x20, 8, 0x5f, 0, 0, 0, 0, 0, 0, 0}, 11, 0},
    {{0x01, 0x20, 7, 0x1f, 1, 2, 3, 4, 5, 6}, 10, 0},
  };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    testLog = tmpfile(); CHECK(testLog); testVerbose = 0;
    struct btusb *u = setup(0); enumerate(u);
    uint8_t command[11], expected[11];
    memcpy(command, cases[i].command, sizeof(command));
    memcpy(expected, command, sizeof(expected));
    if (cases[i].rewritten) expected[3] |= 0x40;
    control(u, 0, 0, 0, 0x21, command, cases[i].length);
    CHECK(F.submits == 1 && F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + cases[i].length);
    CHECK(!memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, expected, cases[i].length));
    CHECK(!memcmp(command, cases[i].command, sizeof(command)));
    txdone(u);
    uint8_t event[] = {0x3e, 11, 0x07, 0x40, 0, 0xfb, 0, 0x48, 8, 0xfb, 0, 0x48, 8};
    uint8_t received[sizeof(event)] = {0};
    record(BSBT_RECORD_PACKET, BSBT_PACKET_EVENT, event, sizeof(event), 0, F.gen);
    btusb_transport_ready(u);
    IOUSBHostCIMessage in[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, received, sizeof(received)), {0}};
    ring(u, BTUSB_EVENT_EP, in);
    CHECK(F.ep[BTUSB_EVENT_EP].length == sizeof(event) && !memcmp(received, event, sizeof(event)));
    F.ep[BTUSB_EVENT_EP].next = NULL; finish(u);
    rewind(testLog); char log[4096];
    size_t n = fread(log, 1, sizeof(log) - 1, testLog); log[n] = 0;
    const char *rewrite = strstr(log, "HCI compat 0x2001 event_mask 1f 00 00 00 00 00 00 00 -> 5f 00 00 00 00 00 00 00");
    CHECK((rewrite != NULL) == cases[i].rewritten);
    if (rewrite) CHECK(!strstr(rewrite + 1, "HCI compat 0x2001"));
    fclose(testLog); testLog = NULL;
  }
}
static void le_features_compat(void) {
  /* Intel BE201-shaped reply: LE features 0x7f 0x59 ... */
  uint8_t e[14] = {0x0e, 12, 1, 0x03, 0x20, 0, 0x7f, 0x59, 0x01, 0, 0, 0, 0, 0};
  CHECK(btusb_compat_le_features(e, sizeof(e)) == 1);
  CHECK(e[6] == 0x7f && e[7] == 0x50 && e[8] == 0x01); /* DLE (bit 5) kept */
  CHECK(btusb_compat_le_features(e, sizeof(e)) == 0); /* idempotent */
  uint8_t failed[14] = {0x0e, 12, 1, 0x03, 0x20, 0x01, 0x7f, 0x59};
  CHECK(btusb_compat_le_features(failed, sizeof(failed)) == 0 && failed[6] == 0x7f);
  uint8_t other[14] = {0x0e, 12, 1, 0x1c, 0x20, 0, 0x7f, 0x59};
  CHECK(btusb_compat_le_features(other, sizeof(other)) == 0 && other[7] == 0x59);
  uint8_t shortEvent[13] = {0x0e, 11, 1, 0x03, 0x20, 0, 0x7f, 0x59};
  CHECK(btusb_compat_le_features(shortEvent, sizeof(shortEvent)) == 0);
}
/* SCO over 0x83/0x03 (#601). Frames carry their 1 ms frame number. */
static IOUSBHostCIMessage iso(void *b, unsigned n, uint64_t frame) {
  IOUSBHostCIMessage m = msg(IOUSBHostCIMessageTypeIsochronousTransfer, b, n);
  m.control |= (uint32_t)(frame & 0xff)
               << IOUSBHostCIIsochronousTransferControlFrameNumberPhase;
  return m;
}
static void sco_link(struct btusb *u, unsigned h) {
  uint8_t e[19] = {0x2c, 17, 0, (uint8_t)h, (uint8_t)(h >> 8), 1, 2, 3, 4, 5, 6,
                   2, 6, 4, 60, 0, 60, 0, 2};
  controller_event(u, e, sizeof(e));
}
static void sco_unlink(struct btusb *u, unsigned h) {
  uint8_t e[6] = {0x05, 4, 0, (uint8_t)h, (uint8_t)(h >> 8), 0x13};
  controller_event(u, e, sizeof(e));
}
static void sco_open(struct btusb *u, unsigned alt) {
  control(u, 11, alt, 1, 1, NULL, 0);
  CHECK(F.ep[0].status == IOUSBHostCIMessageStatusSuccess);
  if (!F.ep[0x83].exists) command(u, IOUSBHostCIMessageTypeEndpointCreate, 0x83, 0);
  if (!F.ep[3].exists) command(u, IOUSBHostCIMessageTypeEndpointCreate, 3, 0);
}
/* One 1 ms frame passes. */
static void frame_tick(struct btusb *u) {
  F.now++;
  btusb_tick(u);
}
static void controller_sco(struct btusb *u, unsigned h, const uint8_t *p, unsigned n) {
  uint8_t b[258] = {(uint8_t)h, (uint8_t)(h >> 8), (uint8_t)n};
  memcpy(b + 3, p, n);
  record(BSBT_RECORD_PACKET, BSBT_PACKET_SCO, b, n + 3, 0, F.gen);
  btusb_transport_ready(u);
}
static void controller_sco_raw(struct btusb *u, const uint8_t *b, unsigned n) {
  record(BSBT_RECORD_PACKET, BSBT_PACKET_SCO, b, n, 0, F.gen);
  btusb_transport_ready(u);
}
static int submitted_sco(const uint8_t *b, unsigned n) {
  return F.submitted[4] == BSBT_PACKET_SCO &&
         F.submittedLength == BSBT_SUBMIT_HEADER_SIZE + n &&
         !memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, b, n);
}
static int log_has(const char *needle) {
  static char text[65536];
  fflush(testLog);
  rewind(testLog);
  size_t n = fread(text, 1, sizeof(text) - 1, testLog);
  text[n] = 0;
  fseek(testLog, 0, SEEK_END);
  return strstr(text, needle) != NULL;
}
static void sco_packet(uint8_t *b, unsigned h, unsigned length, unsigned seed) {
  b[0] = (uint8_t)h;
  b[1] = (uint8_t)(h >> 8);
  b[2] = (uint8_t)length;
  for (unsigned i = 0; i < length; ++i) b[3 + i] = (uint8_t)(seed + i);
}
static void sco_alternates(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  for (unsigned a = 0; a < 6; a++) {
    control(u, 11, a, 1, 1, NULL, 0);
    CHECK(F.ep[0].state == IOUSBHostCIEndpointStateActive);
    uint8_t b = 99;
    control(u, 10, 0, 1, 0x81, &b, 1);
    CHECK(b == a);
    CHECK(btusb_tick_interval_ms(u) == (a ? BTUSB_SCO_TICK_MS : BTUSB_TICK_MS));
  }
  CHECK(log_has("SCO alternate 4 -> 5 mps=49 links=0"));
  /* An alternate change drops a packet half received at the old size. */
  sco_link(u, 0x00b);
  sco_open(u, 2);
  uint8_t p[51], q[27];
  sco_packet(p, 0x00b, 48, 0);
  sco_packet(q, 0x00b, 24, 100);
  IOUSBHostCIMessage half[2] = {iso(p, 17, F.now), {0}};
  ring(u, 3, half);
  CHECK(F.ep[3].completions == 1 && F.ep[3].length == 17 && F.submits == 0);
  sco_open(u, 1);
  IOUSBHostCIMessage out[4] = {iso(q, 9, F.now), iso(q + 9, 9, F.now), iso(q + 18, 9, F.now), {0}};
  ring(u, 3, out);
  CHECK(F.ep[3].completions == 4 && F.submits == 1 && submitted_sco(q, sizeof(q)));
  txdone(u);
  control(u, 11, 0, 1, 1, NULL, 0);
  CHECK(btusb_tick_interval_ms(u) == BTUSB_TICK_MS);
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* CoreAudio opening the CVSD HFP input appears here as a synchronous-connection
 * command. A reconnect repeats that command after the old link and USB
 * alternate have been cleared; the bridge does not choose macOS's default
 * input route. This runs the production command, link, isochronous and ACL
 * paths that the owner-present microphone check observes. */
static void sco_hfp_lifecycle(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t voice[] = {0x26, 0x0c, 2, 0x60, 0x00};
  uint8_t setupLegacy[] = {0x28, 0x04, 17, 0x00, 0x01,
                           0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0,
                           0x0c, 0, 0x60, 0, 1, 0xc4, 0x03};
  uint8_t acceptLegacy[] = {0x29, 0x04, 21, 1, 2, 3, 4, 5, 6,
                            0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0,
                            0x0c, 0, 0x60, 0, 1, 0xc4, 0x03};
  /* Enhanced CVSD carries 16-bit linear PCM over HCI in both directions. */
  uint8_t setupEnhanced[62] = {0x3d, 0x04, 59, 0, 1, [13]=2, [18]=2,
                               [35]=4, [40]=4, [45]=16, [47]=16};
  uint8_t acceptEnhanced[66] = {0x3e, 0x04, 63, 1, 2, 3, 4, 5, 6, [17]=2, [22]=2,
                                [39]=4, [44]=4, [49]=16, [51]=16};
  host_command(u, voice, sizeof(voice));
  host_command(u, setupLegacy, sizeof(setupLegacy));
  host_command(u, acceptLegacy, sizeof(acceptLegacy));
  host_command(u, setupEnhanced, sizeof(setupEnhanced));
  host_command(u, acceptEnhanced, sizeof(acceptEnhanced));
  CHECK(log_has("HCI SCO voice setting=0x0060 codec=CVSD"));
  CHECK(log_has("HCI SCO setup opcode=0x0428 handle=0x100 tx=8000 rx=8000 max-latency=12 voice=0x0060 codec=CVSD"));
  CHECK(log_has("HCI SCO accept opcode=0x0429 tx=8000 rx=8000 max-latency=12 voice=0x0060 codec=CVSD"));
  CHECK(log_has("HCI SCO setup opcode=0x043d plen=59"));
  CHECK(log_has("HCI SCO accept opcode=0x043e plen=63"));

  sco_link(u, 0x00b);
  sco_open(u, 2);
  uint8_t out[27], payload[60] = {0}, in[17], acl[8] = {0x0c, 0x20, 4, 0, 1, 2, 3, 4};
  sco_packet(out, 0x00b, 24, 1);
  IOUSBHostCIMessage outFrames[3] = {iso(out, 17, F.now), iso(out + 17, 10, F.now + 1), {0}};
  ring(u, 3, outFrames);
  frame_tick(u);
  CHECK(F.submits == 6 && submitted_sco(out, sizeof(out)));
  txdone(u);
  controller_sco(u, 0x00b, payload, sizeof(payload));
  IOUSBHostCIMessage inFrames[2] = {iso(in, sizeof(in), F.now), {0}};
  ring(u, 0x83, inFrames);
  CHECK(F.ep[0x83].length == sizeof(in));
  CHECK(host_acl(u, acl, sizeof(acl)) == sizeof(acl));
  sco_unlink(u, 0x00b);
  control(u, 11, 0, 1, 1, NULL, 0);

  /* The second CoreAudio open uses the same controller handle after cleanup. */
  host_command(u, setupLegacy, sizeof(setupLegacy));
  sco_link(u, 0x00b);
  sco_open(u, 1);
  sco_packet(out, 0x00b, 24, 9);
  IOUSBHostCIMessage reopened[4] = {iso(out, 9, F.now), iso(out + 9, 9, F.now + 1),
                                   iso(out + 18, 9, F.now + 2), {0}};
  ring(u, 3, reopened);
  frame_tick(u);
  frame_tick(u);
  CHECK(submitted_sco(out, sizeof(out)));
  txdone(u);
  sco_unlink(u, 0x00b);
  CHECK(log_has("SCO link up handle=0x00b type=eSCO air_mode=2 alt=0 links=1"));
  CHECK(log_has("SCO alternate 0 -> 2 mps=17 links=1"));
  CHECK(log_has("SCO alternate 0 -> 1 mps=9 links=1"));
  CHECK(log_has("sco tx=2 rx=1 setup=3 accept=2"));
  CHECK(log_has("traffic acl tx=1 rx=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* Synchronous commands are fixed-size Core-spec records. HCI framing alone is
 * insufficient: a wrong opcode-specific length stays observable as malformed
 * and must not advance the normal setup/accept acceptance counters. */
static void sco_enhanced_command_lengths(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t legacySetup[19] = {0x28, 0x04, 16};
  uint8_t legacyAccept[23] = {0x29, 0x04, 20};
  uint8_t enhancedSetup[61] = {0x3d, 0x04, 58};
  uint8_t enhancedAccept[65] = {0x3e, 0x04, 62};
  host_command(u, legacySetup, sizeof(legacySetup));
  host_command(u, legacyAccept, sizeof(legacyAccept));
  host_command(u, enhancedSetup, sizeof(enhancedSetup));
  host_command(u, enhancedAccept, sizeof(enhancedAccept));
  CHECK(log_has("HCI SCO setup opcode=0x0428 malformed plen=16 expected=17"));
  CHECK(log_has("HCI SCO accept opcode=0x0429 malformed plen=20 expected=21"));
  CHECK(log_has("HCI SCO setup opcode=0x043d malformed plen=58 expected=59"));
  CHECK(log_has("HCI SCO accept opcode=0x043e malformed plen=62 expected=63"));
  sco_link(u, 0x00b);
  sco_unlink(u, 0x00b);
  CHECK(log_has("sco tx=0 rx=0 setup=0 accept=0 in-frames=0 underflow=0 in-dropped=0 out-dropped=0 bad-handle=0 alt=0 links=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* A periodic traffic line can coincide with the end of a recording. Link-down
 * must still force a second production stats line with identical counters and
 * links=0, because that line is the device-run cleanup acceptance evidence. */
static void sco_forced_final_stats(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 2);
  uint8_t payload[60] = {0};
  controller_sco(u, 0x00b, payload, sizeof(payload));
  F.now += BTUSB_STATS_MS;
  btusb_tick(u);
  CHECK(log_has("sco tx=0 rx=1 setup=0 accept=0 in-frames=0 underflow=0 in-dropped=0 out-dropped=0 bad-handle=0 alt=2 links=1"));
  sco_unlink(u, 0x00b);
  CHECK(log_has("sco tx=0 rx=1 setup=0 accept=0 in-frames=0 underflow=0 in-dropped=0 out-dropped=0 bad-handle=0 alt=2 links=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* Host to controller: packets straddle frames, each frame waits for its 1 ms. */
static void sco_out_frames(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 2);
  uint8_t s[54];
  sco_packet(s, 0x00b, 24, 0);
  sco_packet(s + 27, 0x00b, 24, 50);
  uint64_t f = F.now;
  IOUSBHostCIMessage m[5] = {iso(s, 17, f), iso(s + 17, 17, f + 1), iso(s + 34, 17, f + 2),
                             iso(s + 51, 3, f + 3), {0}};
  ring(u, 3, m);
  CHECK(F.ep[3].completions == 1 && F.ep[3].length == 17 && F.submits == 0);
  btusb_tick(u); /* same frame: nothing more is due */
  CHECK(F.ep[3].completions == 1);
  frame_tick(u);
  CHECK(F.ep[3].completions == 2 && F.submits == 1 && submitted_sco(s, 27));
  frame_tick(u);
  CHECK(F.ep[3].completions == 3 && F.submits == 1);
  txdone(u);
  CHECK(F.submits == 1);
  frame_tick(u);
  CHECK(F.ep[3].completions == 4 && F.ep[3].length == 3 &&
        F.ep[3].status == IOUSBHostCIMessageStatusSuccess);
  CHECK(F.submits == 2 && submitted_sco(s + 27, 27));
  txdone(u);
  finish(u);
}
/* A real eSCO handle survives retained D3. Complete USB OUT frames on the
 * same pipe, discarding audio whose frame passed while the radio was parked. */
static void sco_retained_suspend(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 9);
  sco_open(u, 2);
  uint8_t audio[24];
  sco_packet(audio, 9, 9, 1);
  sco_packet(audio + 12, 9, 9, 2);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_SUSPENDED, NULL, 0, 0, F.gen);
  btusb_transport_ready(u);
  IOUSBHostCIMessage first[] = {iso(audio, 7, F.now), {0}};
  ring(u, BTUSB_SCO_OUT_EP, first);
  CHECK(!F.submits && F.ep[3].completions == 1);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_RECOVERING, NULL, 0, 0, F.gen);
  record(BSBT_RECORD_STATE_CHANGED, BSBT_STATE_ONLINE, NULL, 0, 0, ++F.gen);
  btusb_transport_ready(u);
  IOUSBHostCIMessage next[] = {iso(audio + 7, 17, F.now + 1), {0}};
  frame_tick(u);
  ring(u, BTUSB_SCO_OUT_EP, next);
  CHECK(F.submits == 1 && submitted_sco(audio + 12, 12));
  F.ep[3].next = NULL;
  txdone(u);
  finish(u);
}

/* Resume services an old OUT descriptor after the eight-bit frame counter
 * wraps, with an unfinished IN group and more microphone samples in the FIFO. */
static void sco_parked_frames(void) {
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 9);
  sco_open(u, 2);
  uint8_t mic[96], in[17] = {0}, out[12];
  memset(mic, 0x42, sizeof(mic));
  controller_sco(u, 9, mic, sizeof(mic));
  IOUSBHostCIMessage read[] = {iso(in, sizeof(in), F.now), {0}};
  ring(u, BTUSB_SCO_IN_EP, read);
  CHECK(F.ep[0x83].length == sizeof(in) && in[3] == 0x42);
  sco_packet(out, 9, 9, 1);
  IOUSBHostCIMessage late[] = {iso(out, sizeof(out), F.now + 1), {0}};
  ring(u, BTUSB_SCO_OUT_EP, late);
  enter_park(u);
  CHECK(!F.submits && !F.ep[3].completions);
  F.now += 256;
  leave_park(u);
  CHECK(!F.submits && F.ep[3].completions == 1);
  read[0] = iso(in, sizeof(in), F.now);
  ring(u, BTUSB_SCO_IN_EP, read);
  CHECK(F.ep[0x83].length == 0);
  memset(mic, 0x17, sizeof(mic));
  controller_sco(u, 9, mic, sizeof(mic));
  read[0] = iso(in, sizeof(in), F.now + 1);
  ring(u, BTUSB_SCO_IN_EP, read);
  frame_tick(u);
  CHECK(F.ep[0x83].length == sizeof(in) && in[3] == 0x17);
  F.ep[0x83].next = F.ep[3].next = NULL;
  finish(u);
}

/* Controller to host: 60-byte controller packets re-cut to 48 per 3 frames. */
static void sco_in_frames(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 2);
  uint8_t payload[180];
  for (unsigned i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)i;
  controller_sco(u, 0x00b, payload, 60);
  controller_sco(u, 0x00b, payload + 60, 60);
  uint8_t in[8][17];
  memset(in, 0xee, sizeof(in));
  uint64_t f = F.now;
  IOUSBHostCIMessage m[9];
  for (unsigned i = 0; i < 8; ++i) m[i] = iso(in[i], 17, f + i);
  memset(&m[8], 0, sizeof(m[8]));
  ring(u, 0x83, m);
  CHECK(F.ep[0x83].completions == 1 && F.ep[0x83].length == 17);
  for (unsigned i = 1; i < 7; ++i) {
    frame_tick(u);
    CHECK(F.ep[0x83].completions == i + 1);
    CHECK(F.ep[0x83].length == (i < 6 ? 17u : 0u)); /* frame 6: 24 bytes left, underflow */
  }
  for (unsigned g = 0; g < 2; ++g) {
    uint8_t *b = in[3 * g];
    CHECK(b[0] == 0x0b && b[1] == 0 && b[2] == 48);
    for (unsigned i = 0; i < 48; ++i) CHECK(b[3 + i] == (uint8_t)(48 * g + i));
  }
  controller_sco(u, 0x00b, payload + 120, 60);
  frame_tick(u);
  CHECK(F.ep[0x83].completions == 8 && F.ep[0x83].length == 17);
  CHECK(in[7][0] == 0x0b && in[7][2] == 48 && in[7][3] == 96);
  sco_unlink(u, 0x00b);
  CHECK(log_has("SCO link up handle=0x00b type=eSCO air_mode=2 alt=0 links=1"));
  CHECK(log_has("SCO link down handle=0x00b reason=0x13 links=0"));
  CHECK(log_has("sco tx=0 rx=3 setup=0 accept=0 in-frames=8 underflow=1 in-dropped=0 out-dropped=0 bad-handle=0 alt=2 links=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* A headset can reconnect with the same handle while USB still has bandwidth
 * selected. Closing its link must discard both the unfinished IN packet and
 * the queued samples before the next microphone stream uses endpoint 0x83. */
static void sco_mic_reconnect(unsigned alt, unsigned frameBytes, unsigned payloadBytes) {
  struct btusb *u = setup(0);
  enumerate(u);
  const unsigned handle = 0x10b;
  sco_link(u, handle);
  sco_open(u, alt);
  uint8_t samples[240];
  memset(samples, 0xee, sizeof(samples));
  controller_sco(u, handle, samples, sizeof(samples));
  uint8_t packet[51] = {0};
  IOUSBHostCIMessage first[] = {iso(packet, frameBytes, F.now), {0}};
  ring(u, BTUSB_SCO_IN_EP, first);
  CHECK(F.ep[BTUSB_SCO_IN_EP].length == frameBytes && packet[3] == 0xee);
  sco_unlink(u, handle);
  sco_link(u, handle);

  for (unsigned i = 0; i < sizeof(samples); ++i) samples[i] = (uint8_t)i;
  controller_sco(u, handle, samples, sizeof(samples));
  F.now = 254; /* The first three scheduled frames straddle the eight-bit wrap. */
  IOUSBHostCIMessage reads[4] = {0};
  for (unsigned offset = 0; offset < sizeof(samples); offset += payloadBytes) {
    for (unsigned i = 0; i < 3; ++i)
      reads[i] = iso(packet + i * frameBytes, frameBytes, F.now + i + 1);
    unsigned before = F.ep[BTUSB_SCO_IN_EP].completions;
    ring(u, BTUSB_SCO_IN_EP, reads);
    CHECK(F.ep[BTUSB_SCO_IN_EP].completions == before);
    for (unsigned i = 1; i <= 3; ++i) {
      frame_tick(u);
      CHECK(F.ep[BTUSB_SCO_IN_EP].completions == before + i);
      CHECK(F.ep[BTUSB_SCO_IN_EP].length == frameBytes);
    }
    CHECK(packet[0] == 0x0b && packet[1] == 0x01 && packet[2] == payloadBytes);
    CHECK(!memcmp(packet + 3, samples + offset, payloadBytes));
  }
  sco_unlink(u, handle);
  finish(u);
}
static void sco_overflow(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 5);
  uint8_t payload[60] = {0};
  for (unsigned i = 0; i < 20; ++i) controller_sco(u, 0x00b, payload, 60); /* 1200 > FIFO */
  /* 34 host packets in one service pass: the queue holds 32, the two oldest drop. */
  static uint8_t p[34][27];
  IOUSBHostCIMessage m[35];
  for (unsigned i = 0; i < 34; ++i) {
    sco_packet(p[i], 0x00b, 24, i);
    m[i] = iso(p[i], 27, F.now);
  }
  memset(&m[34], 0, sizeof(m[34]));
  ring(u, 3, m);
  CHECK(F.ep[3].completions == 34 && F.submits == 1 && submitted_sco(p[2], 27));
  for (unsigned i = 3; i < 34; ++i) {
    txdone(u);
    CHECK(submitted_sco(p[i], 27));
  }
  txdone(u);
  CHECK(F.submits == 32);
  sco_unlink(u, 0x00b);
  CHECK(log_has("sco tx=32 rx=20 setup=0 accept=0 in-frames=0 underflow=0 in-dropped=3 out-dropped=2 bad-handle=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* The controller can only deliver one complete HCI SCO packet. The production
 * ABI rejects a hardware record whose header length disagrees with the record;
 * the USB core separately rejects a framed packet whose handle has no live
 * synchronous link. Neither may enter endpoint 0x83. */
static void sco_malformed_input(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  const uint8_t truncated[] = {0x0b, 0x00, 4, 1, 2};
  controller_sco_raw(u, truncated, sizeof(truncated));
  CHECK(log_has("stop: malformed kernel record"));
  finish(u);
  fclose(testLog);

  testLog = tmpfile(); CHECK(testLog);
  u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 2);
  const uint8_t unknown[] = {0x0c, 0x00, 2, 3, 4};
  controller_sco_raw(u, unknown, sizeof(unknown));
  uint8_t in[17] = {0};
  IOUSBHostCIMessage read[2] = {iso(in, sizeof(in), F.now), {0}};
  ring(u, 0x83, read);
  CHECK(F.ep[0x83].length == 0);
  sco_unlink(u, 0x00b);
  CHECK(log_has("bad-handle=1"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* #601 link readout: reason codes, credits returned, flushes, sniff, role, Read Clock. */
static void link_readout(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  const uint8_t up[13] = {0x03, 11, 0, 0x00, 0x01, 0xa3, 0x48, 0x54, 0xd4, 0xf4, 0x20, 1, 0};
  const uint8_t mode[8] = {0x14, 6, 0, 0x00, 0x01, 0, 0, 0};
  const uint8_t role[10] = {0x12, 8, 0, 0xa3, 0x48, 0x54, 0xd4, 0xf4, 0x20, 0};
  const uint8_t clock[14] = {0x0e, 12, 1, 0x07, 0x14, 0, 0x00, 0x01, 0x78, 0x56, 0x34, 0x12, 0x01, 0x00};
  const uint8_t nocp[11] = {0x13, 9, 2, 0x00, 0x01, 3, 0, 0x40, 0x00, 2, 0};
  const uint8_t flush[4] = {0x11, 2, 0x00, 0x01};
  const uint8_t badNocp[7] = {0x13, 5, 2, 0x00, 0x01, 9, 0}; /* count says 2 handles, holds 1 */
  const uint8_t down[6] = {0x05, 4, 0, 0x00, 0x01, 0x08};
  controller_event(u, up, sizeof(up));
  controller_event(u, mode, sizeof(mode));
  controller_event(u, role, sizeof(role));
  controller_event(u, clock, sizeof(clock));
  controller_event(u, nocp, sizeof(nocp));
  controller_event(u, flush, sizeof(flush));
  controller_event(u, badNocp, sizeof(badNocp));
  controller_event(u, down, sizeof(down));
  CHECK(log_has("HCI link up handle=0x100 status=0x00 type=1"));
  CHECK(log_has("HCI mode change handle=0x100 status=0x00 mode=0 interval=0"));
  CHECK(log_has("HCI role change status=0x00 role=0"));
  CHECK(log_has("HCI read clock status=0x00 handle=0x100 clock=0x12345678 accuracy=1"));
  CHECK(log_has("HCI flush occurred handle=0x100"));
  CHECK(log_has("HCI link down handle=0x100 status=0x00 reason=0x08"));
  sco_link(u, 0x00b);
  sco_unlink(u, 0x00b); /* forces the traffic line */
  CHECK(log_has("links=0 acl-done=5 flushed=1"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* #601 Read Clock, Which_Clock 0: the reply carries the handle bluetoothd sent;
 * failures, Which_Clock 1 and matching replies pass unchanged, in order. */
static void read_clock_handle(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  uint8_t ev[32];
  uint8_t local[6] = {0x07, 0x14, 3, 0x00, 0x01, 0x00};
  uint8_t piconet[6] = {0x07, 0x14, 3, 0x00, 0x01, 0x01};
  const uint8_t zero[14] = {0x0e, 12, 1, 0x07, 0x14, 0, 0x00, 0x00, 0x78, 0x56, 0x34, 0x12, 0x00, 0x00};
  const uint8_t failed[6] = {0x0e, 4, 1, 0x07, 0x14, 0x12};
  const uint8_t same[14] = {0x0e, 12, 1, 0x07, 0x14, 0, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x00};
  host_command(u, local, sizeof(local));
  controller_event(u, zero, sizeof(zero));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == 14);
  CHECK(ev[5] == 0 && ev[6] == 0x00 && ev[7] == 0x01 && !memcmp(ev + 8, zero + 8, 6));
  CHECK(log_has("HCI compat 0x1407 read clock handle 0x000 -> 0x100 (local clock)"));
  CHECK(log_has("HCI read clock status=0x00 handle=0x000 clock=0x12345678")); /* readout shows the controller's */
  host_command(u, local, sizeof(local));
  host_command(u, piconet, sizeof(piconet));
  controller_event(u, failed, sizeof(failed));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == 6 && !memcmp(ev, failed, 6));
  controller_event(u, zero, sizeof(zero)); /* answers the Which_Clock 1 command */
  CHECK(host_reads_event(u, ev, sizeof(ev)) == 14 && !memcmp(ev, zero, 14));
  host_command(u, local, sizeof(local));
  controller_event(u, same, sizeof(same));
  CHECK(host_reads_event(u, ev, sizeof(ev)) == 14 && !memcmp(ev, same, 14));
  controller_event(u, zero, sizeof(zero)); /* nothing outstanding */
  CHECK(host_reads_event(u, ev, sizeof(ev)) == 14 && !memcmp(ev, zero, 14));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* The link closes while packets are in flight, queued and half received. */
static void sco_link_closes(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 5);
  uint8_t a[27], b[27], c[99], payload[60] = {0};
  sco_packet(a, 0x00b, 24, 1);
  sco_packet(b, 0x00b, 24, 2);
  sco_packet(c, 0x00b, 96, 0);
  c[49] = 0xbc; c[50] = 0x0a; c[51] = 4; /* read as a header once the link is gone */
  controller_sco(u, 0x00b, payload, 60);
  IOUSBHostCIMessage m[4] = {iso(a, 27, F.now), iso(b, 27, F.now), iso(c, 49, F.now), {0}};
  ring(u, 3, m);
  CHECK(F.ep[3].completions == 3 && F.submits == 1 && submitted_sco(a, 27));
  sco_unlink(u, 0x00b);
  txdone(u);
  CHECK(F.submits == 1); /* b was purged */
  uint8_t in[17];
  IOUSBHostCIMessage rest[2] = {iso(c + 49, 49, F.now), {0}}, read[2] = {iso(in, 17, F.now), {0}};
  ring(u, 3, rest);
  CHECK(F.ep[3].completions == 4 && F.submits == 1);
  ring(u, 0x83, read);
  CHECK(F.ep[0x83].completions == 1 && F.ep[0x83].length == 0);
  sco_unlink(u, 0x00b); /* not tracked any more: no second line */
  F.now += BTUSB_STATS_MS;
  btusb_tick(u);
  CHECK(log_has("sco tx=1 rx=1 setup=0 accept=0 in-frames=0 underflow=0 in-dropped=0 out-dropped=0 bad-handle=0 alt=5 links=0"));
  CHECK(log_has("sco tx=1 rx=1 setup=0 accept=0 in-frames=1 underflow=0 in-dropped=0 out-dropped=0 bad-handle=1 alt=5 links=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
/* ACL keeps its bytes and order; a queued SCO packet goes ahead of queued ACL. */
static void sco_with_acl(void) {
  testLog = tmpfile(); CHECK(testLog);
  struct btusb *u = setup(0);
  enumerate(u);
  sco_link(u, 0x00b);
  sco_open(u, 5);
  uint8_t acl1[8] = {0x0c, 0x20, 4, 0, 1, 2, 3, 4}, acl2[8] = {0x0c, 0x20, 4, 0, 5, 6, 7, 8};
  uint8_t s[27];
  sco_packet(s, 0x00b, 24, 9);
  IOUSBHostCIMessage o1[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, acl1, 8), {0}};
  ring(u, 2, o1);
  F.ep[2].next = NULL;
  CHECK(F.submits == 1 && F.submitted[4] == BSBT_PACKET_ACL);
  IOUSBHostCIMessage o2[2] = {msg(IOUSBHostCIMessageTypeNormalTransfer, acl2, 8), {0}};
  ring(u, 2, o2);
  F.ep[2].next = NULL;
  IOUSBHostCIMessage so[2] = {iso(s, 27, F.now), {0}};
  ring(u, 3, so);
  txdone(u);
  CHECK(F.submits == 2 && submitted_sco(s, 27));
  txdone(u);
  CHECK(F.submits == 3 && F.submitted[4] == BSBT_PACKET_ACL &&
        !memcmp(F.submitted + BSBT_SUBMIT_HEADER_SIZE, acl2, 8));
  txdone(u);
  uint8_t r[8] = {0x0c, 0x20, 4, 0, 9, 9, 9, 9};
  CHECK(controller_acl(u, r, 8) == 8);
  uint8_t buffers[13] = {0x0e, 11, 1, 0x05, 0x10, 0, 0xfd, 0x03, 0x60, 0x04, 0, 0x06, 0};
  controller_event(u, buffers, sizeof(buffers));
  CHECK(log_has("HCI buffer size acl=1021:4 sco=96:6 (ACL OUT queue 16)"));
  sco_unlink(u, 0x00b);
  CHECK(log_has("traffic acl tx=2 rx=1 sco tx=1 rx=0"));
  finish(u);
  fclose(testLog); testLog = NULL;
}
int main(void) {
  host_setup_restarts_bluetoothd_once();
  le_event_mask_compat();
  le_features_compat();
  flex_core_transcript();
  passive_submit_boundary();
  flex_shutdown_disconnect_reset();
  flex_disconnect_deadline_order();
  flex_disconnect_early_and_reset();
  flex_disconnect_controller_responses();
  flex_disconnect_scope_and_races();
  runtime_flex_control();
  static_random_option();
  static_random_injection();
  static_random_host_wins();
  static_random_off();
  static_random_generation_change();
  static_random_timeout();
  scan_filter_option();
  control_parameter_logging();
  scan_enable_passthrough();
  version_roundtrip();
  event_boundaries();
  event_split_and_zlp();
  trace_headers_only();
  firmware_terminal_states();
  own_reset_command_credits();
  notification_driven_batches();
  descriptors();
  interface_commands();
  own_reset();
  repeated_reset_preserves_events();
  reset_failures();
  noresponse_wait();
  noresponse_error();
  large_in_buffers();
  pause_destroy();
  startup_failures();
  stale_packets();
  sco_hfp_lifecycle();
  sco_enhanced_command_lengths();
  sco_forced_final_stats();
  sco_out_frames();
  sco_retained_suspend();
  sco_parked_frames();
  sco_in_frames();
  sco_mic_reconnect(1, 9, 24);
  sco_mic_reconnect(2, 17, 48);
  sco_overflow();
  sco_malformed_input();
  sco_link_closes();
  link_readout();
  read_clock_handle();
  sco_with_acl();
  startup_power();
  resource_retry();
  acl_queues();
  signal_shutdown();
  command_overflow();
  oversized_acl();
  option_bounds();
  service_option();
  service_startup_retry();
  service_startup_bind_exclusive();
  service_waits_for_firmware_start();
  service_boot_event_never();
  service_boot_event_late();
  controller_creation_retry();
  service_failed_recovery();
  service_recovery_retained_binding();
  service_no_time_limit();
  service_sigterm_startup();
  service_sigterm_recovery();
  sco_alternates();
  exact_mps();
  enumeration_bytes();
  split_command();
  outbound();
  incoming();
  inbound_backpressure();
  retry_limit();
  generation_reset();
  cnvi_preempts_host_command();
  cnvi_refused_submit();
  top_host_setup();
  retained_suspend();
  retained_wake_demand();
  refused_deadline();
  retained_quiet_watch();
  cold_resume_after_refused_submit();
  halt_clear();
  printf("BTUSBTests: %u checks passed\n", checks);
  return 0;
}
