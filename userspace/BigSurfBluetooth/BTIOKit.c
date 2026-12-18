/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Production IOKit boundary for bigsurf-btctl. Not linked into host tests. */
#include "BTIOKit.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IODataQueueClient.h>
#include <IOKit/IODataQueueShared.h>
#include <mach/mach.h>
#include <signal.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <errno.h>
#include <stdio.h>

struct iokit_ctx {
    io_connect_t connection;
    mach_vm_address_t address;
    mach_vm_size_t size;
    mach_port_t port;
    volatile sig_atomic_t *stop;
};
static struct iokit_ctx context;

static unsigned io_euid(void *ctx) { (void)ctx; return (unsigned)geteuid(); }

/* Exactly one matching service, so status/open cannot pick a stale instance. */
static io_service_t single_service(void) {
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(BSBT_SERVICE_CLASS), &iterator) != KERN_SUCCESS)
        return IO_OBJECT_NULL;
    io_service_t found = IO_OBJECT_NULL, next;
    unsigned count = 0;
    while ((next = IOIteratorNext(iterator))) {
        if (!count) found = next;
        else IOObjectRelease(next);
        ++count;
    }
    IOObjectRelease(iterator);
    if (count != 1 && found) { IOObjectRelease(found); found = IO_OBJECT_NULL; }
    return found;
}

static bsbt_ioreturn io_open(void *ctx, uint32_t type) {
    struct iokit_ctx *c = ctx;
    if (c->connection) return kIOReturnStillOpen;
    io_service_t service = single_service();
    if (!service) return kIOReturnNotFound;
    const kern_return_t r = IOServiceOpen(service, mach_task_self(), type, &c->connection);
    IOObjectRelease(service);
    if (r != KERN_SUCCESS) c->connection = IO_OBJECT_NULL;
    return r;
}

static void io_close(void *ctx) {
    struct iokit_ctx *c = ctx;
    if (c->address && c->connection)
        IOConnectUnmapMemory64(c->connection, BSBT_MEMORY_QUEUE, mach_task_self(), c->address);
    c->address = 0;
    c->size = 0;
    if (c->connection) IOServiceClose(c->connection);
    c->connection = IO_OBJECT_NULL;
    if (c->port != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), c->port);                       /* send right */
        mach_port_mod_refs(mach_task_self(), c->port, MACH_PORT_RIGHT_RECEIVE, -1); /* receive right */
        c->port = MACH_PORT_NULL;
    }
}

static bsbt_ioreturn io_call(void *ctx, uint32_t selector, const void *input, size_t inputSize, void *output,
                             size_t *outputSize) {
    struct iokit_ctx *c = ctx;
    if (!c->connection) return kIOReturnNotOpen;
    return IOConnectCallStructMethod(c->connection, selector, input, inputSize, output, outputSize);
}

static bsbt_ioreturn io_map_queue(void *ctx) {
    struct iokit_ctx *c = ctx;
    if (!c->connection || c->address) return kIOReturnBadArgument;
    kern_return_t r = IOConnectMapMemory64(c->connection, BSBT_MEMORY_QUEUE, mach_task_self(), &c->address, &c->size,
                                           kIOMapAnywhere);
    if (r != KERN_SUCCESS) { c->address = 0; return r; }
    const IODataQueueMemory *queue = (const IODataQueueMemory *)(uintptr_t)c->address;
    const uint64_t queueSize = c->size >= DATA_QUEUE_MEMORY_HEADER_SIZE ? queue->queueSize : 0;
    /* The mapping must hold header + queue + appendix, and fit one maximal record. */
    if (queueSize < BSBT_MAX_RECORD + DATA_QUEUE_ENTRY_HEADER_SIZE ||
        queueSize + DATA_QUEUE_MEMORY_HEADER_SIZE + DATA_QUEUE_MEMORY_APPENDIX_SIZE > c->size)
        return kIOReturnBadMessageID;
    c->port = IODataQueueAllocateNotificationPort();
    if (c->port == MACH_PORT_NULL) return kIOReturnNoResources;
    return IOConnectSetNotificationPort(c->connection, BSBT_NOTIFY_QUEUE, c->port, 0);
}

