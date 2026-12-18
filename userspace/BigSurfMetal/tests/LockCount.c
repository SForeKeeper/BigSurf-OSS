// Host tests only (EncodeCostTests locks): an inserted library that follows one Objective-C monitor, the plugin's
// command-buffer class lock, through an interpose of objc_sync_enter and objc_sync_exit (dyld honours __interpose
// only in inserted images). It counts the entries one thread makes, and the DRM_IOCTL_XE_EXEC calls any thread makes
// while it holds the monitor. The exec ioctl is the queue submit: Mesa's xe backend calls ioctl() from the ICD, and
// the noop shim's own ioctl interpose serves it after this one.
// Build: xcrun clang -arch x86_64 -dynamiclib -Wall -Wextra -Werror tests/LockCount.c -o liblockcount.dylib -lobjc
// Run:   DYLD_INSERT_LIBRARIES=<shim>:liblockcount.dylib ./EncodeCostTests <bundle> locks
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/ioctl.h>

extern int objc_sync_enter(void *object);
extern int objc_sync_exit(void *object);

static _Atomic(void *) g_monitor;
static _Atomic(pthread_t) g_thread;
static _Atomic unsigned long g_enters, g_exec, g_exec_held;
static _Thread_local unsigned t_depth;   // this thread's holds of the monitor (it is recursive)

__attribute__((visibility("default"))) void lockcount_monitor(void *object) { atomic_store(&g_monitor, object); }
__attribute__((visibility("default"))) void lockcount_thread(pthread_t t) { atomic_store(&g_thread, t); }
__attribute__((visibility("default"))) unsigned long lockcount_enters(void) { return atomic_load(&g_enters); }
__attribute__((visibility("default"))) unsigned long lockcount_exec(void) { return atomic_load(&g_exec); }
__attribute__((visibility("default"))) unsigned long lockcount_exec_held(void) { return atomic_load(&g_exec_held); }

static int counted_enter(void *object)
{
    const int r = objc_sync_enter(object);
    if (object && object == atomic_load(&g_monitor)) {
        t_depth++;
        pthread_t t = atomic_load(&g_thread);
        if (t && pthread_equal(pthread_self(), t)) atomic_fetch_add(&g_enters, 1);
    }
    return r;
}
static int counted_exit(void *object)
{
    if (object && object == atomic_load(&g_monitor) && t_depth) t_depth--;
    return objc_sync_exit(object);
}
static int counted_ioctl(int fd, unsigned long request, ...)
{
    va_list ap; va_start(ap, request); void *arg = va_arg(ap, void *); va_end(ap);
    // DRM_IOCTL_XE_EXEC: type 'd', nr DRM_COMMAND_BASE (0x40) + DRM_XE_EXEC (0x09) (uapi/drm/xe_drm.h)
    if ((request & 0xffff) == (('d' << 8) | 0x49)) {
        atomic_fetch_add(&g_exec, 1);
        if (t_depth) atomic_fetch_add(&g_exec_held, 1);
    }
    return ioctl(fd, request, arg);
}
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *with, *what; } g_interpose[] = {
    { (const void *)counted_enter, (const void *)objc_sync_enter },
    { (const void *)counted_exit, (const void *)objc_sync_exit },
    { (const void *)counted_ioctl, (const void *)ioctl },
};
