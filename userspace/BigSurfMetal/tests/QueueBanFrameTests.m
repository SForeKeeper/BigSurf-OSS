// #624 stage 4: the plugin's Objective-C command buffers across a banned exec queue, run on the Mac. The bundle is
// loaded as EarlySubmitTests loads it (an uninitialised BigSurfMTLDevice, no accelerator port), over the xe noop shim
// with BSXE_XE_SHIM_BAN_AT, on a userland whose ICD exports bigsurf_anv_replace_queues (017 or later). Three command
// buffers, each a clear pass and a drawable: cb1 completes; the shim bans the queue at cb2's first batch, so cb2
// ends in MTLCommandBufferStatusError with MTLCommandBufferErrorDomain code 2 ("Caused GPU Timeout Error") or 1
// ("Discarded (victim of GPU error/recovery)"), its scheduled and completed handlers and its presentation run once and
// both waits return; cb3 is not nil, completes and presents.
//
// Under TT pressure the middle frame instead reports OutOfMemory. The following frame uses the original queue.
// The ban's batch-exec number is counted as in QueueBanTests.c: run without BSXE_XE_SHIM_BAN_AT, the test starts
// itself in "count" mode (start-up and cb1, the shim report's "jobs_with_batch"), then with BSXE_XE_SHIM_BAN_AT=that+1.
//
// Build:
//   xcrun clang -target x86_64-apple-macos14.4 -fobjc-arc -O1 -Wall -Wextra tests/QueueBanFrameTests.m -o QueueBanFrameTests \
//     -framework Foundation -framework Metal -framework IOSurface
// Run (shim: userspace/BigSurfXe/shim/build.py --userland build/xe-userland-017; bundle built against userland 017):
//   env -i PATH=/usr/bin:/bin HOME=$T TMPDIR=$T MESA_SHADER_CACHE_DISABLE=true INTEL_STUB_GPU_PLATFORM=lnl \
//     DYLD_INSERT_LIBRARIES=<shim>/libbsxe_xe_noop_drm_shim.dylib NVMTL_NO_POOL_REUSE=1 NVMTL_LOG_PATH=$T/nvmtl.log \
//     ./QueueBanFrameTests <bundle>/Contents/MacOS/BigSurfMTLDriver
// Exits 0 when every check holds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

// A drawable that counts its presentations (no texture: the plugin then only runs the presentation block).
@interface QBDrawable : NSObject <MTLDrawable> { @public int presented; }
@end
@implementation QBDrawable
- (void)present { presented++; }
- (void)presentAtTime:(CFTimeInterval)t { (void)t; presented++; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)d { (void)d; presented++; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)h { (void)h; }
- (CFTimeInterval)presentedTime { return 0; }
- (NSUInteger)drawableID { return 1; }
@end

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLTexture> target;

