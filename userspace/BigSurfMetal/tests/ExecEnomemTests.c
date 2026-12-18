// Submit through the built Metal bundle and ANV on simulated TT placement failure. Park both
// buffer placements and textures, refuse the first ioctl, and return another texture from a
// release thread while ANV holds its real submit mutex on the retry. Persistent pressure must
// fail only the command buffer. A later frame can use the original queue.
//
// N depends on how many batches the backend's start-up and the parks submit. The test counts it: run without
// EXECENOMEM_PHASE it starts itself once in "count" mode, which exits before the submit (the shim report's
// "exec_attempts"), then once per case with BSXE_XE_SHIM_ENOMEM_AT=exec_attempts+1.
//
// Build (beside drawbench):
//   xcrun clang -target x86_64-apple-macos14.4 -O2 -Wall -Wextra -Werror tests/ExecEnomemTests.c -o ExecEnomemTests
// Run over the xe noop shim (userspace/BigSurfXe/shim/build.py) and a bundle built against the same userland:
//   env -i PATH=/usr/bin:/bin HOME=$T TMPDIR=$T MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl \
//     DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 NVMTL_LOG_PATH=$T/nvmtl.log \
//     NVMTL_TEX_PARK_AGE_MS=600000 ./ExecEnomemTests <bundle>/Contents/MacOS/BigSurfMTLDriver
// NVMTL_NO_POOL_REUSE=1 as for drawbench: the shim executes nothing, so no completion witness may be recorded.
// NVMTL_TEX_PARK_AGE_MS keeps the parked textures from expiring before the submit. Exits 0 when every check holds.
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <errno.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../plugin/nvmtl_vk.h"
#include "../plugin/nvmtl_recover.h"

extern char **environ;

#define SYM(name) __typeof__(name) *name = dlsym(bundle, #name); if (!name) { fprintf(stderr, "missing %s\n", #name); return 3; }
static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

enum { PARKED = 4, SIDE = 512 };

// The shim calls inside the ioctl. A bounded rendezvous also lets the submit release ANV's
// mutex if a regression sends the release thread into anv_FreeMemory.
static dispatch_semaphore_t release_image, released;
static nvk_image returning;
static nvmtl_tex_park_key return_key;
static __typeof__(nvmtl_vk_tex_park_put) *park_image;
static __typeof__(nvmtl_vk_image_destroy) *destroy_image;
static int parked, returned_during_ioctl;
static void inside_retry(void)
{
    dispatch_semaphore_signal(release_image);
    returned_during_ioctl = dispatch_semaphore_wait(released, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0;
}
static void *release_texture(void *unused)
{
    (void)unused;
    if (dispatch_semaphore_wait(release_image, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)))
        return NULL;
    parked = park_image(&return_key, &returning) == 0;
    if (!parked) destroy_image(&returning);
    dispatch_semaphore_signal(released);
    return NULL;
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    static char buf[1 << 22];
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return buf;
}
static long long json_int(const char *text, const char *key) {
    char k[96]; snprintf(k, sizeof k, "\"%s\":", key);   // strtoll skips the space after the colon
    const char *p = text ? strstr(text, k) : NULL;
    return p ? strtoll(p + strlen(k), NULL, 10) : -1;
}

