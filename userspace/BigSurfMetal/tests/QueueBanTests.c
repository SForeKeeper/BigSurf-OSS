// #624 stage 3: the plugin's Vulkan backend survives xe banning its exec queue. The bundle is loaded as drawbench loads
// it, over the xe noop shim with BSXE_XE_SHIM_BAN_AT (stage 1), on a userland whose ICD exports
// bigsurf_anv_replace_queues (stage 2, build/xe-userland-017 or later). Three frames of three command buffers each
// (a buffer fill), all submitted before the first is waited on. The shim bans the queue at frame 2's second submit:
// that job's fence signals, the third submit returns DEVICE_LOST and replaces the queue (guilty), the first two
// finish as victims. Frame 3 begins, submits and finishes 0 on the new queue.
//
// The ban's batch-exec number depends on how many batches the backend's start-up submits. The test counts it: run
// without BSXE_XE_SHIM_BAN_AT it starts itself once in "count" mode (start-up, frame 1 and frame 2's first submit,
// the shim report's "jobs_with_batch"), then once more with BSXE_XE_SHIM_BAN_AT=jobs_with_batch+1.
//
// Build (beside drawbench):
//   xcrun clang -target x86_64-apple-macos14.4 -O2 -Wall -Wextra -Werror tests/QueueBanTests.c -o QueueBanTests
// Run over the xe noop shim (userspace/BigSurfXe/shim/build.py --userland build/xe-userland-017) and a bundle built
// against userland 017:
//   env -i PATH=/usr/bin:/bin HOME=$T TMPDIR=$T MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl \
//     DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 NVMTL_LOG_PATH=$T/nvmtl.log \
//     ./QueueBanTests <bundle>/Contents/MacOS/BigSurfMTLDriver
// NVMTL_NO_POOL_REUSE=1 as for drawbench: the shim executes nothing, so no completion witness may be recorded.
// Exits 0 when every check holds.
#include <dlfcn.h>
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

enum { FRAMES = 3, PER_FRAME = 3 };

static char *read_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    static char buf[1 << 20];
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

