/* SPDX-License-Identifier: MIT */
#include "bva_capture_transport.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <poll.h>
#include <stddef.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
_Static_assert(sizeof(bva_capture_record) == 32, "v1 record layout");
_Static_assert(offsetof(bva_capture_record, pts_value) == 16, "v1 PTS offset");
static int header(bva_capture_record r, unsigned kind)
{
    return r.magic == BVA_CAPTURE_MAGIC && r.version == BVA_CAPTURE_VERSION &&
           r.kind == kind && !r.reserved;
}
static int frame(bva_capture_record r, uint32_t sequence, bva_capture_record previous)
{
    return header(r, BVA_CAPTURE_FRAME) && r.sequence == sequence &&
           sequence <= BVA_CAPTURE_FRAMES && r.surface_id && r.pts_scale > 0 &&
           (sequence == 1 || (__int128)r.pts_value * previous.pts_scale >
                             (__int128)previous.pts_value * r.pts_scale);
}
bva_capture_record bva_capture_make(uint16_t kind, uint32_t sequence, uint32_t id,
                                    int64_t value, int32_t scale)
{
    return (bva_capture_record){BVA_CAPTURE_MAGIC, BVA_CAPTURE_VERSION, kind,
                               sequence, id, value, scale, 0};
}
int bva_capture_is_ready(bva_capture_record r)
{
    return header(r, BVA_CAPTURE_READY) && !r.sequence && !r.surface_id &&
           !r.pts_value && !r.pts_scale;
}
void bva_capture_init(bva_capture_state *s) { memset(s, 0, sizeof(*s)); }
static void drop(bva_capture_state *s)
{
    if (s->owner) { s->release(s->owner); s->owner = NULL; }
}
int bva_capture_offer(bva_capture_state *s, bva_capture_record r, void *owner,
                      bva_capture_release release)
{
    if (s->pending || s->cancelled || s->exited || !owner || !release ||
        !frame(r, s->acknowledged + 1, s->previous)) return -1;
    s->frame = r; s->owner = owner; s->release = release; s->pending = 1;
    return 0;
}
int bva_capture_acknowledge(bva_capture_state *s, bva_capture_record r)
{
    bva_capture_record expected = s->frame;
    expected.kind = BVA_CAPTURE_ACK;
    if (!s->pending || memcmp(&expected, &r, sizeof(r))) {
        s->cancelled = 1; return -1;
    }
    s->previous = s->frame; ++s->acknowledged; s->pending = 0; drop(s);
    return 0;
}
void bva_capture_cancel(bva_capture_state *s) { s->cancelled = 1; }
void bva_capture_consumer_exit(bva_capture_state *s) { s->exited = 1; drop(s); }
double bva_capture_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}
int bva_capture_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}
static int transfer(int fd, void *buffer, int writing, double deadline)
{
    size_t offset = 0;
    while (offset < sizeof(bva_capture_record)) {
        double left = deadline - bva_capture_now();
        if (left <= 0) { errno = ETIMEDOUT; return -1; }
        int ms = left >= INT_MAX / 1000.0 ? INT_MAX : (int)(left * 1000) + 1;
        struct pollfd p = {fd, writing ? POLLOUT : POLLIN, 0};
        int n = poll(&p, 1, ms);
        if (n < 0 && errno == EINTR) continue;
        if (!n) { errno = ETIMEDOUT; return -1; }
        if (n < 0) return -1;
        if (p.revents & POLLNVAL) { errno = EBADF; return -1; }
        ssize_t bytes = writing ? write(fd, (char *)buffer + offset, sizeof(bva_capture_record) - offset) :
                                  read(fd, (char *)buffer + offset, sizeof(bva_capture_record) - offset);
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (bytes <= 0) { if (!bytes) errno = offset ? EPROTO : EPIPE; return -1; }
        offset += (size_t)bytes;
    }
    return 0;
}
int bva_capture_read(int fd, bva_capture_record *r, double deadline) { return transfer(fd, r, 0, deadline); }
int bva_capture_write(int fd, const bva_capture_record *r, double deadline)
{ return transfer(fd, (void *)r, 1, deadline); }
int bva_capture_receive(int input, int acknowledgments, bva_capture_channel *channel, double deadline,
                        bva_capture_consume consume, void *context)
{
    if (bva_capture_nonblocking(input) || bva_capture_nonblocking(acknowledgments)) return -1;
    bva_capture_record previous = {0}, ready = bva_capture_make(BVA_CAPTURE_READY, 0, 0, 0, 0);
    if (bva_capture_write(acknowledgments, &ready, deadline)) return -1;
    for (unsigned sequence = 1; sequence <= BVA_CAPTURE_FRAMES; ++sequence) {
        bva_capture_record r;
        if (bva_capture_read(input, &r, deadline)) return -1;
        if (!frame(r, sequence, previous)) { errno = EPROTO; return -1; }
        mach_port_t right;
        IOSurfaceRef surface = bva_capture_receive_surface(channel, sequence, deadline, &right);
        if (!surface) return -1;
        size_t pitch = IOSurfaceGetBytesPerRow(surface);
        int valid = IOSurfaceGetID(surface) == r.surface_id && IOSurfaceGetPixelFormat(surface) == 0x42475241 &&
                    IOSurfaceGetWidth(surface) == 1920 && IOSurfaceGetHeight(surface) == 1080 &&
                    pitch >= 1920 * 4 && IOSurfaceGetAllocSize(surface) / pitch >= 1080;
        int result = valid ? consume(surface, r.pts_value, r.pts_scale, context) : -1;
        CFRelease(surface);
        mach_port_deallocate(mach_task_self(), right);
        if (result) { errno = EIO; return -1; }
        previous = r; r.kind = BVA_CAPTURE_ACK;
        if (bva_capture_write(acknowledgments, &r, deadline)) return -1;
    }
    return 0;
}