static int io_dequeue(void *ctx, uint8_t *buffer, uint32_t *size) {
    struct iokit_ctx *c = ctx;
    if (!c->address) return -1;
    IODataQueueMemory *queue = (IODataQueueMemory *)(uintptr_t)c->address;
    if (!IODataQueueDataAvailable(queue)) return 0;
    const IOReturn r = IODataQueueDequeue(queue, buffer, size);
    if (r == kIOReturnSuccess) return 1;
    if (r == kIOReturnUnderrun) return 0;
    return -1; /* includes kIOReturnNoSpace: entry larger than the ABI maximum */
}

static void io_wait(void *ctx, unsigned ms) {
    struct iokit_ctx *c = ctx;
    if (c->port == MACH_PORT_NULL) {
        struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
        nanosleep(&t, NULL);
        return;
    }
    struct {
        mach_msg_header_t header;
        mach_msg_trailer_t trailer;
        uint8_t slack[64];
    } message;
    memset(&message, 0, sizeof(message));
    /* The queue notification is only a wakeup; its content is never trusted. */
    mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), c->port, ms, MACH_PORT_NULL);
}

static uint64_t io_now_ms(void *ctx) {
    (void)ctx;
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000u;
}

static int io_interrupted(void *ctx) {
    struct iokit_ctx *c = ctx;
    return c->stop && *c->stop;
}

static void copy_property(const void *key, const void *value, void *arg) {
    struct { struct bsbt_prop *props; size_t capacity, count; } *list = arg;
    if (list->count >= list->capacity || CFGetTypeID(key) != CFStringGetTypeID()) return;
    struct bsbt_prop *p = &list->props[list->count];
    memset(p, 0, sizeof(*p));
    if (!CFStringGetCString(key, p->name, sizeof(p->name), kCFStringEncodingUTF8)) return;
    const CFTypeID type = CFGetTypeID(value);
    if (type == CFBooleanGetTypeID()) {
        p->kind = BSBT_PROP_BOOL;
        p->number = CFBooleanGetValue(value) ? 1 : 0;
    } else if (type == CFNumberGetTypeID()) {
        int64_t number = 0;
        p->kind = CFNumberGetValue(value, kCFNumberSInt64Type, &number) ? BSBT_PROP_NUMBER : BSBT_PROP_OTHER;
        p->number = (uint64_t)number;
    } else if (type == CFStringGetTypeID()) {
        p->kind = CFStringGetCString(value, p->string, sizeof(p->string), kCFStringEncodingUTF8) ? BSBT_PROP_STRING : BSBT_PROP_OTHER;
    } else if (type == CFDataGetTypeID()) {
        const CFIndex length = CFDataGetLength(value);
        p->kind = BSBT_PROP_DATA;
        p->dataLength = (size_t)length;
        CFDataGetBytes(value, CFRangeMake(0, length < BSBT_PROP_DATA_MAX ? length : BSBT_PROP_DATA_MAX), p->data);
    } else {
        p->kind = BSBT_PROP_OTHER;
    }
    ++list->count;
}

static int io_read_properties(void *ctx, const char *const *keys, size_t keyCount, struct bsbt_prop *props,
                              size_t capacity, size_t *count) {
    (void)ctx;
    *count = 0;
    io_service_t service = single_service();
    if (!service) return -1;
    struct { struct bsbt_prop *props; size_t capacity, count; } list = {props, capacity, 0};
    if (keys) {
        for (size_t i = 0; i < keyCount; ++i) {
            CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, keys[i], kCFStringEncodingUTF8);
            if (!key) continue;
            CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
            if (value) { copy_property(key, value, &list); CFRelease(value); }
            CFRelease(key);
        }
    } else {
        CFMutableDictionaryRef dictionary = NULL;
        const kern_return_t r = IORegistryEntryCreateCFProperties(service, &dictionary, kCFAllocatorDefault, 0);
        if (r != KERN_SUCCESS || !dictionary) { IOObjectRelease(service); return -1; }
        CFDictionaryApplyFunction(dictionary, copy_property, &list);
        CFRelease(dictionary);
    }
    IOObjectRelease(service);
    *count = list.count;
    return 0;
}