static int parent(char *self, char *driver) {
    const char *tmp = getenv("TMPDIR"); if (!tmp || !*tmp) tmp = "/tmp";
    char rep[512], repenv[600], phase[] = "QUEUEBAN_PHASE=count";
    snprintf(rep, sizeof rep, "%s/queueban-count-%d.json", tmp, (int)getpid());
    snprintf(repenv, sizeof repenv, "BSXE_XE_SHIM_REPORT=%s", rep);
    char *count_env[] = { repenv, phase, NULL };
    int rc = rerun(self, driver, count_env);
    const long long jobs = json_int(read_file(rep), "jobs_with_batch");
    if (rc || jobs < 1) { fprintf(stderr, "count run: exit %d, jobs %lld\n", rc, jobs); return 1; }
    char ban[64], banphase[] = "QUEUEBAN_PHASE=ban";
    snprintf(ban, sizeof ban, "BSXE_XE_SHIM_BAN_AT=%lld", jobs + 1);
    snprintf(rep, sizeof rep, "%s/queueban-ban-%d.json", tmp, (int)getpid());
    snprintf(repenv, sizeof repenv, "BSXE_XE_SHIM_REPORT=%s", rep);
    char *ban_env[] = { repenv, ban, banphase, NULL };
    rc = rerun(self, driver, ban_env);
    const char *report = read_file(rep);
    CHECK(rc == 0);
    CHECK(json_int(report, "ban_at") == jobs + 1);
    CHECK(json_int(report, "exec-queue-banned") == 1);
    CHECK(json_int(report, "exec-on-banned-queue") >= 1);
    CHECK(json_int(report, "exec-queue-create") >= 2);   // vkCreateDevice's, the replacement's
    const char *logp = getenv("NVMTL_LOG_PATH"); const char *log = logp ? read_file(logp) : NULL;
    if (log) {
        CHECK(strstr(log, "vk: queue replaced gen=1 cause=submit(-4)") != NULL);
        CHECK(strstr(log, "queue replaced gen=2") == NULL);
        CHECK(strstr(log, "disabling backend") == NULL);
    }
    fprintf(stderr, "queueban: ban at batch %lld: %s\n", jobs + 1, failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: QueueBanTests <BigSurfMTLDriver>\n"); return 2; }
    const char *phase = getenv("QUEUEBAN_PHASE");
    if (!phase) return parent(argv[0], argv[1]);
    const int counting = !strcmp(phase, "count");
    void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!bundle) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
    SYM(nvmtl_vk_init)
    SYM(nvmtl_vk_buffer_create)
    SYM(nvmtl_vk_queue_create)
    SYM(nvmtl_vk_cmd_begin)
    SYM(nvmtl_vk_cmd_fill_buffer)
    SYM(nvmtl_vk_inflight_new)
    SYM(nvmtl_vk_submit_begin_at)
    SYM(nvmtl_vk_submit_finish)
    SYM(nvmtl_vk_inflight_loss)
    SYM(nvmtl_vk_queue_generation)
    SYM(nvmtl_vk_recovered)
    if (nvmtl_vk_init()) { fprintf(stderr, "nvmtl_vk_init failed\n"); return 4; }
    nvk_queue q = {0}; nvk_buffer b = {0};
    if (nvmtl_vk_queue_create(&q) || nvmtl_vk_buffer_create(1u << 16, 0, &b)) { fprintf(stderr, "queue or buffer failed\n"); return 5; }
    CHECK(nvmtl_vk_queue_generation() == 0);
    for (unsigned frame = 1; frame <= FRAMES; frame++) {
        nvk_cmdbuf c[PER_FRAME]; nvmtl_inflight *f[PER_FRAME]; int begun[PER_FRAME];
        for (unsigned i = 0; i < PER_FRAME; i++) {
            f[i] = nvmtl_vk_inflight_new();
            if (!f[i] || nvmtl_vk_cmd_begin(&q, &c[i]) || nvmtl_vk_cmd_fill_buffer(&c[i], &b, 0, 4096, (uint8_t)(frame * 16 + i))) {
                fprintf(stderr, "frame %u: command buffer %u not recorded (backend down?)\n", frame, i); return 6; }
            begun[i] = nvmtl_vk_submit_begin_at(&c[i], f[i], "queueban");
            if (counting && frame == 2) exit(begun[i] ? 7 : 0);   // exit: the shim writes its report at exit
        }
        unsigned guilty = 0, victims = 0, other = 0, ok = 0;
        for (unsigned i = 0; i < PER_FRAME; i++) {
            const int r = begun[i] ? begun[i] : nvmtl_vk_submit_finish(f[i]);
            const int loss = nvmtl_vk_inflight_loss(f[i]);
            if (!r) ok++;
            else if (r == -2 && loss == NVMTL_LOSS_GUILTY) guilty++;
            else if (r == -2 && loss == NVMTL_LOSS_VICTIM) victims++;
            else other++;
            fprintf(stderr, "frame %u cb %u: %s %d loss %d\n", frame, i, begun[i] ? "submit" : "finish", r, loss);
        }
        if (frame == 2) {
            CHECK(guilty == 1 && victims == PER_FRAME - 1 && !ok && !other);
            CHECK(begun[1] == 0 && begun[2] == -2 && nvmtl_vk_inflight_loss(f[2]) == NVMTL_LOSS_GUILTY);
            CHECK(nvmtl_vk_queue_generation() == 1 && nvmtl_vk_recovered() == 1);
        } else {
            CHECK(ok == PER_FRAME && !guilty && !victims && !other);
        }
    }
    CHECK(nvmtl_vk_queue_generation() == 1 && nvmtl_vk_recovered() == 1);
    fprintf(stderr, "ban run: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;   // exit, not _exit: the shim writes its report at exit
}
