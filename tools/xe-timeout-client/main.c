/* One deliberately non-completing, preemptible job. Never run as a host test. */
#include "client.h"
#include "bsxe_io.h"
#include "bsxe_drm_uapi.h"
#include "uapi/drm/drm.h"
#include "uapi/drm/xe_drm.h"
#include <errno.h>
#include <inttypes.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define BO_SIZE (64u << 10)
#define BATCH_VA UINT64_C(0x100000)
#define MI_STORE_DWORD_IMM ((0x20u << 23) | 2u)
#define MI_ARB_CHECK (0x05u << 23)
#define MI_BATCH_BUFFER_START ((0x31u << 23) | (1u << 8) | 1u)

static void deadline(int sig) { (void)sig; _exit(124); }
static int call(struct bsxe_io *io, unsigned long cmd, void *arg)
{
    int e = io->ops->ioctl(io, cmd, arg);
    if (e) fprintf(stderr, "ioctl failed: %s\n", strerror(e));
    return e;
}
static int capture_guard(void)
{
    char text[8192];
    size_t n = sizeof(text);
    int e = sysctlbyname("debug.bigsurfxe_tdr_capture", text, &n, NULL, 0);
    if (!client_capture_empty(e, text, n)) {
        fputs("Refusing submission: capture unreadable or non-empty; preserve existing evidence.\n", stderr);
        return -1;
    }
    return 0;
}