// Runs this program again with extra environment entries; returns its exit status.
static int rerun(char *self, char *driver, char *const extra[]) {
    size_t n = 0; while (environ[n]) n++;
    char **env = calloc(n + 8, sizeof *env); size_t k = 0;
    for (size_t i = 0; i < n; i++) if (strncmp(environ[i], "BSXE_XE_SHIM_REPORT=", 20)) env[k++] = environ[i];
    for (size_t i = 0; extra[i]; i++) env[k++] = extra[i];
    char *argv[] = { self, driver, NULL };
    pid_t pid;
    if (posix_spawn(&pid, self, NULL, NULL, argv, env)) { perror("posix_spawn"); return -1; }
    int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    free(env);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

// One child run: returns its exit status and leaves its shim report in *report.
static int run_case(char *self, char *driver, const char *phase, long long at, int times, const char **report) {
    const char *tmp = getenv("TMPDIR"); if (!tmp || !*tmp) tmp = "/tmp";
    static char rep[512], repenv[600], phasenv[64], enomem[64];
    snprintf(rep, sizeof rep, "%s/execenomem-%s-%d.json", tmp, phase, (int)getpid());
    snprintf(repenv, sizeof repenv, "BSXE_XE_SHIM_REPORT=%s", rep);
    snprintf(phasenv, sizeof phasenv, "EXECENOMEM_PHASE=%s", phase);
    snprintf(enomem, sizeof enomem, "BSXE_XE_SHIM_ENOMEM_AT=%lld:%d", at, times);
    char *env[] = { repenv, phasenv, at ? enomem : NULL, NULL };
    const int rc = rerun(self, driver, env);
    *report = read_file(rep);
    return rc;
}

static int parent(char *self, char *driver) {
    const char *report;
    int rc = run_case(self, driver, "count", 0, 0, &report);
    const long long before = json_int(report, "exec_attempts");
    if (rc || before < 1) { fprintf(stderr, "count run: exit %d, exec attempts %lld\n", rc, before); return 1; }

    rc = run_case(self, driver, "once", before + 1, 1, &report);
    CHECK(rc == 0);
    CHECK(json_int(report, "exec-enomem") == 1);
    CHECK(json_int(report, "exec_attempts") == before + 2);   // the refused attempt and the resubmit, nothing more
    CHECK(json_int(report, "exec-queue-create") == 1);        // vkCreateDevice's only: no replacement

    rc = run_case(self, driver, "twice", before + 1, 2, &report);
    CHECK(rc == 0);
    CHECK(json_int(report, "exec-enomem") == 2);
    CHECK(json_int(report, "exec_attempts") == before + 3);
    CHECK(json_int(report, "exec-queue-create") == 1);

    rc = run_case(self, driver, "persistent", before + 1, 99, &report);
    CHECK(rc == 0);
    CHECK(json_int(report, "exec_attempts") == before + 2);
    CHECK(json_int(report, "exec-queue-create") == 1);
    fprintf(stderr, "execenomem: refused at exec attempt %lld: %s\n", before + 1, failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: ExecEnomemTests <BigSurfMTLDriver>\n"); return 2; }
    const char *phase = getenv("EXECENOMEM_PHASE");
    if (!phase) return parent(argv[0], argv[1]);
    const int counting = !strcmp(phase, "count"), once = !strcmp(phase, "once");
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
    SYM(nvmtl_vk_init)
    SYM(nvmtl_vk_buffer_create)
    SYM(nvmtl_vk_buffer_retire)
    SYM(nvmtl_vk_alloc_split)
    SYM(nvmtl_vk_image_destroy)
    SYM(nvmtl_vk_tex_park_take)
    SYM(nvmtl_vk_queue_create)
    SYM(nvmtl_vk_image_create)
    SYM(nvmtl_vk_tex_park_put)
    SYM(nvmtl_vk_tex_park_held)
    SYM(nvmtl_vk_cmd_begin)
    SYM(nvmtl_vk_cmd_fill_buffer)
    SYM(nvmtl_vk_inflight_new)
    SYM(nvmtl_vk_submit_begin_at)
    SYM(nvmtl_vk_submit_finish)
    SYM(nvmtl_vk_inflight_loss)
    SYM(nvmtl_vk_queue_generation)
    SYM(nvmtl_vk_exec_enomem_counts)
    if (nvmtl_vk_init()) { fprintf(stderr, "nvmtl_vk_init failed\n"); return 4; }
    nvk_queue q = {0}; nvk_buffer b = {0};
    if (nvmtl_vk_queue_create(&q) || nvmtl_vk_buffer_create(1u << 16, 0, &b)) { fprintf(stderr, "queue or buffer failed\n"); return 5; }
    // Dead textures the park holds, as a compositor's released render targets
    for (unsigned i = 0; i < PARKED; i++) {
        nvk_image img = {0};
        if (nvmtl_vk_image_create(SIDE, SIDE, &img)) { fprintf(stderr, "image %u not made\n", i); return 6; }
        const nvmtl_tex_park_key key = { SIDE, SIDE, img.fmt, 1, 1, 1, 0, 0, 0, img.usage };
        if (nvmtl_vk_tex_park_put(&key, &img)) { fprintf(stderr, "image %u not parked (park off?)\n", i); return 6; }
    }
    uint64_t held[2]; nvmtl_vk_tex_park_held(held);
    CHECK(held[0] == PARKED);
    uint64_t buckets[NVMTL_AB_N];
    for (int shared = 0; shared <= 1; ++shared) {
        nvk_buffer dead = {0};
        if (nvmtl_vk_buffer_create((8u + shared) << 20, shared, &dead)) return 6;
        nvmtl_vk_buffer_retire(&dead);
    }
    nvmtl_vk_alloc_split(buckets);
    CHECK(buckets[NVMTL_AB_BPARK] >= (17u << 20));
    pthread_t thread;
    if (once) {
        if (nvmtl_vk_image_create(SIDE + 1, SIDE, &returning)) return 6;
        return_key = (nvmtl_tex_park_key){ SIDE + 1, SIDE, returning.fmt, 1, 1, 1, 0, 0, 0, returning.usage };
        park_image = nvmtl_vk_tex_park_put;
        destroy_image = nvmtl_vk_image_destroy;
        release_image = dispatch_semaphore_create(0);
        released = dispatch_semaphore_create(0);
        void (*on_retry)(void (*)(void)) = dlsym(RTLD_DEFAULT, "xe_shim_on_exec_retry");
        if (!on_retry || pthread_create(&thread, NULL, release_texture, NULL)) return 6;
        on_retry(inside_retry);
    }
    if (counting) exit(failures ? 7 : 0);   // exit: the shim writes its report at exit

    nvk_cmdbuf c; nvmtl_inflight *f = nvmtl_vk_inflight_new();
    if (!f || nvmtl_vk_cmd_begin(&q, &c) || nvmtl_vk_cmd_fill_buffer(&c, &b, 0, 4096, 0x5a)) { fprintf(stderr, "not recorded\n"); return 8; }
    const int begun = nvmtl_vk_submit_begin_at(&c, f, "execenomem");
    if (once) {
        pthread_join(thread, NULL);
        CHECK(parked && returned_during_ioctl);
        CHECK(nvmtl_vk_tex_park_take(&return_key, &returning) == 0);
        nvmtl_vk_image_destroy(&returning);
    }
    nvmtl_vk_alloc_split(buckets);
    CHECK(buckets[NVMTL_AB_BPARK] == 0);
    uint64_t n[7]; nvmtl_vk_exec_enomem_counts(n);
    nvmtl_vk_tex_park_held(held);
    fprintf(stderr, "%s: submit %d loss %d; refusals %llu drained %llu (%llu bytes) resubmit ok %llu refused %llu late %llu, "
            "stall %llu us\n", phase, begun, nvmtl_vk_inflight_loss(f), n[0], n[1], n[2], n[3], n[4], n[5], n[6] / 1000);
    CHECK(n[0] == 1 && n[1] == PARKED && n[2] >= PARKED * (uint64_t)SIDE * SIDE * 4 && n[5] == 0);
    CHECK(held[0] == 0 && held[1] == 0);
    CHECK(n[6] < 1000000000ull);   // the shim refuses at once, so only the drain and the retire wait count
    if (once) {
        CHECK(begun == 0 && n[3] == 1 && n[4] == 0);
        CHECK(nvmtl_vk_submit_finish(f) == 0);
        CHECK(nvmtl_vk_queue_generation() == 0);
    } else {
        CHECK(begun == NVMTL_SUBMIT_OUT_OF_MEMORY && n[3] == 0 && n[4] == 1);
        CHECK(nvmtl_vk_inflight_loss(f) == NVMTL_LOSS_NONE && nvmtl_vk_queue_generation() == 0);
        CHECK(!c.cb && !c.pool);
        if (!strcmp(phase, "persistent")) return failures != 0;
        nvk_cmdbuf c2; nvmtl_inflight *f2 = nvmtl_vk_inflight_new();
        if (!f2 || nvmtl_vk_cmd_begin(&q, &c2) || nvmtl_vk_cmd_fill_buffer(&c2, &b, 0, 4096, 0xa5)) { fprintf(stderr, "next not recorded\n"); return 9; }
        CHECK(nvmtl_vk_submit_begin_at(&c2, f2, "execenomem") == 0 && nvmtl_vk_submit_finish(f2) == 0);
    }
    fprintf(stderr, "%s run: %s\n", phase, failures ? "FAILED" : "ok");
    return failures ? 1 : 0;   // exit, not _exit: the shim writes its report at exit
}