typedef struct { int scheduled, completed; } handlers;
// One frame: a clear pass on target and a drawable; returns after both waits.
static id<MTLCommandBuffer> frame(handlers *h, QBDrawable *d) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return nil;
    [cb addScheduledHandler:^(id<MTLCommandBuffer> b) { (void)b; h->scheduled++; }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { (void)b; h->completed++; }];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    [cb presentDrawable:d];
    [cb commit];
    [cb waitUntilScheduled];
    [cb waitUntilCompleted];
    return cb;
}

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
    char k[96]; snprintf(k, sizeof k, "\"%s\":", key);
    const char *p = text ? strstr(text, k) : NULL;
    return p ? strtoll(p + strlen(k), NULL, 10) : -1;
}
static int rerun(char *self, char *driver, char *const extra[]) {
    size_t n = 0; while (environ[n]) n++;
    char **env = calloc(n + 8, sizeof *env); size_t k = 0;
    for (size_t i = 0; i < n; i++) if (strncmp(environ[i], "BSXE_XE_SHIM_REPORT=", 20)) env[k++] = environ[i];
    for (size_t i = 0; extra[i]; i++) env[k++] = extra[i];
    char *argv[] = { self, driver, NULL };
    pid_t pid;
    if (posix_spawn(&pid, self, NULL, NULL, argv, env)) { perror("posix_spawn"); free(env); return -1; }
    int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    free(env);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
static int parent(char *self, char *driver) {
    const char *tmp = getenv("TMPDIR"); if (!tmp || !*tmp) tmp = "/tmp";
    char rep[512], repenv[600], phase[] = "QUEUEBAN_PHASE=count";
    snprintf(rep, sizeof rep, "%s/queueban-frame-count-%d.json", tmp, (int)getpid());
    snprintf(repenv, sizeof repenv, "BSXE_XE_SHIM_REPORT=%s", rep);
    char *count_env[] = { repenv, phase, NULL };
    int rc = rerun(self, driver, count_env);
    const long long jobs = json_int(read_file(rep), "jobs_with_batch");
    if (rc || jobs < 1) { fprintf(stderr, "count run: exit %d, jobs %lld\n", rc, jobs); return 1; }
    char ban[64], banphase[] = "QUEUEBAN_PHASE=ban";
    snprintf(ban, sizeof ban, "BSXE_XE_SHIM_BAN_AT=%lld", jobs + 1);
    snprintf(rep, sizeof rep, "%s/queueban-frame-ban-%d.json", tmp, (int)getpid());
    snprintf(repenv, sizeof repenv, "BSXE_XE_SHIM_REPORT=%s", rep);
    char *ban_env[] = { repenv, ban, banphase, NULL };
    rc = rerun(self, driver, ban_env);
    const char *report = read_file(rep);
    CHECK(rc == 0);
    CHECK(json_int(report, "exec-queue-banned") == 1);
    const char *logp = getenv("NVMTL_LOG_PATH"); const char *log = logp ? read_file(logp) : NULL;
    if (log) {
        const char *line = strstr(log, "vk: queue replaced gen=1 cause=");
        CHECK(line && strstr(line, " casualties=") && strstr(line, " quarantined=") && strstr(line, " ms="));
        CHECK(strstr(log, "queue replaced gen=2") == NULL);
        CHECK(strstr(log, "disabling backend") == NULL);
        CHECK(strstr(log, "command buffer begin FAILED") == NULL);
    }
    char oom[64];
    snprintf(oom, sizeof oom, "BSXE_XE_SHIM_ENOMEM_AT=%lld:2", jobs + 1);
    char *oom_env[] = { repenv, oom, "QUEUEBAN_PHASE=oom", NULL };
    CHECK(rerun(self, driver, oom_env) == 0);
    report = read_file(rep);
    CHECK(json_int(report, "exec-queue-create") == 1);
    CHECK(json_int(report, "exec-enomem") == 2);
    fprintf(stderr, "queueban-frame: ban at batch %lld: %s\n", jobs + 1, failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: QueueBanFrameTests <BigSurfMTLDriver>\n"); return 2; }
    const char *phase = getenv("QUEUEBAN_PHASE");
    if (!phase) return parent(argv[0], argv[1]);
    @autoreleasepool {
        if (!dlopen(argv[1], RTLD_NOW)) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
        Class D = NSClassFromString(@"BigSurfMTLDevice");
        if (!D) { fprintf(stderr, "no BigSurfMTLDevice\n"); return 3; }
        dev = class_createInstance(D, 0);   // never initialised: no accelerator port
        queue = [dev newCommandQueue];
        if (!queue) { fprintf(stderr, "no queue (Vulkan backend down?)\n"); return 3; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        target = [dev newTextureWithDescriptor:td];
        if (!target) { fprintf(stderr, "no target\n"); return 3; }
        handlers h1 = {0}, h2 = {0}, h3 = {0};
        QBDrawable *d1 = [QBDrawable new], *d2 = [QBDrawable new], *d3 = [QBDrawable new];
        id<MTLCommandBuffer> cb1 = frame(&h1, d1);
        CHECK(cb1 && cb1.status == MTLCommandBufferStatusCompleted && d1->presented == 1);
        if (!strcmp(phase, "count")) { fflush(stderr); exit(failures ? 1 : 0); }   // exit: the shim writes its report
        id<MTLCommandBuffer> cb2 = frame(&h2, d2);
        CHECK(cb2 != nil);
        CHECK(cb2.status == MTLCommandBufferStatusError);
        NSError *e = cb2.error;
        CHECK([e.domain isEqualToString:MTLCommandBufferErrorDomain]);
        const BOOL oom = !strcmp(phase, "oom");
        if (oom) CHECK(e.code == MTLCommandBufferErrorOutOfMemory);
        else CHECK((e.code == MTLCommandBufferErrorTimeout && [e.localizedDescription isEqualToString:@"Caused GPU Timeout Error"]) ||
              (e.code == MTLCommandBufferErrorInternal && [e.localizedDescription isEqualToString:@"Discarded (victim of GPU error/recovery)"]));
        fprintf(stderr, "cb2: status %lu, error %ld \"%s\"\n", (unsigned long)cb2.status, (long)e.code, e.localizedDescription.UTF8String);
        id<MTLCommandBuffer> cb3 = frame(&h3, d3);
        CHECK(cb3 != nil);
        CHECK(cb3.status == MTLCommandBufferStatusCompleted && cb3.error == nil);
        usleep(100000);   // handlers run on the completion queue; the waits above already joined them
        CHECK(h1.scheduled == 1 && h1.completed == 1);
        CHECK(h2.scheduled == 1 && h2.completed == 1 && d2->presented == (oom ? 0 : 1));
        CHECK(h3.scheduled == 1 && h3.completed == 1 && d3->presented == 1);
    }
    fprintf(stderr, "%s run: %s\n", phase, failures ? "FAILED" : "ok");
    fflush(stderr);
    exit(failures ? 1 : 0);   // exit, not _exit: the shim writes its report at exit (the device's dealloc is never reached)
}