static void usage(FILE *f)
{
    fputs("Usage: xe-timeout-client (--wait | --die)\n"
          "One preemptible spinner; --wait exits 0 on BAN, --die exits after ~1 s\n"
          "with no explicit cleanup. Total deadline: 30 s (exit 124).\n"
          "WARNING: GT reset bans every user queue with a started, incomplete job;\n"
          "a live desktop WindowServer may lose a frame or abort. A preemptible\n"
          "batch normally leads to ban without GT reset. Run at the END of a Surface run.\n", f);
}
int main(int argc, char **argv)
{
    enum client_mode mode = client_parse(argc, (const char *const *)argv);
    if (mode == MODE_HELP) { usage(stdout); return 0; }
    if (mode == MODE_INVALID) { usage(stderr); return 2; }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = deadline;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGALRM, &sa, NULL)) return 1;
    alarm(30); /* Armed before guard/open; stays armed during transport teardown. */
    if (capture_guard()) return 1;
    struct bsxe_io *io = NULL;
    int e = bsxe_io_open_fd("/dev/dri/renderD128", &io);
    if (e) e = bsxe_io_open_iokit(&io);
    if (e) { fprintf(stderr, "open: %s\n", strerror(e)); return 1; }
    int result = 1;
    struct drm_xe_vm_create vm = {0};
    if (call(io, DRM_IOCTL_XE_VM_CREATE, &vm)) goto out;
    /* Same system-memory region query and UC/PAT pairing as xetool/store_once. */
    struct drm_xe_device_query query = {.query = DRM_XE_DEVICE_QUERY_MEM_REGIONS};
    uint64_t regions[512];
    if (call(io, DRM_IOCTL_XE_DEVICE_QUERY, &query) || query.size > sizeof(regions)) goto out;
    query.data = (uint64_t)(uintptr_t)regions;
    if (call(io, DRM_IOCTL_XE_DEVICE_QUERY, &query)) goto out;
    struct drm_xe_query_mem_regions *mr = (void *)regions;
    uint32_t placement = 0;
    size_t header = sizeof(*mr);
    if (query.size < header || mr->num_mem_regions > (query.size - header) / sizeof(mr->mem_regions[0])) goto out;
    for (uint32_t i = 0; i < mr->num_mem_regions; i++)
        if (mr->mem_regions[i].mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM && mr->mem_regions[i].instance < 32)
            placement = 1u << mr->mem_regions[i].instance;
    if (!placement) goto out;
    struct drm_xe_gem_create gc = {.size = BO_SIZE, .placement = placement,
                                  .cpu_caching = DRM_XE_GEM_CPU_CACHING_WC};
    if (call(io, DRM_IOCTL_XE_GEM_CREATE, &gc)) goto out;
    struct drm_xe_gem_mmap_offset mo = {.handle = gc.handle};
    if (call(io, DRM_IOCTL_XE_GEM_MMAP_OFFSET, &mo)) goto out;
    struct nmx_drm_mmap mm = {.offset = mo.offset, .size = BO_SIZE, .prot = PROT_READ | PROT_WRITE};
    if (call(io, NMX_DRM_IOCTL_MMAP, &mm) || !mm.addr) goto out;
    uint32_t *batch = (void *)(uintptr_t)mm.addr;
    memset(batch, 0, BO_SIZE);
    /* igt_spinner_create_request: store marker, arbitration point, 128 NOOPs,
     * first-level PPGTT BBS to self. No non-preemptible arbitration disable. */
    batch[0] = MI_STORE_DWORD_IMM;
    batch[1] = (uint32_t)(BATCH_VA + 4096);
    batch[2] = 0;
    batch[3] = 1;
    batch[4] = MI_ARB_CHECK;
    batch[133] = MI_BATCH_BUFFER_START;
    batch[134] = (uint32_t)BATCH_VA;
    batch[135] = 0;
    __sync_synchronize();
    struct drm_syncobj_create sc = {0};
    if (call(io, DRM_IOCTL_SYNCOBJ_CREATE, &sc)) goto out;
    struct drm_xe_sync sync = {.type = DRM_XE_SYNC_TYPE_SYNCOBJ,
                               .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = sc.handle};
    struct drm_xe_vm_bind bind = {.vm_id = vm.vm_id, .num_binds = 1,
                                 .num_syncs = 1, .syncs = (uint64_t)(uintptr_t)&sync};
    bind.bind.obj = gc.handle;
    bind.bind.range = BO_SIZE;
    bind.bind.addr = BATCH_VA;
    bind.bind.op = DRM_XE_VM_BIND_OP_MAP;
    bind.bind.pat_index = 3; /* Meteor Lake UC: xetool PAT_UC. */
    if (call(io, DRM_IOCTL_XE_VM_BIND, &bind)) goto out;
    struct drm_xe_engine_class_instance engine = {.engine_class = DRM_XE_ENGINE_CLASS_RENDER};
    struct drm_xe_exec_queue_create qc = {.width = 1, .num_placements = 1,
        .vm_id = vm.vm_id, .instances = (uint64_t)(uintptr_t)&engine};
    if (call(io, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &qc)) goto out;
    char comm[64] = {0};
    if (proc_name(getpid(), comm, sizeof(comm)) <= 0) goto out;
    if (capture_guard()) goto out; /* Immediately before the only EXEC. */
    sync.flags = 0; /* EXEC waits for the VM bind; the spinner has no signal fence. */
    struct drm_xe_exec exec = {.exec_queue_id = qc.exec_queue_id, .num_syncs = 1,
        .syncs = (uint64_t)(uintptr_t)&sync, .address = BATCH_VA, .num_batch_buffer = 1};
    if (call(io, DRM_IOCTL_XE_EXEC, &exec)) goto out;
    printf("pid=%ld comm=%s eq-id=%" PRIu32 "\n", (long)getpid(), comm, qc.exec_queue_id);
    fflush(stdout);
    if (mode == MODE_DIE) {
        struct timespec left = {1, 0};
        while (nanosleep(&left, &left) && errno == EINTR) {}
        _exit(0); /* Deliberately let drm_file release see a pending job. */
    }
    for (;;) {
        struct drm_xe_exec_queue_get_property prop = {.exec_queue_id = qc.exec_queue_id,
            .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN};
        if (call(io, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &prop)) goto out;
        if (prop.value) { result = 0; break; }
        const struct timespec pause = {0, 10000000};
        nanosleep(&pause, NULL);
    }
out:
    /* Kernel file release owns VM/queue/BO cleanup, including partial setup.
     * No unbind wait or job wait; alarm remains armed if close stalls. */
    io->ops->close(io);
    return result;
}