static int io_class_present(void *ctx, const char *name) {
    (void)ctx;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
    if (!service) return 0;
    IOObjectRelease(service);
    return 1;
}

static int io_flex_control(void *ctx, unsigned operation, unsigned value, char *reply, size_t capacity) {
    (void)ctx;
    int fd = -1, result = BSBT_EXIT_TRANSPORT;
    const char *failure = "Flex daemon control unavailable; no policy changed";
    struct stat st;
    if (lstat(BSBT_FLEX_SOCKET, &st) || !S_ISSOCK(st.st_mode) || st.st_uid || (st.st_mode & 0777) != 0600) goto done;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) goto done;
    struct timeval timeout = {.tv_sec = 7};
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strlcpy(address.sun_path, BSBT_FLEX_SOCKET, sizeof(address.sun_path));
    if (connect(fd, (struct sockaddr *)&address, sizeof(address))) goto done;
    uid_t uid; gid_t gid;
    if (getpeereid(fd, &uid, &gid) || uid) goto done;
    uint8_t request[8] = {'F', 'L', 'X', 1, (uint8_t)operation, (uint8_t)value, 0, 0};
    if (send(fd, request, sizeof(request), 0) != sizeof(request)) goto done;
    failure = "Flex control reply lost/timed out; selection/update outcome unknown; inspect daemon log";
    shutdown(fd, SHUT_WR);
    uint8_t response[BSBT_FLEX_CONTROL_REPLY + 1];
    size_t used = 0;
    while (used < sizeof(response)) {
        ssize_t n = recv(fd, response + used, sizeof(response) - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) goto done;
        used += (size_t)n;
    }
    if (response[0] > BSBT_EXIT_HCI || response[sizeof(response) - 1]) goto done;
    result = response[0];
    snprintf(reply, capacity, "%s", (char *)response + 1);
    failure = NULL;
 done:
    if (fd >= 0) close(fd);
    if (failure) snprintf(reply, capacity, "%s", failure);
    return result;
}

struct bsbt_io bsbt_iokit_boundary(volatile sig_atomic_t *stop) {
    memset(&context, 0, sizeof(context));
    context.stop = stop;
    struct bsbt_io io = {&context, io_euid, io_open, io_close, io_call, io_map_queue, io_dequeue,
                         io_wait, io_now_ms, io_interrupted, io_read_properties, io_class_present, io_flex_control};
    return io;
}

/* The executable may watch the same wakeup port used by bounded CLI waits.
 * The receive right remains owned by io_close, never by the dispatch source. */
mach_port_t bsbt_iokit_notification_port(const struct bsbt_io *io) {
    return io && io->ctx == &context ? context.port : MACH_PORT_NULL;
}

int bsbt_iokit_drain_notifications(mach_port_t port) {
    if (port == MACH_PORT_NULL) return -1;
    unsigned received = 0;
    for (; received < 64; ++received) {
        struct {
            mach_msg_header_t header;
            mach_msg_trailer_t trailer;
            uint8_t slack[64];
        } message;
        memset(&message, 0, sizeof(message));
        mach_msg_return_t r = mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                      0, sizeof(message), port, 0, MACH_PORT_NULL);
        if (r == MACH_RCV_TIMED_OUT) return (int)received;
        /* Without MACH_RCV_LARGE an oversized message is discarded. It is still
         * just a wakeup; do not let its contents prevent draining the queue. */
        if (r != MACH_MSG_SUCCESS && r != MACH_RCV_TOO_LARGE) return -1;
        if (r == MACH_MSG_SUCCESS) mach_msg_destroy(&message.header);
    }
    return (int)received;
}
