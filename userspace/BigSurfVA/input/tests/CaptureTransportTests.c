/* SPDX-License-Identifier: MIT
 * Production receiver/ownership exercised with synthetic IOSurfaces, never GPU
 * or ScreenCaptureKit. Child modes run this executable through posix_spawn.
 */
#include "bva_capture_transport.h"
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <pthread.h>
#include <mach/mach_param.h>
extern char **environ;
static const char *executable;
static unsigned releases;
static void drop_ports(mach_port_array_t, unsigned);
static void release_surface(void *surface) { ++releases; CFRelease(surface); }
static int synthetic_consume(IOSurfaceRef surface, int64_t value, int32_t scale, void *context)
{
    unsigned *count = context;
    assert(IOSurfaceGetWidth(surface) == 1920 && IOSurfaceGetHeight(surface) == 1080);
    assert(value == *count && scale == 60);
    assert(!IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL));
    const unsigned char *pixels = IOSurfaceGetBaseAddress(surface);
    assert(pixels[0] == 0x5a && pixels[IOSurfaceGetBytesPerRow(surface) * 1079 + 7679] == 0x5a);
    assert(!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL));
    ++*count;
    return 0;
}
static int child(const char *mode)
{
    signal(SIGPIPE, SIG_IGN);
    mach_port_t old_bootstrap = bootstrap_port, restored;
    mach_port_array_t before = NULL; mach_msg_type_number_t before_count = 0;
    unsigned injected_slot = 0;
    if (!strcmp(mode, "--overlap")) {
        const char *mask_text = getenv("BIGSURF_TEST_REGISTERED_MASK");
        const char *slot_text = getenv("BIGSURF_CAPTURE_PORT_SLOT");
        assert(mask_text && slot_text);
        unsigned mask = (unsigned)strtoul(mask_text, NULL, 10);
        injected_slot = (unsigned)strtoul(slot_text, NULL, 10);
        assert(injected_slot < TASK_PORT_REGISTER_MAX && !(mask & (1u << injected_slot)));
        assert(!mach_ports_lookup(mach_task_self(), &before, &before_count));
        unsigned actual = 0;
        for (unsigned i = 0; i < before_count; ++i) if (before[i]) actual |= 1u << i;
        assert(actual == (mask | (1u << injected_slot))); // EXACTLY one new capture right.
    }
    bva_capture_channel channel;
    assert(!bva_capture_child_connect(&channel, bva_capture_now() + 2));
    if (before) {
        mach_port_array_t after; mach_msg_type_number_t after_count;
        assert(!mach_ports_lookup(mach_task_self(), &after, &after_count) && after_count == before_count);
        for (unsigned i = 0; i < after_count; ++i)
            assert(after[i] == (i == injected_slot ? MACH_PORT_NULL : before[i]));
        drop_ports(after, after_count); drop_ports(before, before_count);
    }
    assert(bootstrap_port == old_bootstrap);
    assert(!task_get_bootstrap_port(mach_task_self(), &restored) && restored == bootstrap_port);
    mach_port_deallocate(mach_task_self(), restored);
    if (!strcmp(mode, "--receive")) {
        unsigned count = 0;
        int result = bva_capture_receive(0, 1, &channel, bva_capture_now() + 5, synthetic_consume, &count);
        if (result) fprintf(stderr, "synthetic consumer: %s consumed=%u\n", strerror(errno), count);
        return result ? 1 : 0;
    }
    bva_capture_record r = bva_capture_make(BVA_CAPTURE_READY, 0, 0, 0, 0);
    assert(!bva_capture_write(1, &r, bva_capture_now() + 2));
    if (!strcmp(mode, "--early") || !strcmp(mode, "--overlap")) return 9;
    assert(!bva_capture_read(0, &r, bva_capture_now() + 2));
    if (!strcmp(mode, "--stall")) { for (;;) pause(); }
    r.kind = BVA_CAPTURE_ACK;
    if (!strcmp(mode, "--id-probe")) {
        IOSurfaceRef by_id = IOSurfaceLookup(r.surface_id);
        r.pts_scale = by_id ? 1 : 0;
        if (by_id) CFRelease(by_id);
    }
    if (!strcmp(mode, "--badack")) ++r.sequence;
    if (!strcmp(mode, "--truncatedack")) assert(write(1, &r, 16) == 16);
    else assert(!bva_capture_write(1, &r, bva_capture_now() + 2));
    return 0;
}
typedef struct { pid_t pid; int input, acknowledgments; bva_capture_channel channel; } consumer;
static consumer start(const char *mode)
{
    int a[2], b[2]; assert(!pipe(a) && !pipe(b));
    char *args[] = {(char *)executable, (char *)mode, NULL};
    consumer c;
    assert(!bva_capture_parent_channel(&c.channel));
    c.pid = bva_capture_spawn(&c.channel, executable, args, environ, a[0], b[1], 2);
    assert(c.pid > 0);
    close(a[0]); close(b[1]); c.input = a[1]; c.acknowledgments = b[0];
    int connected = bva_capture_parent_connect(&c.channel, bva_capture_now() + 2);
    if (connected) perror("parent private check-in");
    assert(!connected);
    assert(!bva_capture_nonblocking(c.input) && !bva_capture_nonblocking(c.acknowledgments));
    bva_capture_record ready;
    assert(!bva_capture_read(c.acknowledgments, &ready, bva_capture_now() + 2));
    assert(bva_capture_is_ready(ready));
    return c;
}
static int finish(consumer c)
{
    close(c.input); close(c.acknowledgments);
    int status; assert(waitpid(c.pid, &status, 0) == c.pid);
    bva_capture_channel_close(&c.channel);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
static IOSurfaceRef surface(void)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CFStringRef keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfaceBytesPerRow, kIOSurfacePixelFormat};
    int values[] = {1920, 1080, 4, 7680, 0x42475241};
    for (unsigned i = 0; i < 5; ++i) {
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &values[i]);
        CFDictionarySetValue(d, keys[i], n); CFRelease(n);
    }
    IOSurfaceRef s = IOSurfaceCreate(d); CFRelease(d); assert(s);
    assert(!IOSurfaceLock(s, 0, NULL));
    memset(IOSurfaceGetBaseAddress(s), 0x5a, IOSurfaceGetBytesPerRow(s) * 1080);
    assert(!IOSurfaceUnlock(s, 0, NULL));
    return s;
}
static bva_capture_record offer(bva_capture_state *state, IOSurfaceRef s)
{
    bva_capture_record r = bva_capture_make(BVA_CAPTURE_FRAME, state->acknowledged + 1,
        IOSurfaceGetID(s), state->acknowledged, 60);
    CFRetain(s);
    assert(!bva_capture_offer(state, r, (void *)s, release_surface));
    return r;
}
static void live_synthetic(void)
{
    consumer c = start("--receive"); IOSurfaceRef s = surface();
    bva_capture_state state; bva_capture_init(&state); releases = 0;
    for (unsigned i = 0; i < 300; ++i) {
        bva_capture_record r = offer(&state, s), ack;
        assert(releases == i && state.pending);
        assert(bva_capture_offer(&state, r, (void *)s, release_surface)); /* bounded to one */
        assert(!bva_capture_send_surface(&c.channel, s, r.sequence, bva_capture_now() + 2));
        assert(!bva_capture_write(c.input, &r, bva_capture_now() + 2));
        assert(releases == i); /* sending an ID never releases sample ownership */
        assert(!bva_capture_read(c.acknowledgments, &ack, bva_capture_now() + 2));
        assert(!bva_capture_acknowledge(&state, ack));
        assert(releases == i + 1 && !state.pending && IOSurfaceGetUseCount(s) == 0);
    }
    assert(finish(c) == 0 && state.acknowledged == 300);
    bva_capture_consumer_exit(&state); assert(releases == 300); CFRelease(s);
}
static void failed_consumer(const char *mode)
{
    consumer c = start(mode); IOSurfaceRef s = surface();
    bva_capture_state state; bva_capture_init(&state); releases = 0;
    bva_capture_record r = offer(&state, s), ack;
    int sent = bva_capture_write(c.input, &r, bva_capture_now() + 1);
    int read = sent ? -1 : bva_capture_read(c.acknowledgments, &ack, bva_capture_now() + 0.1);
    if (!strcmp(mode, "--stall")) { assert(read && errno == ETIMEDOUT); kill(c.pid, SIGKILL); }
    else if (!strcmp(mode, "--badack")) { assert(!read && bva_capture_acknowledge(&state, ack)); }
    else assert(read);
    bva_capture_cancel(&state); assert(!releases && state.owner);
    int status = finish(c);
    if (!strcmp(mode, "--early")) assert(status == 9);
    else if (!strcmp(mode, "--stall")) assert(status == 128 + SIGKILL);
    else assert(status == 0);
    assert(!releases); bva_capture_consumer_exit(&state); assert(releases == 1);
    bva_capture_consumer_exit(&state); assert(releases == 1); CFRelease(s);
}
static void rejected_record(int fault)
{
    consumer c = start("--receive"); IOSurfaceRef s = surface();
    bva_capture_record r = bva_capture_make(BVA_CAPTURE_FRAME, 1, IOSurfaceGetID(s), 0, 60), ack;
    if (fault == 0) r.surface_id = UINT32_MAX;
    if (fault == 1) r.pts_scale = 0;
    if (fault == 2) r.sequence = 2;
    if (fault == 3) r.version = 2;
    assert(!bva_capture_send_surface(&c.channel, s, 1, bva_capture_now() + 1));
    if (fault == 4) { assert(write(c.input, &r, 16) == 16); close(c.input); c.input = -1; }
    else assert(!bva_capture_write(c.input, &r, bva_capture_now() + 1));
    assert(bva_capture_read(c.acknowledgments, &ack, bva_capture_now() + 2));
    assert(finish(c) == 1); CFRelease(s);
}
static void ordering_and_exit_race(void)
{
    IOSurfaceRef s = surface(); bva_capture_state state; bva_capture_init(&state); releases = 0;
    bva_capture_record r = offer(&state, s); r.kind = BVA_CAPTURE_ACK;
    /* Actual consumer exit may race buffered final ACK delivery. */
    bva_capture_consumer_exit(&state); assert(releases == 1);
    assert(!bva_capture_acknowledge(&state, r) && state.acknowledged == 1 && releases == 1);
    assert(bva_capture_acknowledge(&state, r) && releases == 1); /* duplicate ACK */
    bva_capture_init(&state); releases = 0;
    r = offer(&state, s); r.kind = BVA_CAPTURE_ACK; assert(!bva_capture_acknowledge(&state, r));
    r = bva_capture_make(BVA_CAPTURE_FRAME, 2, IOSurfaceGetID(s), 0, 120); /* same PTS */
    assert(bva_capture_offer(&state, r, (void *)s, release_surface));
    r.pts_value = -1; assert(bva_capture_offer(&state, r, (void *)s, release_surface));
    r.pts_value = 1; assert(!bva_capture_offer(&state, r, (void *)CFRetain(s), release_surface));
    r.kind = BVA_CAPTURE_ACK; ++r.surface_id;
    assert(bva_capture_acknowledge(&state, r) && releases == 1 && state.owner);
    bva_capture_consumer_exit(&state); assert(releases == 2); CFRelease(s);
}
static void broken_writer(void)
{
    int fds[2]; assert(!pipe(fds)); close(fds[0]);
    IOSurfaceRef s = surface(); bva_capture_state state; bva_capture_init(&state); releases = 0;
    bva_capture_record r = offer(&state, s);
    assert(bva_capture_write(fds[1], &r, bva_capture_now() + 0.1));
    bva_capture_cancel(&state); assert(!releases);
    bva_capture_consumer_exit(&state); assert(releases == 1); close(fds[1]); CFRelease(s);
}
static void id_only_observation(void)
{
    consumer c = start("--id-probe"); IOSurfaceRef s = surface();
    bva_capture_record r = bva_capture_make(BVA_CAPTURE_FRAME, 1, IOSurfaceGetID(s), 0, 60), ack;
    // Deliberately transfer NO surface right in this negative observation.
    assert(!bva_capture_write(c.input, &r, bva_capture_now() + 1));
    assert(!bva_capture_read(c.acknowledgments, &ack, bva_capture_now() + 1));
    printf("ID-only default non-global IOSurface cross-process lookup: %s (not a transport fallback)\n",
           ack.pts_scale ? "available on this OS" : "unavailable");
    assert(finish(c) == 0); CFRelease(s);
}
static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_condition = PTHREAD_COND_INITIALIZER;
static int arrived, go;
static void *overlapping_spawn(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&gate_lock); ++arrived; pthread_cond_broadcast(&gate_condition);
    while (!go) pthread_cond_wait(&gate_condition, &gate_lock);
    pthread_mutex_unlock(&gate_lock);
    consumer c = start("--overlap");
    assert(finish(c) == 9); /* Exact inherited pattern and own authenticated peer. */
    return NULL;
}
static void drop_ports(mach_port_array_t p, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) if (MACH_PORT_VALID(p[i])) mach_port_deallocate(mach_task_self(), p[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)p, count * sizeof(*p));
}
static void overlapping_and_failed_spawn_restore_registration(void)
{
    mach_port_array_t original; mach_msg_type_number_t count;
    assert(!mach_ports_lookup(mach_task_self(), &original, &count));
    mach_port_t expected[TASK_PORT_REGISTER_MAX] = {0};
    assert(count <= TASK_PORT_REGISTER_MAX);
    for (unsigned i = 0; i < count; ++i) expected[i] = original[i];
    unsigned slot = 0; while (slot < TASK_PORT_REGISTER_MAX && expected[slot]) ++slot;
    assert(slot < TASK_PORT_REGISTER_MAX);
    mach_port_t sentinel;
    assert(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &sentinel));
    assert(!mach_port_insert_right(mach_task_self(), sentinel, sentinel, MACH_MSG_TYPE_MAKE_SEND));
    expected[slot] = sentinel;
    assert(!mach_ports_register(mach_task_self(), expected, TASK_PORT_REGISTER_MAX));
    unsigned expected_mask = 0;
    for (unsigned i = 0; i < TASK_PORT_REGISTER_MAX; ++i) if (expected[i]) expected_mask |= 1u << i;
    char mask_text[32]; snprintf(mask_text, sizeof(mask_text), "%u", expected_mask);
    const char *old_mask = getenv("BIGSURF_TEST_REGISTERED_MASK");
    char *saved_mask = old_mask ? strdup(old_mask) : NULL;
    assert(!setenv("BIGSURF_TEST_REGISTERED_MASK", mask_text, 1));
    pthread_t threads[2];
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_create(&threads[i], NULL, overlapping_spawn, NULL));
    pthread_mutex_lock(&gate_lock);
    while (arrived != 2) pthread_cond_wait(&gate_condition, &gate_lock);
    go = 1; pthread_cond_broadcast(&gate_condition); pthread_mutex_unlock(&gate_lock);
    for (unsigned i = 0; i < 2; ++i) assert(!pthread_join(threads[i], NULL));
    if (saved_mask) { assert(!setenv("BIGSURF_TEST_REGISTERED_MASK", saved_mask, 1)); free(saved_mask); }
    else assert(!unsetenv("BIGSURF_TEST_REGISTERED_MASK"));
    bva_capture_channel channel; assert(!bva_capture_parent_channel(&channel));
    char *args[] = {"/does-not-exist-bigsurf-capture", NULL};
    assert(bva_capture_spawn(&channel, args[0], args, environ, 0, 1, 2) < 0 && errno == ENOENT);
    bva_capture_channel_close(&channel);
    mach_port_array_t after; mach_msg_type_number_t after_count;
    assert(!mach_ports_lookup(mach_task_self(), &after, &after_count));
    assert(after_count == TASK_PORT_REGISTER_MAX);
    for (unsigned i = 0; i < after_count; ++i) assert(after[i] == expected[i]);
    assert(!mach_ports_register(mach_task_self(), original, count));
    drop_ports(after, after_count); drop_ports(original, count);
    mach_port_deallocate(mach_task_self(), sentinel);
    mach_port_mod_refs(mach_task_self(), sentinel, MACH_PORT_RIGHT_RECEIVE, -1);
    puts("Overlapping private spawns and failed spawn preserve parent registration");
}
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2) return child(argv[1]);
    executable = argv[0];
    live_synthetic(); id_only_observation(); overlapping_and_failed_spawn_restore_registration();
    failed_consumer("--early"); failed_consumer("--stall");
    failed_consumer("--badack"); failed_consumer("--truncatedack");
    for (int fault = 0; fault < 5; ++fault) rejected_record(fault);
    ordering_and_exit_race(); broken_writer();
    puts("CaptureTransportTests: production receiver and ownership passed");
    return 0;
}
