// SPDX-License-Identifier: GPL-2.0-or-later
/* The watchdog names the handler and kernel call the controller queue
 * is blocked in, once per stall, while another thread holds it blocked. */
#include "../BTUSBStall.h"
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #x); } } while (0)

static struct btusb_stall stall;
static dispatch_semaphore_t entered, release;
static _Atomic uint64_t clockMs;

/* The controller queue: a doorbell whose transfer completion blocks in the
 * kernel (double: waits on a semaphore) until the test releases it. */
static void *queue_thread(void *arg) {
    int markCall = arg != NULL;
    btusb_stall_enter_handler(&stall, "doorbell handler", atomic_load(&clockMs));
    if (markCall) {
        btusb_stall_enter_call(&stall, "transfer completion", atomic_load(&clockMs) + 5);
        btusb_stall_enter_call(&stall, "nested", atomic_load(&clockMs) + 6); /* ignored */
    }
    dispatch_semaphore_signal(entered);
    dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
    if (markCall)
        btusb_stall_leave_call(&stall);
    btusb_stall_leave_handler(&stall);
    dispatch_semaphore_signal(entered);
    return NULL;
}
static void stalled_call_named_once(int markCall) {
    memset(&stall, 0, sizeof(stall));
    atomic_store(&clockMs, 1000);
    entered = dispatch_semaphore_create(0);
    release = dispatch_semaphore_create(0);
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, queue_thread, markCall ? &stall : NULL));
    dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);
    char line[200];
    CHECK(!btusb_stall_check(&stall, 1999, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    CHECK(btusb_stall_check(&stall, 2000, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    CHECK(strstr(line, "1000 ms in doorbell handler") != NULL);
    if (markCall)
        CHECK(strstr(line, "transfer completion for 995 ms") != NULL && !strstr(line, "nested"));
    else
        CHECK(strstr(line, "no kernel call marked") != NULL);
    CHECK(!btusb_stall_check(&stall, 9000, BTUSB_STALL_REPORT_MS, line, sizeof(line))); /* once per stall */
    dispatch_semaphore_signal(release);
    dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);
    CHECK(btusb_stall_check(&stall, 11000, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    CHECK(strstr(line, "ended after about 10000 ms in doorbell handler") != NULL);
    CHECK(!btusb_stall_check(&stall, 12000, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    pthread_join(thread, NULL);
}
/* Short handlers are never reported, and the next long one is: each entry
 * is its own stall. */
static void short_handlers_quiet_next_stall_reported(void) {
    memset(&stall, 0, sizeof(stall));
    char line[200];
    for (uint64_t t = 0; t < 100000; t += 50) {
        btusb_stall_enter_handler(&stall, "tick", t);
        btusb_stall_enter_call(&stall, "BigSurfBluetooth call", t);
        CHECK(!btusb_stall_check(&stall, t + 40, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
        btusb_stall_leave_call(&stall);
        btusb_stall_leave_handler(&stall);
    }
    btusb_stall_enter_handler(&stall, "tick", 200000);
    CHECK(btusb_stall_check(&stall, 201500, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    /* A call left before this entry began is not this stall's call. */
    CHECK(strstr(line, "1500 ms in tick: no kernel call marked") != NULL);
    btusb_stall_leave_handler(&stall);
    CHECK(btusb_stall_check(&stall, 201600, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    btusb_stall_enter_handler(&stall, "command handler", 300000);
    CHECK(btusb_stall_check(&stall, 302000, BTUSB_STALL_REPORT_MS, line, sizeof(line)));
    CHECK(strstr(line, "in command handler") != NULL);
}
int main(void) {
    stalled_call_named_once(1);
    stalled_call_named_once(0);
    short_handlers_quiet_next_stall_reported();
    printf("BTUSBStallTests: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
