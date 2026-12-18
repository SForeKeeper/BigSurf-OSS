/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Real Mach wakeups and production drain, with no IOKit service or USB host. */
#include "BTIOKit.h"
#include <IOKit/IODataQueueClient.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
static void wake(mach_port_t port) {
    mach_msg_header_t message;
    memset(&message, 0, sizeof(message));
    message.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    message.msgh_remote_port = port;
    message.msgh_size = sizeof(message);
    CHECK(mach_msg(&message, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message), 0,
                   MACH_PORT_NULL, 100, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
}
int main(void) {
    CHECK(bsbt_iokit_notification_port(NULL) == MACH_PORT_NULL);
    CHECK(bsbt_iokit_drain_notifications(MACH_PORT_NULL) == -1);
    mach_port_t port = IODataQueueAllocateNotificationPort();
    CHECK(port != MACH_PORT_NULL);
    CHECK(mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(bsbt_iokit_drain_notifications(port) == 0);
    mach_port_limits_t limits = { .mpl_qlimit = 8 };
    CHECK(mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO,
                                   (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT) == KERN_SUCCESS);
    /* A preexisting wakeup must still trigger after source registration. */
    wake(port); wake(port);
    dispatch_queue_t queue = dispatch_queue_create("org.bigsurf.btusb.notification-test", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    dispatch_semaphore_t cancelled = dispatch_semaphore_create(0);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, queue);
    __block int received = 0;
    dispatch_source_set_event_handler(source, ^{
        int count = bsbt_iokit_drain_notifications(port);
        if (count < 0) abort();
        received += count;
        dispatch_semaphore_signal(ready);
    });
    dispatch_source_set_cancel_handler(source, ^{ dispatch_semaphore_signal(cancelled); });
    dispatch_resume(source);
    CHECK(dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0);
    dispatch_sync(queue, ^{ CHECK(received == 2); });
    wake(port);
    CHECK(dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0);
    dispatch_sync(queue, ^{ CHECK(received == 3); dispatch_source_cancel(source); });
    CHECK(dispatch_semaphore_wait(cancelled, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)) == 0);
    /* Cancellation finishes before the borrowed receive right is released. */
    CHECK(bsbt_iokit_drain_notifications(port) == 0);
    CHECK(mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS);
    CHECK(mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
    printf("BTUSBNotificationTests: %u checks passed\n", checks);
    return 0;
}
