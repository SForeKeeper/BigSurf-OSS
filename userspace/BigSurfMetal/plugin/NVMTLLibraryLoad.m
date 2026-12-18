/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include <xlocale.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <dirent.h>
#import "NVMTLObjects.h"
#include "nvmtl_air_memo.h"
#include "nvmtl_touch.h"
static nvmtl_touch_set gNVMTLTouch;
// A cache hit's recency (nvmtl_touch.h); the first refusal in a folder is logged, the later calls there are not made.
static void nvmtl_touch_file(const char *path) {
    if (nvmtl_touch(&gNVMTLTouch, path, utimes) < 0 && (errno == EPERM || errno == EACCES))
        nvlog("cache: setting the times of %s refused (%s) - this process stops setting them in that folder", path, strerror(errno));
}
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>

void nvlog(const char *fmt, ...);

#import <CommonCrypto/CommonDigest.h>
#include <unistd.h>
#include "nvmtl_recipe.h"
#include "nvmtl_shader_store.h"
#define NVMTL_CACHE_IO_FAILED(path, err) nvlog("cache: STORE FAILED %s: %s", (path), strerror(err))
#include "nvmtl_cache_io.h"
#include "nvmtl_xlate_tag.h"
#include "nvmtl_cache_warm.h"
#include "nvmtl_link_key.h"
#include "nvmtl_lk2.h"
#include "nvmtl_lk1.h"
#include <pwd.h>
typedef int (*nvmtl_translate_fn)(const char *ll, const char *stage, uint8_t **out, size_t *out_len, char *err, size_t err_len);
typedef int (*nvmtl_fc_fn)(const char *ll, const char *stage, const uint32_t *idx, const uint32_t *sizes,
                           const uint8_t *const *payloads, size_t n, uint8_t **out, size_t *out_len, char *err, size_t err_len);
typedef int (*nvmtl_refl_fn)(const char *ll, const char *stage, uint8_t **out, size_t *out_len, char *err, size_t err_len);
typedef int (*nvmtl_refl_fc_fn)(const char *ll, const char *stage,
                                const uint32_t *idx, const uint32_t *sizes, const uint8_t **payloads, size_t n,
                                uint8_t **out, size_t *out_len, char *err, size_t err_len);
typedef void (*nvmtl_free_fn)(uint8_t *p, size_t len);

typedef int (*nvmtl_lower_fn)(const uint8_t *, size_t, uint8_t **, size_t *, char *, size_t);
static nvmtl_lower_fn xlate_lower;
typedef int (*nvmtl_lower_ex_fn)(const uint8_t *, size_t, uint32_t, uint8_t **, size_t *, uint32_t *, char *, size_t);
static nvmtl_lower_ex_fn xlate_lower_ex;
static nvmtl_translate_fn xlate;
static char gXlateTag[80] = "untagged";
// R2-P2: the digest from the kit's sidecar when it names the loaded translator's LC_UUID, else the file's own.
static void nvmtl_translator_cache_tag(const char *path, const void *symbol, char *tag, size_t capacity) {
    char ident[1200];
    nvmtl_image_ident(symbol, ident, sizeof ident);
    NSString *sidecar = [[[@(path) stringByDeletingLastPathComponent] stringByDeletingLastPathComponent]
                         stringByAppendingPathComponent:@"Resources/libnvmtl_translate.dylib.sha256"];
    if (!nvmtl_xlate_tag_sidecar(sidecar.fileSystemRepresentation, ident, tag, capacity)) return;
    if (!nvmtl_xlate_tag_hash(path, tag, capacity)) return;
    snprintf(tag, capacity, "private-%d-%llx", getpid(), (unsigned long long)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
    nvlog("translator cache: content read failed; using process-private identity");
}
static void nvtrace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
typedef int (*nvmtl_sampler_fn)(const char *, const char *, const char *, uint8_t **, size_t *, char *, size_t);
static nvmtl_sampler_fn xlate_sampler;
typedef void (*nvmtl_tglen_fn)(const uint32_t *, uint32_t);
static nvmtl_tglen_fn xlate_tglen;
static nvmtl_fc_fn xlate_fc;
static nvmtl_refl_fn xlate_refl;
static nvmtl_refl_fc_fn xlate_refl_fc;
static nvmtl_free_fn xlate_free;
typedef int (*nvmtl_vrefs_fn)(const char *, uint8_t **, size_t *, char *, size_t);
typedef int (*nvmtl_link_fn)(const char *, const char *, const char *const *, const char *const *, size_t, uint8_t **, size_t *, char *, size_t);
static nvmtl_vrefs_fn xlate_vrefs;
static nvmtl_link_fn xlate_link;
typedef int (*nvmtl_link_rt_fn)(const char *, const char *, const char *const *, const char *const *, size_t,
                                const char *const *, const char *const *, size_t, uint8_t **, size_t *, char *, size_t);
static nvmtl_link_rt_fn xlate_link_rt;
typedef int (*nvmtl_link_ext_fn)(const char *, const char *const *, size_t, uint8_t **, size_t *, char *, size_t);
static nvmtl_link_ext_fn xlate_link_ext;
typedef int (*nvmtl_lower_mesh_fn)(const char *, const char *, uint8_t **, size_t *, uint8_t **, size_t *, uint32_t *, char *, size_t);
static nvmtl_lower_mesh_fn xlate_lower_mesh;
typedef int (*nvmtl_lower_mesh2_fn)(const char *, const char *, const char *, const char *, uint32_t, uint32_t,
    uint8_t **, size_t *, uint8_t **, size_t *, uint8_t **, size_t *, uint32_t *, char *, size_t);
static nvmtl_lower_mesh2_fn xlate_lower_mesh2;
static char kNVMTLTableFns;

static void nvmtl_xlate_once_body(void);
static int nvmtl_xlate_ready(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        bs_init_xlate_main = pthread_main_np();
        nvmtl_xlate_once_body();
        bs_init_xlate_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    });
    return xlate != NULL;
}
// R2-P2: -[BigSurfMTLDevice initWithAcceleratorPort:] opens the translator on a global queue; a later call finds it open.
void nvmtl_xlate_preload(void) { (void)nvmtl_xlate_ready(); }
static void nvmtl_xlate_once_body(void) {
    {
        Dl_info info; NSString *bundled = nil;
        if (dladdr((const void *)&nvmtl_xlate_ready, &info) && info.dli_fname)
            bundled = [[@(info.dli_fname) stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"libnvmtl_translate.dylib"];
        if (!bundled || access(bundled.fileSystemRepresentation,R_OK)!=0) { nvlog("translate: bundled translator absent"); return; }
        const char *xpath = bundled.fileSystemRepresentation;
        void *h = dlopen(xpath, RTLD_NOW | RTLD_LOCAL);
        if (h) nvmtl_translator_cache_tag(xpath, dlsym(h, "nvmtl_translate"), gXlateTag, sizeof gXlateTag);
        if (!getenv("NVMTL_NO_AIR_UNROLL")) strlcat(gXlateTag, "-u2", sizeof gXlateTag);
        if (!h) { nvlog("translate: dlopen(%s): %s", xpath, dlerror()); return; }
        xlate = (nvmtl_translate_fn)dlsym(h, "nvmtl_translate");
        { char tid[1200];
          nvlog("translate: opened %s (cache tag %s)%s", nvmtl_image_ident((const void *)xlate, tid, sizeof tid), gXlateTag,
                xlate ? "" : " - it has NO nvmtl_translate"); }
        xlate_lower = (nvmtl_lower_fn)dlsym(h, "nvmtl_lower_buffer_addresses");
        xlate_lower_ex = (nvmtl_lower_ex_fn)dlsym(h, "nvmtl_lower_buffer_addresses_ex");
        xlate_free = (nvmtl_free_fn)dlsym(h, "nvmtl_translate_free");
        xlate_sampler = (nvmtl_sampler_fn)dlsym(h, "nvmtl_translate_samplers");
        xlate_tglen = (nvmtl_tglen_fn)dlsym(h, "nvmtl_translate_set_threadgroup_lengths");
        if (!xlate_tglen) nvlog("translate: no nvmtl_translate_set_threadgroup_lengths in this translator — dynamic threadgroup memory stays unsized (MPS convolutions read zeros)");
        xlate_fc = (nvmtl_fc_fn)dlsym(h, "nvmtl_translate_fc");
        xlate_vrefs = (nvmtl_vrefs_fn)dlsym(h, "nvmtl_visible_refs");
        xlate_link = (nvmtl_link_fn)dlsym(h, "nvmtl_link_visible");
        xlate_link_rt = (nvmtl_link_rt_fn)dlsym(h, "nvmtl_link_runtime");
        if (!xlate_link_rt) nvlog("translate: no nvmtl_link_runtime in this translator - visible function tables cannot be linked");
        xlate_link_ext = (nvmtl_link_ext_fn)dlsym(h, "nvmtl_link_externs");
        xlate_lower_mesh = (nvmtl_lower_mesh_fn)dlsym(h, "nvmtl_lower_mesh");
        if (!xlate_lower_mesh) nvlog("translate: no nvmtl_lower_mesh in this translator - mesh pipelines will be refused");
        xlate_lower_mesh2 = (nvmtl_lower_mesh2_fn)dlsym(h, "nvmtl_lower_mesh2");
        if (!xlate_lower_mesh2) nvlog("translate: no nvmtl_lower_mesh2 in this translator - object stages, indirect mesh draws and mesh constants will be refused");
        if (!xlate_link_ext) nvlog("translate: no nvmtl_link_externs in this translator - dynamic-library externs cannot be linked");
        if (!xlate_link) nvlog("translate: no nvmtl_link_visible in this translator — kernels with visible-function references cannot be linked");
        xlate_refl = (nvmtl_refl_fn)dlsym(h, "nvmtl_reflect");
        xlate_refl_fc = (nvmtl_refl_fc_fn)dlsym(h, "nvmtl_reflect_fc");
        void (*setcaps)(uint32_t) = (void (*)(uint32_t))dlsym(h, "nvmtl_translate_set_caps");
        if (setcaps) setcaps(3u); else nvlog("translate: no nvmtl_translate_set_caps in this translator — written textures stay R32f-declared (one channel)");
        if (!xlate) { nvlog("translate: no nvmtl_translate symbol"); return; }
        nvlog("translate: in-process AIR->SPIR-V library loaded");
    }
}

#ifndef NVMTL_AIRCACHE_DIR
#define NVMTL_AIRCACHE_DIR "/Library/GPUBundles/nvmtl/aircache"
#endif

static _Atomic unsigned long gAirHit, gAirMiss, gAirStored;

static NSString *nvmtl_aircache_dir(void) {
    static NSString *dir; static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (bs_login_begin) {
            dir = [@(bs_login_root) stringByAppendingPathComponent:@"aircache"];
            return;
        }
        const char *e = getenv("NVMTL_AIRCACHE");
        if (e) { dir = @(e); return; }
        if (access(NVMTL_AIRCACHE_DIR, W_OK) == 0) { dir = @NVMTL_AIRCACHE_DIR; return; }
        NSArray *c = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
        NSString *base = c.count ? c[0] : NSTemporaryDirectory();
        dir = [base stringByAppendingPathComponent:@"nvmtl/aircache"];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        if (access(dir.fileSystemRepresentation, W_OK) != 0) {
            char ucd[PATH_MAX];
            const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, ucd, sizeof ucd);
            NSString *alt = (n > 0 && n <= sizeof ucd) ? [@(ucd) stringByAppendingPathComponent:@"nvmtl/aircache"] : nil;
            if (alt) [[NSFileManager defaultManager] createDirectoryAtPath:alt withIntermediateDirectories:YES attributes:nil error:nil];
            if (alt && access(alt.fileSystemRepresentation, W_OK) == 0) dir = alt;
            else {
                dir = [NSTemporaryDirectory() stringByAppendingPathComponent:@"nvmtl/aircache"];
                [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
            }
        }
    });
    return dir;
}
static _Atomic unsigned long gSpvHit, gSpvMiss, gSpvStored;
static _Atomic unsigned long gFcHit, gFcMiss, gFcStored;

static _Atomic unsigned long long gSpvAdded;
static _Atomic int gSpvTrimRunning;
static _Atomic int gSpvTrimArmed = 1;

typedef struct { long long use; unsigned long long size; } nvmtl_spvent;
static int nvmtl_spvent_older(const void *a, const void *b) {
    long long x = ((const nvmtl_spvent *)a)->use, y = ((const nvmtl_spvent *)b)->use;
    return (x > y) - (x < y);
}

static unsigned long long nvmtl_spvcache_rearm_bytes(void) {
    static unsigned long long rearm; static dispatch_once_t o;
    dispatch_once(&o, ^{
        rearm = 256ull * 1024 * 1024;
        const char *r = getenv("NVMTL_SPVCACHE_REARM_MB");
        if (r) rearm = strtoull(r, NULL, 10) * 1024ull * 1024;
    });
    return rearm;
}

static void nvmtl_spvcache_trim_now(const char *dirc) {
    unsigned long long cap = 2048ull * 1024 * 1024;
    const char *e = getenv("NVMTL_SPVCACHE_MAX_MB");
    if (e) { unsigned long long v = strtoull(e, NULL, 10); if (!v) { nvlog("spvcache: trim disabled by NVMTL_SPVCACHE_MAX_MB=0"); return; } cap = v * 1024ull * 1024; }
    unsigned long long pct = 80;
    { const char *t = getenv("NVMTL_SPVCACHE_TARGET_PCT");
      if (t) { unsigned long long v = strtoull(t, NULL, 10); if (v >= 10 && v <= 99) pct = v; } }
    unsigned long long target = cap / 100 * pct;

    DIR *dh = opendir(dirc);
    if (!dh) { nvlog("spvcache: trim CANNOT READ %s: %s - cache NOT bounded this process", dirc, strerror(errno)); return; }
    size_t room = 4096, n = 0; unsigned long skipped = 0;
    nvmtl_spvent *ents = malloc(room * sizeof *ents);
    unsigned long long total = 0;
    struct dirent *de; char p[PATH_MAX];
    while ((de = readdir(dh))) {
        if (de->d_name[0] == '.') continue;
        if (snprintf(p, sizeof p, "%s/%s", dirc, de->d_name) >= (int)sizeof p) { skipped++; continue; }
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) { skipped++; continue; }
        total += (unsigned long long)st.st_size;
        if (!ents) continue;
        if (n == room) {
            nvmtl_spvent *r = realloc(ents, room * 2 * sizeof *ents);
            if (!r) { free(ents); ents = NULL; continue; }
            ents = r; room *= 2;
        }
        ents[n].use = (long long)st.st_mtime; ents[n].size = (unsigned long long)st.st_size; n++;
    }
    closedir(dh);
    if (!ents) { nvlog("spvcache: trim ABANDONED - out of memory listing %s (%llu MiB counted so far)", dirc, total >> 20); return; }

    if (total <= cap) {
        nvlog("spvcache: %llu.%llu MiB in %lu files (%lu unreadable), under the %llu MiB cap - nothing trimmed",
              total >> 20, ((total & 0xFFFFFull) * 10) >> 20, (unsigned long)n, skipped, cap >> 20);
        free(ents); return;
    }
    qsort(ents, n, sizeof *ents, nvmtl_spvent_older);
    unsigned long long need = total - target;
    unsigned long long slack = need + need / 16;
    unsigned long long acc = 0; long long cutoff = ents[0].use; unsigned long plan = 0;
    for (size_t i = 0; i < n; i++) { acc += ents[i].size; cutoff = ents[i].use; plan = (unsigned long)(i + 1); if (acc >= slack) break; }
    free(ents);

    nvlog("spvcache: %llu.%llu MiB in %lu files (%lu unreadable) over the %llu MiB cap - TRIMMING oldest-use-first to %llu MiB (%llu%%): need %llu.%llu MiB, up to %lu files at last-use <= %lld",
          total >> 20, ((total & 0xFFFFFull) * 10) >> 20, (unsigned long)n, skipped, cap >> 20,
          target >> 20, pct, need >> 20, ((need & 0xFFFFFull) * 10) >> 20, plan, cutoff);

    dh = opendir(dirc);
    if (!dh) { nvlog("spvcache: trim ABANDONED before unlinking - reopen %s: %s - NOTHING was deleted", dirc, strerror(errno)); return; }
    unsigned long long freed = 0; unsigned long gone = 0, failed = 0; int last = 0;
    while ((de = readdir(dh))) {
        if (freed >= need) break;
        if (de->d_name[0] == '.') continue;
        if (snprintf(p, sizeof p, "%s/%s", dirc, de->d_name) >= (int)sizeof p) continue;
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if ((long long)st.st_mtime > cutoff) continue;
        if (unlink(p) == 0) { freed += (unsigned long long)st.st_size; gone++; }
        else { failed++; last = errno; }
    }
    closedir(dh);
    unsigned long long remain = total > freed ? total - freed : 0;
    nvlog("spvcache: trimmed %lu files / %llu.%llu MiB of %llu.%llu MiB needed, %lu unlinks failed (%s); %llu.%llu MiB of the walked set remain against a %llu MiB target%s",
          gone, freed >> 20, ((freed & 0xFFFFFull) * 10) >> 20,
          need >> 20, ((need & 0xFFFFFull) * 10) >> 20,
          failed, failed ? strerror(last) : "none",
          remain >> 20, ((remain & 0xFFFFFull) * 10) >> 20, target >> 20,
          freed >= need ? "" : " - SHORT, TARGET NOT REACHED");
}

static void nvmtl_spvcache_trim_async(NSString *dir) {
    unsigned long long rearm = nvmtl_spvcache_rearm_bytes();
    if (!atomic_load_explicit(&gSpvTrimArmed, memory_order_relaxed) &&
        (rearm == 0 || atomic_load_explicit(&gSpvAdded, memory_order_relaxed) < rearm)) return;
    if (atomic_exchange(&gSpvTrimRunning, 1)) return;
    atomic_store(&gSpvTrimArmed, 0);
    atomic_store(&gSpvAdded, 0);
    NSString *dirCopy = [dir copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
      locale_t nvPrevLocale = uselocale(LC_C_LOCALE);
      @try {
        char dirc[PATH_MAX];
        if ([dirCopy getFileSystemRepresentation:dirc maxLength:sizeof dirc]) nvmtl_spvcache_trim_now(dirc);
        else nvlog("spvcache: trim ABANDONED - no fs representation for the cache directory");
      } @catch (NSException *x) {
        nvlog("spvcache: trim ABANDONED for this process - %s: %s (patch_fsrep.py)",
              x.name.UTF8String ?: "?", x.reason.UTF8String ?: "?");
      }
      atomic_store(&gSpvTrimRunning, 0);
      uselocale(nvPrevLocale);
    });
}

// The SPIR-V cache folder is chosen once, by creating it and writing to it. Sandboxed agents (iconservicesagent) could
// not create the folder beside their AIR cache; every store failed with "folder doesn't exist" and every launch
// translated its shaders again. The process's own temporary folder is always writable inside its sandbox.
static BOOL nvmtl_dir_writable(NSString *d) {
    if (!d || ![[NSFileManager defaultManager] createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:nil]) return NO;
    NSString *probe = [d stringByAppendingPathComponent:[NSString stringWithFormat:@".probe-%d", getpid()]];
    const BOOL ok = [[NSData data] writeToFile:probe options:0 error:nil];
    if (ok) unlink(probe.fileSystemRepresentation);
    return ok;
}
static NSString *nvmtl_spvcache_dir(void) {
    static NSString *dir; static dispatch_once_t once;
    dispatch_once(&once, ^{
        // #105 N6.3: under bigsurf_shader_compiler=nir no SPIR-V cache (spvcache, fc1, refl1, al2, lk*, the store's
        // spvcache) is read or written; every path built from this folder is nil.
        if (nvmtl_shader_route() == NVMTL_ROUTE_NIR) { nvlog("spvcache: not used under bigsurf_shader_compiler=nir"); return; }
        NSString *beside = [[nvmtl_aircache_dir() stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"spvcache"];
        if (bs_login_begin) { dir = beside; return; }
        NSString *tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:@"nvmtl/spvcache"];
        if (nvmtl_dir_writable(beside)) dir = beside;
        else if (nvmtl_dir_writable(tmp)) { dir = tmp; nvlog("spvcache: %s is not writable here - caching in %s", beside.UTF8String, tmp.UTF8String); }
        else nvlog("spvcache: no writable folder in this process (%s, %s) - translated shaders are not cached", beside.UTF8String, tmp.UTF8String);
    });
    return dir;
}
static NSString *nvmtl_spvcache_path_digest(const unsigned char h[CC_SHA256_DIGEST_LENGTH], NSString *stage) {
    NSString *d = nvmtl_spvcache_dir();
    if (!d) return nil;
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    nvmtl_spvcache_trim_async(d);
    return [d stringByAppendingPathComponent:[NSString stringWithFormat:@"%s.%@.%s.c3.spv", hex, stage, gXlateTag]];
}
static NSString *nvmtl_spvcache_path(NSData *air, NSString *stage) {
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(air.bytes, (CC_LONG)air.length, h);
    return nvmtl_spvcache_path_digest(h, stage);
}

/* The cache key of an AIR module with a short tail (function constants, sampler states ...) is SHA-256(size || air || tail).
 * The module is megabytes of text and the tail a few hundred bytes. VideoToolbox's Metal scaler makes its function again
 * on every transfer, so the same module was converted to UTF-8 and hashed three times per dispatch (function, reflection,
 * variant). Hash the module once, keep the hash state on the NSString that holds it, and finish each key from that state:
 * the digests, and so the file names, are the ones the one-shot hash gave. */
@interface BigSurfMTLAirDigest : NSObject { @public CC_SHA256_CTX _ctx; }
@end
@implementation BigSurfMTLAirDigest
@end
static const void *NVMTL_AIRDIGEST_KEY = &NVMTL_AIRDIGEST_KEY;
static BigSurfMTLAirDigest *nvmtl_air_state(NSString *ll) {
    if (!ll) return nil;
    // Keep the state only on long strings that cannot change (nvmtl_air_memo.h).
    const BOOL cacheable = nvmtl_air_keepable(ll);
    BigSurfMTLAirDigest *d = cacheable ? objc_getAssociatedObject(ll, NVMTL_AIRDIGEST_KEY) : nil;
    if (d) return d;
    NSData *air = [ll dataUsingEncoding:NSUTF8StringEncoding];
    if (!air) return nil;
    d = [BigSurfMTLAirDigest new];
    uint64_t size = air.length;
    CC_SHA256_Init(&d->_ctx);
    CC_SHA256_Update(&d->_ctx, &size, sizeof size);
    for (NSUInteger off = 0; off < air.length; off += 1u << 30)
        CC_SHA256_Update(&d->_ctx, (const char *)air.bytes + off, (CC_LONG)MIN((NSUInteger)1u << 30, air.length - off));
    if (cacheable) objc_setAssociatedObject(ll, NVMTL_AIRDIGEST_KEY, d, OBJC_ASSOCIATION_RETAIN);
    return d;
}
static NSString *nvmtl_spvcache_path_air(BigSurfMTLAirDigest *ad, NSData *tail, NSString *stage) {
    CC_SHA256_CTX c = ad->_ctx;
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Update(&c, tail.bytes, (CC_LONG)tail.length);
    CC_SHA256_Final(h, &c);
    return nvmtl_spvcache_path_digest(h, stage);
}
/* Cache-file contents kept in memory, by file name. The name is the content digest plus the translator tag, so an entry is the
 * answer for that exact input and translator; it is dropped by NSCache under memory pressure. */
static BOOL nvmtl_is_spirv(NSData *d) {
    uint32_t magic = 0;
    if (d.length < 20 || d.length % 4) return NO;
    memcpy(&magic, d.bytes, 4);
    return magic == 0x07230203;
}
static NSCache *nvmtl_memo(void) {
    static NSCache *c; static dispatch_once_t once;
    dispatch_once(&once, ^{ c = [NSCache new]; c.totalCostLimit = 96u << 20; c.countLimit = 256; });
    return c;
}

// First 8 bytes of the digest a cache file name starts with (zeros without a name), for the compile trace.
static const uint8_t *nvmtl_key8(NSString *path, uint8_t key[8]) {
    memset(key, 0, 8);
    if (!path) return key;
    NSUInteger at = [path rangeOfString:@"/" options:NSBackwardsSearch].location;
    at = at == NSNotFound ? 0 : at + 1;
    for (unsigned i = 0; i < 16 && at + i < path.length; ++i) {
        const unichar c = [path characterAtIndex:at + i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) break;
        key[i / 2] |= (uint8_t)(i & 1 ? v : v << 4);
    }
    return key;
}
static uint64_t nvmtl_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
// Shared read-only store (NVMTL_SHADER_STORE overrides the root; empty turns it off). Processes never write it.
static const char *nvmtl_store_root(void) {
    if (bs_login_begin) return NULL;
    static char root[PATH_MAX]; static dispatch_once_t once;
    dispatch_once(&once, ^{ const char *e = getenv("NVMTL_SHADER_STORE"); snprintf(root, sizeof root, "%s", e ? e : NVMTL_SHADER_STORE); });
    return root[0] ? root : NULL;
}
static _Atomic unsigned long gStoreHit;
// A cache file: the process's own first, then the store's file of the same name in <store>/<layer>.
// *source: 1 own, 2 store, 0 miss. A store hit is live: a file the filler publishes is found at the next lookup.
static NSData *nvmtl_cache_read(NSString *path, const char *layer, nvmtl_store_accept_fn accept, int *source) {
    int src = 0; void *bytes = NULL; size_t n = 0;
    if (path) {
        const char *root = nvmtl_store_root(); char dir[PATH_MAX];
        if (root) snprintf(dir, sizeof dir, "%s/%s", root, layer);
        src = nvmtl_cache_io_lookup(path.fileSystemRepresentation, root ? dir : NULL, accept, &bytes, &n);
    }
    if (source) *source = src;
    if (!src) return nil;
    if (src == 2) {
        const unsigned long h = atomic_fetch_add(&gStoreHit, 1) + 1;
        if (!(h & (h - 1))) nvlog("shader store: hit %lu (%s/%s)", h, layer, path.lastPathComponent.UTF8String);
    }
    return [NSData dataWithBytesNoCopy:bytes length:n freeWhenDone:YES];
}
static BOOL nvmtl_air_unroll_wanted(NSData *air);
static NSString *nvmtl_aircache_path(NSData *air) {
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(air.bytes, (CC_LONG)air.length, h);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    return [[nvmtl_aircache_dir() stringByAppendingPathComponent:@(hex)] stringByAppendingPathExtension:
            nvmtl_air_unroll_wanted(air) ? @"u2.ll" : @"ll"];
}

static void *(*nvLLVMContextCreate)(void);
static void (*nvLLVMContextDispose)(void *);
static void (*nvLLVMContextSetDiagnosticHandler)(void *, void (*)(void *, void *), void *);
static void *(*nvLLVMCreateMemoryBufferWithMemoryRangeCopy)(const char *, size_t, const char *);
static void (*nvLLVMDisposeMemoryBuffer)(void *);
static int (*nvLLVMParseBitcodeInContext2)(void *, void *, void **);
static char *(*nvLLVMPrintModuleToString)(void *);
static void (*nvLLVMDisposeModule)(void *);
static void (*nvLLVMDisposeMessage)(char *);
static char *(*nvLLVMGetDiagInfoDescription)(void *);
static void *(*nvLLVMRunPasses)(void *, const char *, void *, void *);
static void *(*nvLLVMCreatePassBuilderOptions)(void);
static void (*nvLLVMDisposePassBuilderOptions)(void *);
static char *(*nvLLVMGetErrorMessage)(void *);
static void (*nvLLVMDisposeErrorMessage)(char *);
struct nvmtl_llvm_walk {
    void *(*GetFirstGlobal)(void *); void *(*GetNextGlobal)(void *); void *(*GlobalGetValueType)(void *);
    void *(*GetFirstUse)(void *); void *(*GetNextUse)(void *); void *(*GetUser)(void *);
    void *(*IsAConstantExpr)(void *); int (*GetConstOpcode)(void *); void *(*GetGEPSourceElementType)(void *);
    int (*GetNumOperands)(void *); void *(*GetOperand)(void *, unsigned); void *(*IsAConstantInt)(void *);
    long long (*ConstIntGetSExtValue)(void *); int (*GetTypeKind)(void *); unsigned (*GetIntTypeWidth)(void *);
    void *(*GetElementType)(void *); unsigned long long (*GetArrayLength2)(void *); void *(*GetModuleContext)(void *);
    void *(*Int64TypeInContext)(void *); void *(*ConstInt)(void *, unsigned long long, int);
    void *(*ConstInBoundsGEP2)(void *, void *, void **, unsigned); void (*ReplaceAllUsesWith)(void *, void *);
};
typedef struct nvmtl_llvm_walk nvmtl_llvm_walk;
#define NVMTL_LLVM_WALK_NAMES "LLVMGetFirstGlobal", "LLVMGetNextGlobal", "LLVMGlobalGetValueType", "LLVMGetFirstUse", \
    "LLVMGetNextUse", "LLVMGetUser", "LLVMIsAConstantExpr", "LLVMGetConstOpcode", "LLVMGetGEPSourceElementType", \
    "LLVMGetNumOperands", "LLVMGetOperand", "LLVMIsAConstantInt", "LLVMConstIntGetSExtValue", "LLVMGetTypeKind", \
    "LLVMGetIntTypeWidth", "LLVMGetElementType", "LLVMGetArrayLength2", "LLVMGetModuleContext", "LLVMInt64TypeInContext", \
    "LLVMConstInt", "LLVMConstInBoundsGEP2", "LLVMReplaceAllUsesWith"
static int nvmtl_scalar_bytes(const nvmtl_llvm_walk *w, void *t) {
    switch (w->GetTypeKind(t)) {
    case 1: case 18: return 2; case 2: return 4; case 3: return 8;
    case 8: { unsigned b = w->GetIntTypeWidth(t); return (b == 8 || b == 16 || b == 32 || b == 64) ? (int)(b / 8) : 0; }
    default: return 0;
    }
}
static int nvmtl_retype_byte_geps(const nvmtl_llvm_walk *w, void *module) {
    void *i64 = w->Int64TypeInContext(w->GetModuleContext(module)); int n = 0;
    for (void *g = w->GetFirstGlobal(module); g; g = w->GetNextGlobal(g)) {
        void *vt = w->GlobalGetValueType(g);
        if (w->GetTypeKind(vt) != 11) continue;
        void *et = w->GetElementType(vt); int sz = nvmtl_scalar_bytes(w, et);
        if (sz <= 1) continue;
        unsigned long long len = w->GetArrayLength2(vt);
        void *hits[256]; void *repl[256]; int nh = 0;
        for (void *u = w->GetFirstUse(g); u && nh < 256; u = w->GetNextUse(u)) {
            void *ce = w->GetUser(u);
            if (!w->IsAConstantExpr(ce) || w->GetConstOpcode(ce) != 29 ) continue;
            if (w->GetNumOperands(ce) != 2 || w->GetOperand(ce, 0) != g) continue;
            void *src = w->GetGEPSourceElementType(ce);
            if (w->GetTypeKind(src) != 8 || w->GetIntTypeWidth(src) != 8) continue;
            void *ix = w->GetOperand(ce, 1); if (!w->IsAConstantInt(ix)) continue;
            long long b = w->ConstIntGetSExtValue(ix);
            if (b < 0 || b % sz || (unsigned long long)(b / sz) > len) continue;
            void *idx[2] = { w->ConstInt(i64, 0, 0), w->ConstInt(i64, (unsigned long long)(b / sz), 0) };
            hits[nh] = ce; repl[nh] = w->ConstInBoundsGEP2(vt, g, idx, 2); nh++;
        }
        for (int k = 0; k < nh; k++) if (repl[k] && repl[k] != hits[k]) { w->ReplaceAllUsesWith(hits[k], repl[k]); n++; }
    }
    return n;
}
static int nvmtl_llvm_walk_load(nvmtl_llvm_walk *w, void *library) {
    static const char *names[] = { NVMTL_LLVM_WALK_NAMES }; void **slot = (void **)w;
    for (unsigned k = 0; k < sizeof names / sizeof *names; k++) if (!(slot[k] = dlsym(library, names[k]))) return 0;
    return 1;
}
static nvmtl_llvm_walk gLLVMWalk;

static void nvmtl_llvm_diagnostic(void *diagnostic, void *context) {
    (void)context;
    char *message = nvLLVMGetDiagInfoDescription(diagnostic);
    if (message) { nvlog("library: bitcode reader: %s", message); nvLLVMDisposeMessage(message); }
}
static BOOL nvmtl_bitcode_reader_ready(void) {
    static dispatch_once_t once; static BOOL ready;
    dispatch_once(&once, ^{
        // 25G241's GPUCompiler image lives in the OS dyld cache; the extraction is not a standalone dylib.
        const char *path = "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib";
        void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!library) { nvlog("library: system bitcode reader unavailable: %s", dlerror()); return; }
#define NV_LLVM_LOAD(name) do { nv##name = (void *)dlsym(library, #name); if (!nv##name) { nvlog("library: bitcode reader missing " #name); return; } } while (0)
        NV_LLVM_LOAD(LLVMContextCreate);
        NV_LLVM_LOAD(LLVMContextDispose);
        NV_LLVM_LOAD(LLVMContextSetDiagnosticHandler);
        NV_LLVM_LOAD(LLVMCreateMemoryBufferWithMemoryRangeCopy);
        NV_LLVM_LOAD(LLVMDisposeMemoryBuffer);
        NV_LLVM_LOAD(LLVMParseBitcodeInContext2);
        NV_LLVM_LOAD(LLVMPrintModuleToString);
        NV_LLVM_LOAD(LLVMDisposeModule);
        NV_LLVM_LOAD(LLVMDisposeMessage);
        NV_LLVM_LOAD(LLVMGetDiagInfoDescription);
#undef NV_LLVM_LOAD
        nvLLVMRunPasses = dlsym(library, "LLVMRunPasses"); nvLLVMCreatePassBuilderOptions = dlsym(library, "LLVMCreatePassBuilderOptions");
        nvLLVMDisposePassBuilderOptions = dlsym(library, "LLVMDisposePassBuilderOptions");
        nvLLVMGetErrorMessage = dlsym(library, "LLVMGetErrorMessage"); nvLLVMDisposeErrorMessage = dlsym(library, "LLVMDisposeErrorMessage");
        if (!nvLLVMRunPasses || !nvLLVMCreatePassBuilderOptions || !nvLLVMDisposePassBuilderOptions || !nvLLVMGetErrorMessage || !nvLLVMDisposeErrorMessage) {
            nvLLVMRunPasses = NULL; nvlog("library: air unroll unavailable - libLLVM lacks the pass-builder API"); }
        if (nvLLVMRunPasses && !nvmtl_llvm_walk_load(&gLLVMWalk, library)) {
            nvLLVMRunPasses = NULL; nvlog("library: air unroll unavailable - libLLVM lacks the IR-walk API the byte-GEP retype needs"); }
        ready = YES;
        nvlog("library: in-memory bitcode reader ready");
    });
    return ready;
}
#define NVMTL_AIR_UNROLL_PIPELINE "function(sroa,loop(loop-rotate),indvars,loop-unroll<O3>,sroa,simplifycfg,early-cse)"
static BOOL nvmtl_air_unroll_wanted(NSData *air) {
    static int off = -1; if (off < 0) off = getenv("NVMTL_NO_AIR_UNROLL") != NULL;
    static const char needle[] = "air.simdgroup_matrix_8x8";
    return !off && air.length && memmem(air.bytes, air.length, needle, sizeof needle - 1) != NULL;
}
static NSString *nvmtl_air_in_memory(NSData *air) {
    if (!nvmtl_bitcode_reader_ready()) return nil;
    void *context = nvLLVMContextCreate();
    if (!context) return nil;
    nvLLVMContextSetDiagnosticHandler(context, nvmtl_llvm_diagnostic, NULL);
    void *buffer = nvLLVMCreateMemoryBufferWithMemoryRangeCopy(air.bytes, air.length, "nvmtl-air");
    void *module = NULL; NSString *result = nil;
    if (buffer && !nvLLVMParseBitcodeInContext2(context, buffer, &module) && module) {
        if (nvLLVMRunPasses && nvmtl_air_unroll_wanted(air)) {
            void *opts = nvLLVMCreatePassBuilderOptions();
            void *err = nvLLVMRunPasses(module, NVMTL_AIR_UNROLL_PIPELINE, NULL, opts);
            nvLLVMDisposePassBuilderOptions(opts);
            if (err) { char *m = nvLLVMGetErrorMessage(err); nvlog("library: air unroll FAILED (%s) - translating as decoded", m ? m : "?"); if (m) nvLLVMDisposeErrorMessage(m); }
            else { int rt = nvmtl_retype_byte_geps(&gLLVMWalk, module);
                   nvlog("library: air unroll: simdgroup_matrix module (%lu bytes) unrolled + sroa, %d byte GEPs retyped", (unsigned long)air.length, rt); }
        }
        char *text = nvLLVMPrintModuleToString(module);
        if (text) { result = [NSString stringWithUTF8String:text]; nvLLVMDisposeMessage(text); }
    }
    if (module) nvLLVMDisposeModule(module);
    if (buffer) nvLLVMDisposeMemoryBuffer(buffer);
    nvLLVMContextDispose(context);
    return result;
}

static NSString *nvmtl_air_to_text(NSData *air) {
    const uint64_t t0 = nvmtl_now_ns(); const uint64_t c0 = NVMTL_CPU_NS(); uint8_t key[8];
    NSString *cache = nvmtl_aircache_path(air);
    int src = 0; NSData *bytes = nvmtl_cache_read(cache, "aircache", nvmtl_store_accept_any, &src);
    NSString *hit = bytes ? [[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding] : nil;
    if (hit.length) { gAirHit++; bs_trace_compile(NVMTL_CL_AIR, src, nvmtl_now_ns() - t0, nvmtl_key8(cache, key), c0); return hit; }
    gAirMiss++;
    NSString *memoryIR = nvmtl_air_in_memory(air);
    NSData *ir = cache && memoryIR.length ? [memoryIR dataUsingEncoding:NSUTF8StringEncoding] : nil;
    if (ir) { nvmtl_cache_io_write(cache.fileSystemRepresentation, ir.bytes, ir.length); gAirStored++; }
    bs_trace_compile(NVMTL_CL_AIR, 0, nvmtl_now_ns() - t0, nvmtl_key8(cache, key), c0);
    return memoryIR.length ? memoryIR : nil;
}

static BOOL nvmtl_entry_of(NSString *ll, NSString **name, NSString **stage) {
    for (NSString *s in @[ @"vertex", @"fragment", @"kernel", @"mesh", @"object" ]) {
        NSString *key = [NSString stringWithFormat:@"!air.%@ = !{!", s];
        NSRange k = [ll rangeOfString:key];
        if (k.location == NSNotFound) continue;
        NSRange rest = NSMakeRange(NSMaxRange(k), ll.length - NSMaxRange(k));
        NSRange end = [ll rangeOfString:@"}" options:0 range:rest];
        if (end.location == NSNotFound) continue;
        NSString *node = [ll substringWithRange:NSMakeRange(rest.location, end.location - rest.location)];
        NSRange nc = [node rangeOfString:@","];
        if (nc.location != NSNotFound) node = [node substringToIndex:nc.location];
        NSString *decl = [NSString stringWithFormat:@"\n!%@ = !{", node];
        NSRange d = [ll rangeOfString:decl];
        if (d.location == NSNotFound) continue;
        NSRange nl = [ll rangeOfString:@"\n" options:0 range:NSMakeRange(NSMaxRange(d), ll.length - NSMaxRange(d))];
        const NSUInteger stop = (nl.location == NSNotFound) ? ll.length : nl.location;
        NSRange dr = NSMakeRange(NSMaxRange(d), stop - NSMaxRange(d));
        NSRange at = [ll rangeOfString:@"@" options:0 range:dr];
        if (at.location == NSNotFound) continue;
        NSRange after = NSMakeRange(NSMaxRange(at), stop - NSMaxRange(at));
        NSRange comma = [ll rangeOfString:@"," options:0 range:after];
        NSRange brace = [ll rangeOfString:@"}" options:0 range:after];
        NSUInteger nameEnd = stop;
        if (comma.location != NSNotFound) nameEnd = MIN(nameEnd, comma.location);
        if (brace.location != NSNotFound) nameEnd = MIN(nameEnd, brace.location);
        if (nameEnd <= after.location) continue;
        *name = [ll substringWithRange:NSMakeRange(after.location, nameEnd - after.location)];
        if ((*name).length >= 2 && [*name hasPrefix:@"\""] && [*name hasSuffix:@"\""])
            *name = [*name substringWithRange:NSMakeRange(1, (*name).length - 2)];
        *stage = s;
        return YES;
    }
    return NO;
}

static NSArray<NSString *> *nvmtl_visible_of(NSString *ll)
{
    NSMutableDictionary<NSString *, NSString *> *node = [NSMutableDictionary new];
    NSMutableSet<NSString *> *defined = [NSMutableSet new];
    NSMutableArray<NSString *> *ids = [NSMutableArray new];
    [ll enumerateLinesUsingBlock:^(NSString *line, BOOL *stop) {
        if ([line hasPrefix:@"define"]) {
            NSRange at = [line rangeOfString:@"@"];
            if (at.location == NSNotFound) return;
            NSUInteger s = at.location + 1, e;
            BOOL q = (s < line.length && [line characterAtIndex:s] == '"');
            if (q) s++;
            for (e = s; e < line.length; e++) { unichar c = [line characterAtIndex:e];
                if (q ? (c == '"') : (c == '(')) break; }
            if (e > s) [defined addObject:[line substringWithRange:NSMakeRange(s, e - s)]];
            return;
        }
        if (![line hasPrefix:@"!"]) return;
        if ([line hasPrefix:@"!air.visible = "] || [line hasPrefix:@"!air.ci = "] || [line hasPrefix:@"!air.intersection = "]) {
            NSRange eq = [line rangeOfString:@"="];
            for (NSString *tok in [[line substringFromIndex:eq.location] componentsSeparatedByString:@"!"]) {
                NSUInteger d = 0;
                while (d < tok.length) { unichar c = [tok characterAtIndex:d]; if (c < '0' || c > '9') break; d++; }
                if (d) [ids addObject:[tok substringToIndex:d]];
            }
            return;
        }
        NSRange eq = [line rangeOfString:@" = !{"];
        if (eq.location == NSNotFound || eq.location < 2) return;
        NSString *idn = [line substringWithRange:NSMakeRange(1, eq.location - 1)];
        NSRange at = [line rangeOfString:@"@" options:0 range:NSMakeRange(eq.location, line.length - eq.location)];
        if (at.location == NSNotFound) return;
        NSUInteger s = at.location + 1, e;
        BOOL q = (s < line.length && [line characterAtIndex:s] == '"');
        if (q) s++;
        for (e = s; e < line.length; e++) { unichar c = [line characterAtIndex:e];
            if (q ? (c == '"') : (c == ',' || c == ')' || c == '}' || c == ' ')) break; }
        if (e > s) node[idn] = [line substringWithRange:NSMakeRange(s, e - s)];
    }];
    NSMutableArray<NSString *> *out = [NSMutableArray new];
    for (NSString *i in ids) { NSString *nm = node[i]; if (nm && [defined containsObject:nm]) [out addObject:nm]; }
    return out;
}

static NSString *nvmtl_sym_at(NSString *line)
{
    NSRange at = [line rangeOfString:@"@"];
    if (at.location == NSNotFound) return nil;
    NSUInteger i = at.location + 1, n = line.length;
    if (i < n && [line characterAtIndex:i] == '"') {
        NSRange q = [line rangeOfString:@"\"" options:0 range:NSMakeRange(i + 1, n - i - 1)];
        if (q.location == NSNotFound) return nil;
        return [line substringWithRange:NSMakeRange(i + 1, q.location - i - 1)];
    }
    NSUInteger j = i;
    while (j < n) {
        unichar c = [line characterAtIndex:j];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '.' || c == '$')) break;
        j++;
    }
    return j > i ? [line substringWithRange:NSMakeRange(i, j - i)] : nil;
}

static NSArray<NSString *> *nvmtl_exported_defs(NSString *ll)
{
    NSMutableArray<NSString *> *out = [NSMutableArray new];
    [ll enumerateLinesUsingBlock:^(NSString *line, BOOL *stop) {
        if (![line hasPrefix:@"define "]) return;
        NSRange at = [line rangeOfString:@"@"];
        if (at.location == NSNotFound) return;
        NSString *head = [line substringToIndex:at.location];
        for (NSString *k in @[@" internal ", @" private ", @" hidden ", @" available_externally "])
            if ([head rangeOfString:k].location != NSNotFound) return;
        NSString *s = nvmtl_sym_at(line);
        if (s.length && ![s hasPrefix:@"air."] && ![s hasPrefix:@"llvm."]) [out addObject:s];
    }];
    return out;
}

NSArray<NSString *> *nvmtl_externs_uncached(NSDictionary<NSString *, NSString *> *airs)
{
    if (!airs.count) return @[];
    NSMutableSet<NSString *> *declared = [NSMutableSet new], *defined = [NSMutableSet new];
    NSMutableSet *seen = [NSMutableSet new];
    for (NSString *fn in airs) {
        NSString *ll = airs[fn];
        if (!ll) continue;
        NSValue *key = [NSValue valueWithPointer:(__bridge const void *)ll];
        if ([seen containsObject:key]) continue;
        [seen addObject:key];
        [ll enumerateLinesUsingBlock:^(NSString *line, BOOL *stop) {
            BOOL isDecl = [line hasPrefix:@"declare"];
            if (!isDecl && ![line hasPrefix:@"define"]) return;
            NSString *sym = nvmtl_sym_at(line);
            if (!sym.length || [sym hasPrefix:@"air."] || [sym hasPrefix:@"llvm."]) return;
            [(isDecl ? declared : defined) addObject:sym];
        }];
    }
    [declared minusSet:defined];
    return declared.allObjects;
}

NSSet<NSString *> *nvmtl_mtlb_extern_names_uncached(NSData *raw)
{
    NSMutableSet<NSString *> *out = [NSMutableSet new];
    const uint8_t *b = raw.bytes; NSUInteger n = raw.length;
    if (n < 0x28 || memcmp(b, "MTLB", 4) != 0) return out;
    uint64_t off = 0; memcpy(&off, b + 0x18, 8);
    if (off + 4 > n) return out;
    uint32_t count = 0; memcpy(&count, b + off, 4);
    NSUInteger pos = (NSUInteger)off + 4;
    for (uint32_t k = 0; k < count && pos + 4 <= n; k++) {
        uint32_t size = 0; memcpy(&size, b + pos, 4);
        if (size < 4 || pos + size > n) { nvlog("mtlb: function list entry %u runs past the container - stopping", k); break; }
        NSUInteger q = pos + 4, end = pos + size; NSString *name = nil; int type = -1;
        while (q + 4 <= end) {
            const uint8_t *tag = b + q; q += 4;
            if (!memcmp(tag, "ENDT", 4)) break;
            if (q + 2 > end) break;
            uint16_t len = 0; memcpy(&len, b + q, 2); q += 2;
            if (q + len > end) break;
            if (!memcmp(tag, "NAME", 4) && len) name = [[NSString alloc] initWithBytes:b + q length:strnlen((const char *)b + q, len) encoding:NSUTF8StringEncoding];
            else if (!memcmp(tag, "TYPE", 4) && len) type = b[q];
            q += len;
        }
        if (type == 5 && name.length) [out addObject:name];
        pos = end;
    }
    return out;
}
NSSet<NSString *> *nvmtl_mtlb_extern_names(NSData *raw) {
    if (!raw.length) return [NSSet set];
    static char key;
    @synchronized (raw) {
        NSSet *hit = objc_getAssociatedObject(raw, &key); if (hit) return hit;
        NSSet *r = [nvmtl_mtlb_extern_names_uncached(raw) copy];
        objc_setAssociatedObject(raw, &key, r, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return r;
    }
}

static char gExternsKey;
NSArray<NSString *> *nvmtl_externs_of_airs(NSDictionary<NSString *, NSString *> *airs) {
    if(!airs.count)return @[];
    if([airs isKindOfClass:NSMutableDictionary.class])return nvmtl_externs_uncached(airs);
    @synchronized(airs) {
        NSArray *hit=objc_getAssociatedObject(airs,&gExternsKey);if(hit)return hit;
        NSArray *result=nvmtl_externs_uncached(airs);
        objc_setAssociatedObject(airs,&gExternsKey,result,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return result;
    }
}

// *stored: the entry was translated and written to the process's SPIR-V cache (neither its own file nor the store's).
static NSData *nvmtl_compile_entry(NSData *air, NSString *ll, NSString *stage, NSString *name, BOOL *stored, NSString **error) {
    if (stored) *stored = NO;
    if (!air || !ll || !stage || !nvmtl_xlate_ready()) { if(error)*error=@"missing entry or translator"; return nil; }
    if (air.length >= 20 && *(const uint32_t *)air.bytes == 0x07230203u) return air;
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); const uint64_t c0 = NVMTL_CPU_NS();
        NSString *spvp = nvmtl_spvcache_path(air, stage);
        int hit = 0;
        NSData *spvData = getenv("NVMTL_SPVCACHE_OFF") ? nil : nvmtl_cache_read(spvp, "spvcache", nvmtl_store_accept_spirv, &hit);
        uint8_t *spv = NULL; size_t spvn = 0; char err[512] = { 0 };
        if (hit) { gSpvHit++; nvmtl_touch_file(spvp.fileSystemRepresentation); }
        else {
            gSpvMiss++;
            if (xlate(ll.UTF8String, stage.UTF8String, &spv, &spvn, err, sizeof err) != 0) {
                nvlog("library: translate %s (%s) FAILED: %s", name.UTF8String, stage.UTF8String, err); if (error) *error = @(err); return nil;
            }
            spvData = [NSData dataWithBytes:spv length:spvn];
            if (spvp) {   // a failed store is logged by nvmtl_cache_io
                nvmtl_cache_io_write(spvp.fileSystemRepresentation, spvData.bytes, spvData.length);
                if (stored) *stored = YES;
                gSpvStored++;
                atomic_fetch_add_explicit(&gSpvAdded, (unsigned long long)spvData.length, memory_order_relaxed);
            }
        }
        if (spv && xlate_free) xlate_free(spv, spvn);
        { uint8_t key[8]; bs_trace_compile(NVMTL_CL_SPV, hit, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(spvp, key), c0); }
        { double ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6;
          nvtrace("XLATE %s %s %zu B %.1f ms %s", name.UTF8String, stage.UTF8String, (size_t)spvData.length, ms, hit ? "hit" : "miss"); }
        nvlog("library: %s (%s) -> %zu bytes of SPIR-V (%s)", name.UTF8String, stage.UTF8String, (size_t)spvData.length, hit ? "cache hit" : "translated");
        if (getenv("NVMTL_REFLECT") && xlate_refl) {
            uint8_t *j = NULL; size_t jn = 0; char je[512] = { 0 };
            if (xlate_refl(ll.UTF8String, stage.UTF8String, &j, &jn, je, sizeof je) == 0) {
                NSString *js = [[NSString alloc] initWithBytes:j length:jn encoding:NSUTF8StringEncoding];
                NSRange ab = [js rangeOfString:@"argument_buffer_fields"];
                if (ab.location != NSNotFound) {
                    NSUInteger end = MIN(js.length, ab.location + 400);
                    nvlog("reflect %s: %s", name.UTF8String, [[js substringWithRange:NSMakeRange(ab.location, end - ab.location)] UTF8String]);
                } else nvlog("reflect %s: no argument_buffer_fields in %zu bytes of reflection", name.UTF8String, jn);
                if (xlate_free) xlate_free(j, jn);
            } else nvlog("reflect %s FAILED: %s", name.UTF8String, je);
        }
    nvlog("library entry: spvcache %lu hit, %lu miss, %lu stored", gSpvHit, gSpvMiss, gSpvStored);
    return spvData;
}
NSData *nvmtl_compile_library_entry(NSData *air, NSString *ll, NSString *stage, NSString *name, NSString **error) {
    return nvmtl_compile_entry(air, ll, stage, name, NULL, error);
}

// #105 N4: the bitcode of a library's visible functions (they have AIR text in _airs, no _fns entry), kept on the
// library's _airs for the NIR route's link (nvmtl_route_link_stage).
static char gVisibleBitcodeKey;
static void nvmtl_note_visible_bitcode(NSDictionary *airs, NSDictionary *vbc)
{
    if (airs && vbc.count) objc_setAssociatedObject(airs, &gVisibleBitcodeKey, [vbc copy], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
NSData *nvmtl_library_bitcode(id l, NSString *name)
{
    BigSurfMTLLibrary *lib = [l isKindOfClass:[BigSurfMTLLibrary class]] ? l : nil;
    if (!lib || !name) return nil;
    NSData *b = lib->_fns[name];
    if (b) return b;
    NSDictionary *v = lib->_airs ? objc_getAssociatedObject(lib->_airs, &gVisibleBitcodeKey) : nil;
    return [v[name] isKindOfClass:[NSData class]] ? v[name] : nil;
}
NSDictionary<NSString *, NSData *> *nvmtl_index_metallib_uncached(NSData *lib, NSDictionary **stageOut, NSDictionary **airOut, NSMutableArray *rec)
{
    if (stageOut) *stageOut = nil;
    if (airOut) *airOut = nil;
    if (!nvmtl_xlate_ready()) return nil;
    NSMutableDictionary<NSString *, NSData *> *out = [NSMutableDictionary dictionary];
    NSMutableDictionary *stages = [NSMutableDictionary new], *airs = [NSMutableDictionary new], *vbc = [NSMutableDictionary new];
    const uint8_t *b = lib.bytes; NSUInteger n = lib.length, found = 0, visible = 0;
    for (NSUInteger i = 0; i + 20 <= n; i++) {
        if (!(b[i] == 0xde && b[i+1] == 0xc0 && b[i+2] == 0x17 && b[i+3] == 0x0b)) continue;
        uint32_t off = 0, size = 0;
        memcpy(&off, b + i + 8, 4); memcpy(&size, b + i + 12, 4);
        if ((NSUInteger)off + size == 0 || i + off + size > n) continue;
        found++;
        NSData *air = [NSData dataWithBytes:b + i length:off + size];
        NSString *ll = nvmtl_air_to_text(air);
        if (!ll) continue;
        NSString *name = nil, *stage = nil;
        if (!nvmtl_entry_of(ll, &name, &stage)) {
            NSArray<NSString *> *vis = nvmtl_visible_of(ll);
            for (NSString *v in vis) { airs[v] = ll; stages[v] = @"visible"; vbc[v] = air; }
            if (vis.count) [rec addObject:@[@(i), vis, @"visible"]];
            if (vis.count) { visible += vis.count; continue; }
            if (n > 0x0A && memcmp(b, "MTLB", 4) == 0 && b[0x0A] == 2) {
                NSArray<NSString *> *ex = nvmtl_exported_defs(ll);
                for (NSString *v in ex) { airs[v] = ll; stages[v] = @"visible"; vbc[v] = air; }
                if (ex.count) {
                    [rec addObject:@[@(i), ex, @"visible"]];
                    visible += ex.count;
                    nvlog("library: dynamic-library blob %lu exports %lu function(s): %s", (unsigned long)found,
                          (unsigned long)ex.count, [[ex componentsJoinedByString:@","] UTF8String]);
                    continue;
                }
            }
            nvlog("library: blob %lu has no air entry-point metadata and no visible functions", (unsigned long)found);
            continue;
        }
        out[name] = air;
        stages[name] = stage;
        airs[name] = ll;
        [rec addObject:@[@(i), name, stage]];
        i += off + size - 1;
    }
    nvlog("library: metallib %lu bytes, %lu bitcode blobs, %lu entries indexed, %lu visible"
          " | aircache %lu hit, %lu miss, %lu stored | spvcache %lu hit, %lu miss, %lu stored (%s)",
          (unsigned long)n, (unsigned long)found, (unsigned long)out.count, (unsigned long)visible,
          gAirHit, gAirMiss, gAirStored, gSpvHit, gSpvMiss, gSpvStored, nvmtl_aircache_dir().UTF8String);
    if (stageOut) *stageOut = [stages copy];
    if (airOut) { NSDictionary *ac = [airs copy]; nvmtl_note_visible_bitcode(ac, vbc); *airOut = ac; }
    return (out.count || visible) ? [out copy] : nil;
}

static NSString *nvmtl_idx_path(NSData *key) {
    NSMutableString *h = [NSMutableString stringWithString:@"idx2-"]; const uint8_t *d = key.bytes;
    for (NSUInteger i = 0; i < key.length; i++) [h appendFormat:@"%02x", d[i]];
    return [nvmtl_aircache_dir() stringByAppendingPathComponent:[h stringByAppendingString:@".plist"]];
}
static _Atomic unsigned long gLazyLibs, gLazyNames, gLazyForced, gLazyFail;
@interface BigSurfMTLLazyAirs : NSDictionary { NSDictionary *_slot; NSArray *_blob; NSMutableArray *_text; os_unfair_lock _lk; }
- (instancetype)initWithSlots:(NSDictionary *)slot blobs:(NSArray *)blob;
- (NSUInteger)blobBytes;
@end
@implementation BigSurfMTLLazyAirs
- (instancetype)initWithObjects:(const id [])o forKeys:(const id<NSCopying> [])k count:(NSUInteger)n { return self; }
- (instancetype)initWithSlots:(NSDictionary *)slot blobs:(NSArray *)blob {
    if (!(self = [super init])) return nil;
    _slot = [slot copy]; _blob = [blob copy]; _lk = OS_UNFAIR_LOCK_INIT;
    _text = [NSMutableArray arrayWithCapacity:blob.count];
    for (NSUInteger i = 0; i < blob.count; i++) [_text addObject:(id)kCFNull];
    const unsigned long libs = atomic_fetch_add(&gLazyLibs, 1) + 1; atomic_fetch_add(&gLazyNames, slot.count);
    if (!(libs & (libs - 1))) nvlog("lazy air: %lu disk-indexed libraries hold %lu names, %lu texts decoded on first use, %lu failed",
                                    libs, atomic_load(&gLazyNames), atomic_load(&gLazyForced), atomic_load(&gLazyFail));
    return self;
}
- (NSUInteger)count { return _slot.count; }
- (NSEnumerator *)keyEnumerator { return [_slot keyEnumerator]; }
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)st objects:(id __unsafe_unretained [])buf count:(NSUInteger)len {
    return [_slot countByEnumeratingWithState:st objects:buf count:len];
}
- (id)copyWithZone:(NSZone *)z { return self; }
- (NSUInteger)blobBytes { NSUInteger n = 0; for (NSData *d in _blob) n += d.length; return n; }
- (id)objectForKey:(id)key {
    NSNumber *s = _slot[key]; if (!s) return nil;
    const NSUInteger i = s.unsignedIntegerValue;
    os_unfair_lock_lock(&_lk); id t = _text[i]; os_unfair_lock_unlock(&_lk);
    if (t != (id)kCFNull) return t;
    NSString *ll = nvmtl_air_to_text(_blob[i]);
    if (!ll) {
        atomic_fetch_add(&gLazyFail, 1);
        nvlog("lazy air: blob %lu (asked as \"%s\") has no text - the function is absent, as in the uncached index",
              (unsigned long)i, [key description].UTF8String);
        return nil;
    }
    os_unfair_lock_lock(&_lk);
    if (_text[i] == (id)kCFNull) { _text[i] = ll; atomic_fetch_add(&gLazyForced, 1); } else ll = _text[i];
    os_unfair_lock_unlock(&_lk);
    const unsigned long f = atomic_load(&gLazyForced);
    if (!(f & (f - 1))) nvlog("lazy air: %lu texts decoded on first use across %lu disk-indexed libraries holding %lu names (%lu failed)",
                              f, atomic_load(&gLazyLibs), atomic_load(&gLazyNames), atomic_load(&gLazyFail));
    return ll;
}
@end
static NSDictionary *nvmtl_index_from_record(NSData *lib, NSDictionary *rec, NSDictionary **stageOut, NSDictionary **airOut, NSArray **extOut) {
    NSArray *blobs = rec[@"blobs"], *ext = rec[@"externs"];
    if (![blobs isKindOfClass:NSArray.class] || ![ext isKindOfClass:NSArray.class] || ![rec[@"length"] isEqual:@(lib.length)] || !blobs.count) return nil;
    NSMutableDictionary *out = [NSMutableDictionary new], *stages = [NSMutableDictionary new], *airs = [NSMutableDictionary new], *vbc = [NSMutableDictionary new];
    const uint8_t *b = lib.bytes; NSUInteger n = lib.length, visible = 0;
    const int lazy = !getenv("NVMTL_NO_LAZYAIR"); NSMutableArray *blob = [NSMutableArray new];
    const int nocopy = !getenv("NVMTL_NO_NOCOPY");
    static _Atomic int nocopySaid;
    if (nocopy && !atomic_exchange(&nocopySaid, 1)) nvlog("library index: disk-indexed blobs reference the container bytes (no copy; NVMTL_NO_NOCOPY=1 copies)");
    for (NSArray *e in blobs) {
        if (![e isKindOfClass:NSArray.class] || e.count != 3 || ![e[0] isKindOfClass:NSNumber.class]) return nil;
        NSUInteger i = [e[0] unsignedIntegerValue];
        if (i + 20 > n || !(b[i] == 0xde && b[i+1] == 0xc0 && b[i+2] == 0x17 && b[i+3] == 0x0b)) return nil;
        uint32_t off = 0, size = 0; memcpy(&off, b + i + 8, 4); memcpy(&size, b + i + 12, 4);
        if ((NSUInteger)off + size == 0 || i + off + size > n) return nil;
        NSData *air = nocopy ? [[NSData alloc] initWithBytesNoCopy:(void *)(b + i) length:off + size deallocator:^(void *p, NSUInteger l) { (void)lib; }]
                             : [NSData dataWithBytes:b + i length:off + size];
        id ll = nil;
        if (lazy) { ll = @(blob.count); [blob addObject:air]; }
        else { ll = nvmtl_air_to_text(air); if (!ll) return nil; }
        if ([e[1] isKindOfClass:NSArray.class]) { for (NSString *v in e[1]) { airs[v] = ll; stages[v] = @"visible"; vbc[v] = air; visible++; } }
        else if ([e[1] isKindOfClass:NSString.class] && [e[2] isKindOfClass:NSString.class]) { out[e[1]] = air; stages[e[1]] = e[2]; airs[e[1]] = ll; }
        else return nil;
    }
    if (!out.count && !visible) return nil;
    *stageOut = [stages copy]; *extOut = ext;
    *airOut = lazy ? [[BigSurfMTLLazyAirs alloc] initWithSlots:airs blobs:blob] : [airs copy];
    nvmtl_note_visible_bitcode(*airOut, vbc);
    return [out copy];
}
static NSDictionary *nvmtl_index_metallib_disk(NSData *lib, NSData *key, NSDictionary **stageOut, NSDictionary **airOut) {
    NSString *p = getenv("NVMTL_IDXCACHE_OFF") ? nil : nvmtl_idx_path(key);
    NSData *d = nvmtl_cache_read(p, "aircache", nvmtl_store_accept_any, NULL);
    if (d) {
        NSDictionary *rec = [NSPropertyListSerialization propertyListWithData:d options:0 format:NULL error:NULL];
        NSDictionary *st = nil, *ai = nil; NSArray *ext = nil;
        NSDictionary *fns = [rec isKindOfClass:NSDictionary.class] ? nvmtl_index_from_record(lib, rec, &st, &ai, &ext) : nil;
        if (fns) {
            objc_setAssociatedObject(ai, &gExternsKey, ext, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            nvlog("library index: DISK hit bytes=%lu entries=%lu names=%lu externs=%lu", (unsigned long)lib.length, (unsigned long)fns.count, (unsigned long)ai.count, (unsigned long)ext.count);
            if (stageOut) *stageOut = st; if (airOut) *airOut = ai;
            return fns;
        }
        nvlog("library index: disk record %s does not validate against this library - rebuilding it", p.lastPathComponent.UTF8String);
    }
    NSMutableArray *rec = [NSMutableArray new]; NSDictionary *st = nil, *ai = nil;
    NSDictionary *fns = nvmtl_index_metallib_uncached(lib, &st, &ai, rec);
    if (stageOut) *stageOut = st; if (airOut) *airOut = ai;
    if (fns && st && ai && p && rec.count) {
        NSArray *ext = nvmtl_externs_of_airs(ai) ?: @[];
        NSData *out = [NSPropertyListSerialization dataWithPropertyList:@{@"v": @1, @"length": @(lib.length), @"blobs": rec, @"externs": ext}
                                                                 format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
        if (out) {
            nvmtl_cache_io_write(p.fileSystemRepresentation, out.bytes, out.length);
            nvlog("library index: disk record queued (%lu blobs, %lu externs) %s", (unsigned long)rec.count, (unsigned long)ext.count, p.lastPathComponent.UTF8String);
        } else nvlog("library index: could not store the disk record %s", p.lastPathComponent.UTF8String);
    }
    return fns;
}

// The library key memo's counters; the link cache (lk1 SPIR-V files) counts in gLink* (they shared these until IC-3).
static _Atomic unsigned long gLkHit, gLkMiss, gLkStale, gLkStored;
NSData *nvmtl_lib_sha256(NSData *lib) {
    CC_SHA256_CTX hash; CC_SHA256_Init(&hash);
    const uint8_t *ptr=lib.bytes; NSUInteger remaining=lib.length;
    while (remaining) { CC_LONG chunk=(CC_LONG)MIN(remaining,(NSUInteger)UINT32_MAX); CC_SHA256_Update(&hash,ptr,chunk);ptr+=chunk;remaining-=chunk; }
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];CC_SHA256_Final(digest,&hash);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}
static void nvmtl_lk1_edge(NSData *lib, uint8_t out[32]) {
    const NSUInteger n = lib.length, e = MIN(n, (NSUInteger)65536); const uint8_t *b = lib.bytes; const uint64_t len = n;
    CC_SHA256_CTX h; CC_SHA256_Init(&h); CC_SHA256_Update(&h, &len, sizeof len);
    CC_SHA256_Update(&h, b, (CC_LONG)e); CC_SHA256_Update(&h, b + n - e, (CC_LONG)e); CC_SHA256_Final(out, &h);
}
int nvmtl_stat_same(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_size == b->st_size &&
           a->st_mtimespec.tv_sec == b->st_mtimespec.tv_sec && a->st_mtimespec.tv_nsec == b->st_mtimespec.tv_nsec &&
           a->st_ctimespec.tv_sec == b->st_ctimespec.tv_sec && a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
}
// #110: the keys this process already took, by path (CoreImage opens the same library again for every kernel library it
// makes; each open hashed 128 KiB for the edge and read the record). A hit needs the same path and the same stat.
static NSMutableDictionary<NSString *, NSData *> *gLkMem;
static os_unfair_lock gLkMemLock = OS_UNFAIR_LOCK_INIT;
static _Atomic unsigned long gLkMemHit;
static NSData *nvmtl_libkey_mem_get(NSString *path, const struct stat *now) {
    os_unfair_lock_lock(&gLkMemLock); NSData *rec = gLkMem[path]; os_unfair_lock_unlock(&gLkMemLock);
    nvmtl_lk1_rec r;
    if (rec.length != sizeof r) return nil;
    memcpy(&r, rec.bytes, sizeof r);
    if (!nvmtl_lk1_same_file(&r, now)) return nil;
    const unsigned long h = atomic_fetch_add(&gLkMemHit, 1) + 1;
    if (!(h & (h - 1))) nvlog("library key memo: in-process hit %lu (%s)", h, path.lastPathComponent.UTF8String);
    return [NSData dataWithBytes:r.key length:sizeof r.key];
}
static void nvmtl_libkey_mem_put(NSString *path, const struct stat *now, const uint8_t key[32]) {
    static const uint8_t none[32]; nvmtl_lk1_rec r; nvmtl_lk1_record(&r, now, none, key);
    NSData *rec = [NSData dataWithBytes:&r length:sizeof r]; NSString *k = [path copy];
    os_unfair_lock_lock(&gLkMemLock);
    if (!gLkMem) gLkMem = [NSMutableDictionary new];
    if (gLkMem.count >= 512 && !gLkMem[k]) [gLkMem removeAllObjects];
    gLkMem[k] = rec;
    os_unfair_lock_unlock(&gLkMemLock);
}
NSData *nvmtl_libkey_for_file(NSString *path, NSData *lib, const struct stat *before) {
    if (!path.length || !lib.length || getenv("NVMTL_NO_LIBMEMO")) return nil;
    const int weak = getenv("NVMTL_LIBMEMO_WEAK_TEST") != NULL, noct = weak || getenv("NVMTL_LIBMEMO_NOCTIME_TEST") != NULL;
    struct stat now;
    if (stat(path.fileSystemRepresentation, &now) != 0 || !nvmtl_stat_same(before, &now) || (uint64_t)now.st_size != lib.length) {
        nvlog("library key memo: %s changed while it was read (or cannot be stat'ed) - hashing the bytes, storing nothing", path.UTF8String);
        return nil; }
    if (!noct) { NSData *mem = nvmtl_libkey_mem_get(path, &now); if (mem) return mem; }
    uint8_t ph[CC_SHA256_DIGEST_LENGTH]; const char *pp = path.fileSystemRepresentation; CC_SHA256(pp, (CC_LONG)strlen(pp), ph);
    char name[48]; snprintf(name, sizeof name, "lk1-%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x.bin",
                            ph[0], ph[1], ph[2], ph[3], ph[4], ph[5], ph[6], ph[7], ph[8], ph[9], ph[10], ph[11]);
    NSString *rp = [nvmtl_aircache_dir() stringByAppendingPathComponent:@(name)];
    uint8_t edge[32]; nvmtl_lk1_edge(lib, edge);
    nvmtl_lk1_rec r; NSData *rd = nvmtl_cache_read(rp, "aircache", nvmtl_store_accept_any, NULL);
    if (rd) {
        memcpy(&r, rd.bytes, MIN(sizeof r, rd.length));
        const unsigned ignore = (weak ? NVMTL_LK1_MTIME_NS : 0) | (noct ? NVMTL_LK1_CTIME : 0);
        const unsigned diff = nvmtl_lk1_diff(rd.bytes, rd.length, &now, edge);
        const int stat_eq = nvmtl_lk1_matches(rd.bytes, rd.length, &now, edge, ignore | NVMTL_LK1_EDGE);
        if (!nvmtl_lk1_matches(rd.bytes, rd.length, &now, edge, ignore)) {
            char why[96];
            nvlog("library key memo: record of %s refused - %s differ%s", path.lastPathComponent.UTF8String,
                  nvmtl_lk1_names(diff & ~ignore, why, sizeof why), diff & NVMTL_LK1_DEV ? " (dev is not compared)" : "");
        }
        if (stat_eq && weak) {
            nvlog("library key memo: NVMTL_LIBMEMO_WEAK_TEST served the recorded key for %s - no ctime, no content check (negative control only)", path.UTF8String);
            return [NSData dataWithBytes:r.key length:sizeof r.key]; }
        if (stat_eq && !(diff & NVMTL_LK1_EDGE)) {
            const unsigned long h = atomic_fetch_add(&gLkHit, 1) + 1;
            if (!(h & (h - 1))) nvlog("library key memo: hit %lu (%lu B %s) - whole-library hash skipped; misses %lu stale %lu stored %lu%s",
                                      h, (unsigned long)lib.length, path.lastPathComponent.UTF8String, atomic_load(&gLkMiss),
                                      atomic_load(&gLkStale), atomic_load(&gLkStored), noct ? " (NOCTIME_TEST: ctime ignored)" : "");
            if (!noct) nvmtl_libkey_mem_put(path, &now, r.key);
            return [NSData dataWithBytes:r.key length:sizeof r.key]; }
        if (stat_eq) {
            atomic_fetch_add(&gLkStale, 1);
            nvlog("library key memo: STALE record refused for %s - stat matches%s but the first/last 64 KiB differ; re-hashing",
                  path.UTF8String, noct ? " (ctime ignored by NOCTIME_TEST)" : "");
        }
    }
    atomic_fetch_add(&gLkMiss, 1);
    NSData *key = nvmtl_lib_sha256(lib);
    nvmtl_lk1_record(&r, &now, edge, key.bytes);
    if (!noct) nvmtl_libkey_mem_put(path, &now, key.bytes);
    [[NSFileManager defaultManager] createDirectoryAtPath:nvmtl_aircache_dir() withIntermediateDirectories:YES attributes:nil error:nil];
    nvmtl_cache_io_write(rp.fileSystemRepresentation, &r, sizeof r);
    { const unsigned long st = atomic_fetch_add(&gLkStored, 1) + 1;
      if (!(st & (st - 1))) nvlog("library key memo: stored %lu (%lu B %s)", st, (unsigned long)lib.length, path.lastPathComponent.UTF8String); }
    return key;
}
NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib_k(NSData *lib, NSData *knownKey, NSDictionary **stageOut, NSDictionary **airOut);
NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib(NSData *lib, NSDictionary **stageOut, NSDictionary **airOut) {
    return nvmtl_translate_metallib_k(lib, nil, stageOut, airOut); }

NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib_k(NSData *lib, NSData *knownKey, NSDictionary **stageOut, NSDictionary **airOut) {
    if (stageOut) *stageOut = nil;
    if (airOut) *airOut = nil;
    gNVMTLIndexServed = 0;
    if (!lib) return nil;
    static NSObject *lock;
    static NSMutableDictionary *entries;
    static NSMapTable *weakEntries;
    static char metadataKey;
    static NSMutableArray *lru;
    static NSUInteger retainedBytes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ lock=[NSObject new]; entries=[NSMutableDictionary new]; weakEntries=[NSMapTable strongToWeakObjectsMapTable]; lru=[NSMutableArray new]; });
    NSData *key=knownKey.length==CC_SHA256_DIGEST_LENGTH ? knownKey : nvmtl_lib_sha256(lib);
    @synchronized(lock) {
        NSDictionary *hit=[weakEntries objectForKey:key];
        NSArray *meta=hit ? objc_getAssociatedObject(hit,&metadataKey) : nil;
        if(hit) {
            [lru removeObject:key];[lru addObject:key];
            if(stageOut)*stageOut=meta[0];if(airOut)*airOut=meta[1];
            nvlog("library index: hit bytes=%lu retained=%lu entries=%lu",(unsigned long)lib.length,(unsigned long)retainedBytes,(unsigned long)entries.count);
            gNVMTLIndexServed = 1;
            return hit;
        }
    }
    NSDictionary *stages=nil,*airs=nil;
    NSDictionary *fns=nvmtl_index_metallib_disk(lib,key,&stages,&airs);
    if(stageOut)*stageOut=stages;if(airOut)*airOut=airs;
    if(!fns || !stages || !airs)return fns;
    const NSUInteger budget=128ull*1024*1024;
    NSUInteger cost=4096;
    for(NSData *data in fns.allValues) { if(cost>budget || data.length>budget-cost){cost=budget+1;break;}cost+=data.length; }
    const BOOL lazyAirs=[airs isKindOfClass:BigSurfMTLLazyAirs.class];
    if(lazyAirs){ NSUInteger units=((BigSurfMTLLazyAirs *)airs).blobBytes*4; if(cost>budget-512 || units>(budget-cost-512)/2) cost=budget+1; else cost+=units*2+512; }
    if(!lazyAirs) for(NSString *name in airs) {
        NSString *ir=airs[name];NSUInteger units=ir.length+name.length;
        if(cost>budget-512 || units>(budget-cost-512)/2){cost=budget+1;break;}
        cost+=units*2+512;
    }
    if (!fns.count) fns = [NSMutableDictionary dictionaryWithDictionary:fns];
    objc_setAssociatedObject(fns,&metadataKey,@[stages,airs,@(cost)],OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    @synchronized(lock) {
        NSDictionary *existing=[weakEntries objectForKey:key];
        if(!existing) {
            [lru removeObject:key];
            while(lru.count && (lru.count>=16 || (cost<=budget && retainedBytes>budget-cost))) {
                NSData *old=lru.firstObject;NSDictionary *owned=entries[old];
                if(owned)retainedBytes-=[objc_getAssociatedObject(owned,&metadataKey)[2] unsignedIntegerValue];
                [entries removeObjectForKey:old];[weakEntries removeObjectForKey:old];[lru removeObjectAtIndex:0];
            }
            [weakEntries setObject:fns forKey:key];[lru addObject:key];
            if(cost<=budget){entries[key]=fns;retainedBytes+=cost;}
            nvlog("library index: stored cost=%lu retained=%lu entries=%lu weak=%d",(unsigned long)cost,(unsigned long)retainedBytes,(unsigned long)lru.count,cost>budget);
        }
    }
    return fns;
}

static NSString *nvmtl_link_dump_dir(void) {
    const char *v = getenv("NVMTL_LINK_DUMP");
    if (!v || !*v) return nil;
    NSString *root = (v[0] == '/') ? [NSString stringWithUTF8String:v] : @"/tmp";
    return root ? [root stringByAppendingFormat:@"/nvmtl-link-%d", getpid()] : nil;
}
NSData *nvmtl_translate_with_fc(NSString *ll, NSString *stage, const uint32_t *idx, const uint32_t *sizes,
                                const uint8_t *const *payloads, size_t n, NSString **err)
{
    if (!nvmtl_xlate_ready()) { if (err) *err = @"the AIR->SPIR-V translator is not loaded"; return nil; }
    if (!xlate_fc) { if (err) *err = @"this translator has no nvmtl_translate_fc — rebuild nvmtl_translate"; return nil; }
    if (!ll || !stage.length) { if (err) *err = @"no AIR kept for this function"; return nil; }
    uint8_t *out = NULL; size_t out_len = 0; char e[512] = {0};
    if (xlate_fc(ll.UTF8String, stage.UTF8String, idx, sizes, payloads, n, &out, &out_len, e, sizeof e) != 0) {
        nvlog("function constants: re-translate FAILED: %s", e);
        if (err) *err = [NSString stringWithUTF8String:e[0] ? e : "specialization failed"];
        return nil;
    }
    NSData *d = [NSData dataWithBytes:out length:out_len];
    if (xlate_free) xlate_free(out, out_len);
    return d;
}

BOOL nvmtl_library_origin(id lib, NSString **path, NSData **key);
// Records the inputs of a compile that missed (a recipe) in <store>/spool for bigsurf-shaderfill. Only libraries under
// /System/Library/ with a file are recorded; the filler (whose own cache is the store) records nothing.
// Host tests only: NVMTL_RECIPE_LIBRARY_ROOT=DIR records a library opened at DIR/System/Library/... as /System/Library/...,
// the layout route-replay --library-root reads back (a copied capture); unset in every process on the Surface.
static NSString *nvmtl_recipe_library_path(NSString *path) {
    static NSString *root; static dispatch_once_t once;
    dispatch_once(&once, ^{ const char *e = getenv("NVMTL_RECIPE_LIBRARY_ROOT"); root = e && *e ? @(e) : nil; });
    return root && [path hasPrefix:[root stringByAppendingString:@"/System/Library/"]] ? [path substringFromIndex:root.length] : path;
}
static void nvmtl_route_recipe_unspooled(void);   // NVMTLShaderRoute.m: the route counter file's recipes.unspooled
static void nvmtl_route_recipe_too_large(void);   // and its recipes.too_large (#725)
// #168/#721: the last spools, <own temporary directory>/BigSurfRecipeSpool: the per-user temp dir confstr names
// (a sandboxed daemon's carries its directory suffix, .../T/<suffix>/; an app container's is its Data/tmp/), then
// TMPDIR's when it is another folder. Either may be NULL.
static char gRecipeOwn[2][PATH_MAX];
static const char *const *nvmtl_recipe_own_spools(void) {
    static const char *own[2]; static dispatch_once_t once;
    dispatch_once(&once, ^{
        char t[2][PATH_MAX] = {};
        if (!confstr(_CS_DARWIN_USER_TEMP_DIR, t[0], sizeof t[0])) t[0][0] = 0;
        const char *e = getenv("TMPDIR"); if (e) snprintf(t[1], sizeof t[1], "%s", e);
        for (int i = 0, n = 0; i < 2; i++) {
            size_t l = strlen(t[i]); while (l > 1 && t[i][l - 1] == '/') t[i][--l] = 0;
            if (!l || (n && !strcmp(t[i], t[0])) ||
                snprintf(gRecipeOwn[n], PATH_MAX, "%s/" NVMTL_RECIPE_OWN_SPOOL, t[i]) >= PATH_MAX) continue;
            own[n] = gRecipeOwn[n]; n++;
        }
    });
    return own;
}
// The sandbox gate, which first makes an own spool: tried once per process, and only when a recipe gets that far.
// sandbox_check answers "denied" for any path that does not exist yet, so the mkdir is tried, not asked; a sandbox
// that refuses it reports that one denial.
static int nvmtl_recipe_may_create(const char *dir) {
    static int made[2];
    for (int i = 0; i < 2; i++)
        if (dir == gRecipeOwn[i] && !__atomic_exchange_n(&made[i], 1, __ATOMIC_ACQ_REL)) mkdir(dir, 0700);
    return nvmtl_sandbox_may_create(dir);
}
// A library under /System/Library/ (as a recipe records it) and its digest, or NO.
static BOOL nvmtl_recipe_library_of(id lib, char out[NVMTL_RECIPE_PATH_MAX], uint8_t sha[32]) {
    NSString *path = nil; NSData *libKey = nil;
    if (![lib isKindOfClass:[BigSurfMTLLibrary class]] || !nvmtl_library_origin(lib, &path, &libKey) || libKey.length != 32 ||
        !(path = nvmtl_recipe_library_path(path)) || ![path hasPrefix:@NVMTL_RECIPE_LIBRARY_PREFIX]) return NO;
    memcpy(sha, libKey.bytes, 32);
    return snprintf(out, NVMTL_RECIPE_PATH_MAX, "%s", path.fileSystemRepresentation) < NVMTL_RECIPE_PATH_MAX;
}
// linked (#722): the NIR route link's functions (NVMTLRouteLinked), recorded with the recipe; nil or empty: none. A
// recipe whose inputs exceed what one holds (more constants or linked functions, a longer state or name than
// nvmtl_recipe.h takes, an encoding over NVMTL_RECIPE_FILE_MAX) is counted as recipes.too_large; a library or linked function outside
// /System/Library/ is not recorded.
static void nvmtl_recipe_spool_linked(id lib, NSString *entry, NSString *stage, NSData *rc, uint32_t kind, NSData *state,
                                      NSArray<NVMTLRouteLinked *> *linked) {
    const char *root = nvmtl_store_root();
    if (!root || [nvmtl_aircache_dir() hasPrefix:@(root)]) return;
    const char *en = entry.UTF8String ?: "", *sn = stage.UTF8String ?: "";
    // rc nil: no constants to record (a constant wider than NVMTL_RECIPE_CONSTANT_BYTES, which the NIR route refuses as
    // [route.constant-width], or a function made without them); not counted here.
    if (!rc || rc.length % sizeof(nvmtl_recipe_constant)) return;
    NSData *bitcode = [lib isKindOfClass:[BigSurfMTLLibrary class]] ? [((BigSurfMTLLibrary *)lib)->_fns objectForKey:entry] : nil;
    nvmtl_recipe *r = bitcode.length ? calloc(1, sizeof *r) : NULL;
    if (!r) return;
    // Recordable first (libraries under /System/Library/), then within a recipe's limits.
    BOOL recordable = nvmtl_recipe_library_of(lib, r->library, r->library_sha), tooLarge = NO;
    for (NVMTLRouteLinked *l in linked) {
        nvmtl_recipe_linked *rl = &r->linked[r->n_linked < NVMTL_RECIPE_LINKED_MAX ? r->n_linked : 0];
        const char *ls = l->_symbol.UTF8String ?: "", *lf = l->_function.UTF8String ?: "";
        recordable = recordable && l->_bitcode.length && nvmtl_recipe_library_of(l->_lib, rl->library, rl->library_sha);
        if (!recordable) break;
        if (r->n_linked++ >= NVMTL_RECIPE_LINKED_MAX || strlen(ls) >= sizeof rl->symbol || strlen(lf) >= sizeof rl->function) { tooLarge = YES; continue; }
        memcpy(rl->symbol, ls, strlen(ls) + 1); memcpy(rl->function, lf, strlen(lf) + 1);
        CC_SHA256(l->_bitcode.bytes, (CC_LONG)l->_bitcode.length, rl->bitcode_sha);
    }
    if (!recordable) { free(r); return; }
    tooLarge = tooLarge || rc.length / sizeof(nvmtl_recipe_constant) > NVMTL_RECIPE_CONSTANTS_MAX ||
               state.length >= NVMTL_RECIPE_STATE_MAX || strlen(en) >= NVMTL_RECIPE_ENTRY_MAX;
    if (tooLarge) {
        nvlog("shader store: recipe for %s not recorded: %lu constant(s), %lu B state, %lu linked function(s) (a recipe holds %d, "
              "%d B, %d, names under %d B)", en, (unsigned long)(rc.length / sizeof(nvmtl_recipe_constant)), (unsigned long)state.length,
              (unsigned long)linked.count, NVMTL_RECIPE_CONSTANTS_MAX, NVMTL_RECIPE_STATE_MAX - 1, NVMTL_RECIPE_LINKED_MAX, NVMTL_RECIPE_ENTRY_MAX);
        nvmtl_route_recipe_too_large();
        free(r); return;
    }
    r->kind = kind;
    CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, r->bitcode_sha);
    snprintf(r->stage, sizeof r->stage, "%s", sn);
    snprintf(r->entry, sizeof r->entry, "%s", en);
    r->n_constants = (uint32_t)(rc.length / sizeof(nvmtl_recipe_constant));
    memcpy(r->constants, rc.bytes, rc.length);
    r->state_len = (uint32_t)state.length;
    if (state.length) memcpy(r->state, state.bytes, state.length);
    // #721: callers record on a nircache hit too (a function whose recipe was lost while its container stayed cached
    // would otherwise never get one), so a recipe is offered once per process, and not when the store already has it
    // (<store>/recipes/<id>.json, where bigsurf-shaderfill's intake puts it). Compile and link time only.
    uint8_t id[32]; char hex[65], have[PATH_MAX]; struct stat hs;
    if (nvmtl_recipe_canonical(r)) { free(r); return; }
    nvmtl_recipe_id(r, id); nvmtl_recipe_hex(id, 32, hex);
    static NSMutableSet<NSData *> *offered; static os_unfair_lock offeredLock = OS_UNFAIR_LOCK_INIT;
    NSData *key = [NSData dataWithBytes:id length:32];
    os_unfair_lock_lock(&offeredLock);
    if (!offered) offered = [NSMutableSet new];
    const BOOL seen = [offered containsObject:key];
    if (!seen) [offered addObject:key];
    os_unfair_lock_unlock(&offeredLock);
    if (seen || (snprintf(have, sizeof have, "%s/recipes/%s.json", root, hex) < (int)sizeof have && !lstat(have, &hs))) { free(r); return; }
    char spool[PATH_MAX]; snprintf(spool, sizeof spool, "%s/spool", root);
    // A sandbox that refuses the store's spool (WindowServer) may write the second one (nvmtl_shader_store.h); one that
    // refuses both (#168/#721: mediaanalysisd, photoanalysisd, app extensions) writes its own temporary directory's
    // BigSurfRecipeSpool, which the Surface copy gathers. The sandbox is asked first, so a refused create is never
    // tried and never reported (#605).
    const char *tried = spool;
    if (!nvmtl_recipe_spool_to(spool, strcmp(root, NVMTL_SHADER_STORE) ? NULL : NVMTL_SHADER_SPOOL_ALT, nvmtl_recipe_own_spools(), r,
                               nvmtl_recipe_may_create, &tried) && (errno != ENOENT || tried != spool)) {   // ENOENT at spool: no store installed
        nvlog("shader store: recipe for %s not spooled to %s (%s)", r->entry, tried, strerror(errno));
        if (errno == E2BIG) nvmtl_route_recipe_too_large();   // its encoding exceeds NVMTL_RECIPE_FILE_MAX
        else nvmtl_route_recipe_unspooled();
    }
    free(r);
}
static void nvmtl_recipe_spool(id lib, NSString *entry, NSString *stage, NSData *rc, uint32_t kind, NSData *state) {
    nvmtl_recipe_spool_linked(lib, entry, stage, rc, kind, state, nil);
}
// A library entry translated on a miss records a recipe without constants (#620), so bigsurf-shaderfill's replay
// (newFunctionWithName:constantValues: with none, the same entry path) puts its SPIR-V under the same name in
// <store>/spvcache: an unspecialized function the NIR route refuses, an override (#619) and a container's SPIR-V twin
// are then served from the store in every other process, as function-constant misses are.
static NSData *nvmtl_compile_library_entry_recorded(id lib, NSData *air, NSString *ll, NSString *stage, NSString *name, NSString **error) {
    BOOL stored = NO;
    NSData *spv = nvmtl_compile_entry(air, ll, stage, name, &stored, error);
    if (spv && stored) nvmtl_recipe_spool(lib, name, stage, [NSData data], NVMTL_RECIPE_ENTRY, nil);
    return spv;
}
static void nvmtl_recipe_spool_variant(BigSurfMTLFunction *fn, NSDictionary *states, NSDictionary *tgLen) {
    NSData *rc = fn->_rc ?: (fn->_fc.count ? nil : [NSData data]);
    NSDictionary *st = @{ @"samplers": states ?: @{}, @"threadgroup": tgLen ?: @{} };
    if (!rc || !fn->_lib || ![NSJSONSerialization isValidJSONObject:st]) return;
    nvmtl_recipe_spool(fn->_lib, fn->_fname, fn->_stage, rc, NVMTL_RECIPE_VARIANT,
                       [NSJSONSerialization dataWithJSONObject:st options:NSJSONWritingSortedKeys error:NULL]);
}

NSData *nvmtl_translate_with_fc_cached(NSString *ll, NSString *stage, NSString *name, NSDictionary *constants,
                                       const uint32_t *idx, const uint32_t *sizes,
                                       const uint8_t *const *payloads, size_t n, id lib, NSData *recipeConstants, NSString **err)
{
    if (!ll || !constants.count || !nvmtl_xlate_ready())
        return nvmtl_translate_with_fc(ll, stage, idx, sizes, payloads, n, err);
    NSDictionary *config = @{ @"stage": stage ?: @"", @"entry": name ?: @"", @"constants": constants };
    NSData *json = [NSJSONSerialization dataWithJSONObject:config options:NSJSONWritingSortedKeys error:NULL];
    BigSurfMTLAirDigest *airDigest = nvmtl_air_state(ll);
    if (!json || !airDigest) return nvmtl_translate_with_fc(ll, stage, idx, sizes, payloads, n, err);
    NSString *path = nvmtl_spvcache_path_air(airDigest, json, @"fc1");
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); const uint64_t c0 = NVMTL_CPU_NS();
    const BOOL fcCacheOn = path && !getenv("NVMTL_FCCACHE_OFF");   // no folder, no key: NSCache throws on a nil key
    NSData *hit = fcCacheOn ? [nvmtl_memo() objectForKey:path] : nil;
    uint8_t key[8];
    if (hit) { gFcHit++; nvmtl_touch_file(path.fileSystemRepresentation);   // keep the trimmer's age order
               bs_trace_compile(NVMTL_CL_FC, 1, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0); return hit; }
    int src = 0;
    if (fcCacheOn) hit = nvmtl_cache_read(path, "spvcache", nvmtl_store_accept_spirv, &src);
    uint32_t magic = 0;
    if (hit.length >= 20 && hit.length % 4 == 0) {
        memcpy(&magic, hit.bytes, 4);
        if (magic == 0x07230203) {
            gFcHit++; nvmtl_touch_file(path.fileSystemRepresentation);
            [nvmtl_memo() setObject:hit forKey:path cost:hit.length];
            bs_trace_compile(NVMTL_CL_FC, src, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0);
            nvlog("fc cache: HIT %s %lu B %.1f ms [%lu hit, %lu miss, %lu stored]", name.UTF8String,
                  (unsigned long)hit.length, (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6,
                  gFcHit, gFcMiss, gFcStored);
            return hit;
        }
    }
    gFcMiss++;
    NSData *result = nvmtl_translate_with_fc(ll, stage, idx, sizes, payloads, n, err);
    if (result) {
        if (path && result) { nvmtl_cache_io_write(path.fileSystemRepresentation, result.bytes, result.length); gFcStored++; }
        if (fcCacheOn && nvmtl_is_spirv(result)) [nvmtl_memo() setObject:result forKey:path cost:result.length];
        bs_trace_compile(NVMTL_CL_FC, 0, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0);
        nvmtl_recipe_spool(lib, name, stage, recipeConstants, NVMTL_RECIPE_FC, nil);
        nvlog("fc cache: miss %s %lu B %.1f ms [%lu hit, %lu miss, %lu stored]", name.UTF8String,
              (unsigned long)result.length, (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6,
              gFcHit, gFcMiss, gFcStored);
    } else   // IC-0: a translation that failed (a visible function reference) is time too
        bs_trace_compile(NVMTL_CL_FC, -1, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0);
    return result;
}

static int nvmtl_reflect_air(BigSurfMTLFunction *function, NSString *ll, NSString *stage,
                             uint8_t **j, size_t *jn, char *e, size_t elen)
{
    NSDictionary *fc = function ? function->_fc : nil;
    BOOL have = [fc isKindOfClass:[NSDictionary class]] && fc.count > 0;
    if (have && xlate_refl_fc) {
        NSUInteger capacity = fc.count;
        __attribute__((objc_precise_lifetime)) NSMutableData *packed = nvmtl_fc_storage(capacity);
        uint32_t *idx = packed.mutableBytes, *sz = idx ? idx + capacity : NULL;
        const uint8_t **pay = sz ? (const uint8_t **)(sz + capacity) : NULL;
        uint8_t (*bytes)[16] = pay ? (uint8_t (*)[16])(pay + capacity) : NULL; size_t n = 0, dropped = 0;
        if (!packed) { snprintf(e, elen, "function constant reflection allocation failed"); return -1; }
        for (NSString *k in fc) {
            NSArray *a = fc[k];
            if (![k isKindOfClass:[NSString class]] ||
                ![a isKindOfClass:[NSArray class]] || a.count == 0 || a.count > 16) { dropped++; continue; }
            idx[n] = (uint32_t)k.integerValue; sz[n] = (uint32_t)a.count;
            for (NSUInteger m = 0; m < a.count; m++) bytes[n][m] = (uint8_t)[a[m] unsignedCharValue];
            pay[n] = bytes[n]; n++;
        }
        if (dropped) { snprintf(e, elen, "function constant reflection refused %lu malformed value(s)", (unsigned long)dropped); return -1; }
        if (n) {
            int rc = xlate_refl_fc(ll.UTF8String, stage.UTF8String, idx, sz, pay, n, j, jn, e, elen);
            nvlog("reflection: %s carried %zu function constant(s) into reflection (rc %d)",
                  function->_fname.UTF8String ?: "?", n, rc);
            return rc;
        }
    }
    if (have && !xlate_refl_fc)
        nvlog("reflection: %s carries %lu function constant(s) but this translator exports no "
              "nvmtl_reflect_fc - any binding slot derived from a function constant WILL reflect at 0",
              function->_fname.UTF8String ?: "?", (unsigned long)fc.count);
    return xlate_refl(ll.UTF8String, stage.UTF8String, j, jn, e, elen);
}

static _Atomic unsigned long gRfHit, gRfMiss, gRfStored;
static NSData *nvmtl_reflect_air_cached(BigSurfMTLFunction *function, NSString *ll, NSString *stage, char *e, size_t elen)
{
    BigSurfMTLAirDigest *airDigest = nvmtl_air_state(ll);
    NSDictionary *fc = (function && [function->_fc isKindOfClass:[NSDictionary class]]) ? function->_fc : @{};
    NSDictionary *config = @{ @"stage": stage ?: @"", @"fc": fc, @"fcx": @(xlate_refl_fc != NULL) };
    NSData *json = [NSJSONSerialization isValidJSONObject:config]
                 ? [NSJSONSerialization dataWithJSONObject:config options:NSJSONWritingSortedKeys error:NULL] : nil;
    NSString *path = (airDigest && json) ? nvmtl_spvcache_path_air(airDigest, json, @"refl1") : nil;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); const uint64_t c0 = NVMTL_CPU_NS(); uint8_t key[8];
    const BOOL useCache = path && !getenv("NVMTL_REFLCACHE_OFF") && !getenv("NVMTL_SPVCACHE_OFF");
    if (useCache) {
        NSData *mem = [nvmtl_memo() objectForKey:path];
        if (mem) { ++gRfHit; nvmtl_touch_file(path.fileSystemRepresentation);
                   bs_trace_compile(NVMTL_CL_REFL, 1, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0); return mem; }
        int src = 0;
        NSData *hit = nvmtl_cache_read(path, "spvcache", nvmtl_store_accept_any, &src);
        id obj = hit.length ? [NSJSONSerialization JSONObjectWithData:hit options:0 error:NULL] : nil;
        if ([obj isKindOfClass:[NSDictionary class]] && [(NSDictionary *)obj count]) {
            unsigned long hn = ++gRfHit; nvmtl_touch_file(path.fileSystemRepresentation);
            [nvmtl_memo() setObject:hit forKey:path cost:hit.length];
            bs_trace_compile(NVMTL_CL_REFL, src, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0);
            if (!(hn & (hn - 1))) nvlog("refl cache: HIT %s %lu B %.2f ms [%lu hit, %lu miss, %lu stored]", function ? function->_fname.UTF8String : "?",
                                        (unsigned long)hit.length, (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6, hn, (unsigned long)gRfMiss, (unsigned long)gRfStored);
            return hit;
        }
    }
    unsigned long mn = ++gRfMiss;
    uint8_t *j = NULL; size_t jn = 0;
    if (nvmtl_reflect_air(function, ll, stage, &j, &jn, e, elen) != 0) return nil;
    NSData *d = [NSData dataWithBytes:j length:jn];
    if (xlate_free) xlate_free(j, jn);
    id obj = d.length ? [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL] : nil;
    if (path && [obj isKindOfClass:[NSDictionary class]] && [(NSDictionary *)obj count]) { nvmtl_cache_io_write(path.fileSystemRepresentation, d.bytes, d.length); gRfStored++; }
    if (useCache && [obj isKindOfClass:[NSDictionary class]] && [(NSDictionary *)obj count]) [nvmtl_memo() setObject:d forKey:path cost:d.length];
    bs_trace_compile(NVMTL_CL_REFL, 0, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0);
    if (!(mn & (mn - 1))) nvlog("refl cache: miss %s %zu B %.2f ms [%lu hit, %lu miss, %lu stored]", function ? function->_fname.UTF8String : "?",
                                jn, (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6, (unsigned long)gRfHit, mn, (unsigned long)gRfStored);
    return d;
}

static _Atomic unsigned long gLinkHit, gLinkMiss, gLinkStored;   // IC-3: its own counters
static NSData *nvmtl_translate_link_cached(NSString *ll, NSString *stage, const uint32_t *idx, const uint32_t *sizes,
                                           const uint8_t *const *payloads, size_t n, NSString **err)
{
    NSData *air = [ll dataUsingEncoding:NSUTF8StringEncoding];
    NSData *st = [(stage ?: @"") dataUsingEncoding:NSUTF8StringEncoding];
    size_t *ord = calloc(n ? n : 1, sizeof *ord);
    if (!air || !st || !ord || !nvmtl_xlate_ready()) { free(ord); return nvmtl_translate_with_fc(ll, stage, idx, sizes, payloads, n, err); }
    for (size_t k = 0; k < n; k++) ord[k] = k;
    for (size_t a = 1; a < n; a++) for (size_t b = a; b > 0 && idx[ord[b - 1]] > idx[ord[b]]; b--) { size_t x = ord[b]; ord[b] = ord[b - 1]; ord[b - 1] = x; }
    NSMutableData *key = [NSMutableData data]; uint64_t size = air.length, sl = st.length, nn = n;
    [key appendBytes:&size length:sizeof size]; [key appendData:air];
    [key appendBytes:&sl length:sizeof sl]; [key appendData:st]; [key appendBytes:&nn length:sizeof nn];
    for (size_t k = 0; k < n; k++) { size_t q = ord[k];
        [key appendBytes:&idx[q] length:sizeof idx[q]]; [key appendBytes:&sizes[q] length:sizeof sizes[q]];
        if (sizes[q] && payloads[q]) [key appendBytes:payloads[q] length:sizes[q]]; }
    free(ord);
    NSString *path = nvmtl_spvcache_path(key, @"lk1");
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); const uint64_t c0 = NVMTL_CPU_NS();
    NSData *hit = (getenv("NVMTL_LINKCACHE_OFF") || getenv("NVMTL_FCCACHE_OFF")) ? nil : [NSData dataWithContentsOfFile:path];
    uint32_t magic = 0;
    if (hit.length >= 20 && hit.length % 4 == 0) {
        memcpy(&magic, hit.bytes, 4);
        if (magic == 0x07230203) {
            unsigned long hn = ++gLinkHit; nvmtl_touch_file(path.fileSystemRepresentation);
            { uint8_t key[8]; bs_trace_compile(NVMTL_CL_LINK, 1, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0); }
            if (!(hn & (hn - 1))) nvlog("link cache: HIT %lu B %.2f ms [%lu hit, %lu miss, %lu stored]", (unsigned long)hit.length,
                                        (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6, hn, (unsigned long)gLinkMiss, (unsigned long)gLinkStored);
            return hit;
        }
    }
    unsigned long mn = ++gLinkMiss;
    NSData *result = nvmtl_translate_with_fc(ll, stage, idx, sizes, payloads, n, err);
    if (result && path) { nvmtl_cache_io_write(path.fileSystemRepresentation, result.bytes, result.length); gLinkStored++; }
    { uint8_t key[8]; bs_trace_compile(NVMTL_CL_LINK, 0, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0, nvmtl_key8(path, key), c0); }
    if (!(mn & (mn - 1))) nvlog("link cache: miss %lu B %.2f ms [%lu hit, %lu miss, %lu stored]", (unsigned long)result.length,
                                (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0) / 1e6, (unsigned long)gLinkHit, mn, (unsigned long)gLinkStored);
    return result;
}

NSDictionary *nvmtl_function_reflection(BigSurfMTLFunction *function)
{
    if (!function) return nil;
    @synchronized (function) {
        if (function->_refl) return function->_refl.count ? function->_refl : nil;
        function->_refl = @{};
        if (!nvmtl_xlate_ready() || !xlate_refl) { nvlog("reflection: translator not ready — %s cannot be reflected", function->_fname.UTF8String ?: "?"); return nil; }
        NSString *ll = function->_air, *stage = function->_stage, *name = function->_fname;
        if (!ll || !stage.length) { nvlog("reflection: %s has no AIR — cannot be reflected", name.UTF8String ?: "?"); return nil; }
        char e[512] = { 0 };
        NSData *d = nvmtl_reflect_air_cached(function, ll, stage, e, sizeof e);
        if (!d) { nvlog("reflection for %s FAILED: %s", name.UTF8String, e); return nil; }
        size_t jn = d.length;
        NSDictionary *refl = [NSJSONSerialization JSONObjectWithData:d options:0 error:NULL];
        if ([refl isKindOfClass:[NSDictionary class]] && refl.count) function->_refl = refl;
        else nvlog("reflection for %s: JSON did not parse (%zu bytes)", name.UTF8String, jn);
        return function->_refl.count ? function->_refl : nil;
    }
}

static NSString *nvmtl_air_quoted_after(NSString *line, NSString *key, NSUInteger from) {
    NSString *k = [NSString stringWithFormat:@"!\"%@\", !\"", key];
    NSRange r = [line rangeOfString:k options:0 range:NSMakeRange(from, line.length - from)];
    if (r.location == NSNotFound) return nil;
    NSUInteger s = r.location + r.length;
    NSRange q = [line rangeOfString:@"\"" options:0 range:NSMakeRange(s, line.length - s)];
    return q.location == NSNotFound ? nil : [line substringWithRange:NSMakeRange(s, q.location - s)];
}
static NSInteger nvmtl_air_i32_after(NSString *line, NSString *key) {
    NSString *k = [NSString stringWithFormat:@"!\"%@\", i32 ", key];
    NSRange r = [line rangeOfString:k];
    if (r.location == NSNotFound) return -1;
    return [[line substringFromIndex:r.location + r.length] integerValue];
}
static NSString *nvmtl_air_node_after(NSString *line, NSString *key, NSUInteger from, NSUInteger *end) {
    NSString *k = [NSString stringWithFormat:@"!\"%@\", !", key];
    NSRange r = [line rangeOfString:k options:0 range:NSMakeRange(from, line.length - from)];
    if (r.location == NSNotFound) return nil;
    NSUInteger s = r.location + r.length, e = s;
    while (e < line.length && isdigit([line characterAtIndex:e])) e++;
    if (end) *end = e;
    return e > s ? [@"!" stringByAppendingString:[line substringWithRange:NSMakeRange(s, e - s)]] : nil;
}
static NSString *nvmtl_air_quoted_before(NSString *line, NSUInteger at, NSUInteger *start) {
    if (at < 4 || [line characterAtIndex:at - 1] != '"') return nil;
    NSRange q = [line rangeOfString:@"!\"" options:NSBackwardsSearch range:NSMakeRange(0, at - 1)];
    if (q.location == NSNotFound) return nil;
    if (start) *start = q.location;
    return [line substringWithRange:NSMakeRange(q.location + 2, at - 1 - (q.location + 2))];
}
static void nvmtl_air_walk_struct(NSDictionary *nodes, NSString *node, NSString *bufKey, NSMutableDictionary *members, NSMutableDictionary *types, NSMutableSet *seen) {
    if (!node || [seen containsObject:node]) return;
    [seen addObject:node];
    NSString *line = nodes[node]; if (!line) return;
    NSString *tag = @"!\"air.indirect_argument\", ";
    NSRange r = [line rangeOfString:tag];
    while (r.location != NSNotFound) {
        NSUInteger nameStart = 0; NSString *name = r.location >= 2 ? nvmtl_air_quoted_before(line, r.location - 2, &nameStart) : nil;
        NSString *type = (name && nameStart >= 2) ? nvmtl_air_quoted_before(line, nameStart - 2, NULL) : nil;
        NSUInteger after = r.location + r.length;
        NSInteger id_ = -1;
        if ([line rangeOfString:@"i32 " options:NSAnchoredSearch range:NSMakeRange(after, line.length - after)].location != NSNotFound) {
            id_ = [[line substringFromIndex:after + 4] integerValue];
        } else if (after < line.length && [line characterAtIndex:after] == '!') {
            NSUInteger e = after + 1; while (e < line.length && isdigit([line characterAtIndex:e])) e++;
            NSString *ref = [line substringWithRange:NSMakeRange(after, e - after)];
            NSString *argLine = nodes[ref];
            if (argLine) {
                id_ = nvmtl_air_i32_after(argLine, @"air.location_index");
                if (id_ < 0) id_ = [[argLine substringFromIndex:MIN(argLine.length, (NSUInteger)[argLine rangeOfString:@"!{i32 "].location + 6)] integerValue];
            }
        }
        if (name && id_ >= 0) {
            NSString *k = [NSString stringWithFormat:@"%@:%ld", bufKey, (long)id_];
            if (!members[k]) { members[k] = name; if (type) types[k] = type; }
        }
        r = [line rangeOfString:tag options:0 range:NSMakeRange(after, line.length - after)];
    }
}
static void nvmtl_air_plain_struct(NSDictionary *nodes, NSString *node, NSInteger loc, NSMutableDictionary *plain) {
    NSString *line = node ? nodes[node] : nil; if (!line || loc < 0) return;
    if ([line rangeOfString:@"!\"air.indirect_argument\""].location != NSNotFound) return;
    NSRange br = [line rangeOfString:@"!{"]; if (br.location == NSNotFound) return;
    NSMutableArray *tok = [NSMutableArray array]; NSMutableString *cur = [NSMutableString string]; BOOL q = NO;
    for (NSUInteger i = br.location + 2; i < line.length; i++) {
        unichar c = [line characterAtIndex:i];
        if (c == '"') q = !q;
        if (!q && (c == ',' || c == '}')) { NSString *t = [cur stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]]; if (t.length) [tok addObject:t]; [cur setString:@""]; if (c == '}') break; continue; }
        [cur appendFormat:@"%C", c];
    }
    NSMutableArray *ms = [NSMutableArray array];
    for (NSUInteger i = 0; i + 4 < tok.count; ) {
        NSString *a = tok[i], *b = tok[i + 1], *c = tok[i + 2], *t = tok[i + 3], *n = tok[i + 4];
        if ([a hasPrefix:@"i32 "] && [b hasPrefix:@"i32 "] && [c hasPrefix:@"i32 "] && [t hasPrefix:@"!\""] && [n hasPrefix:@"!\""] && t.length > 3 && n.length > 3) {
            [ms addObject:@{ @"off": @([[a substringFromIndex:4] integerValue]), @"size": @([[b substringFromIndex:4] integerValue]),
                             @"type": [t substringWithRange:NSMakeRange(2, t.length - 3)], @"name": [n substringWithRange:NSMakeRange(2, n.length - 3)] }];
            i += 5;
        } else i++;
    }
    if (ms.count) plain[@(loc)] = ms;
}
NSDictionary *nvmtl_air_names(BigSurfMTLFunction *fn)
{
    if (!fn) return nil;
    @synchronized (fn) {
        if (fn->_airNames) return fn->_airNames;
        NSMutableDictionary *args = [NSMutableDictionary new], *members = [NSMutableDictionary new], *types = [NSMutableDictionary new];
        NSMutableDictionary *plain = [NSMutableDictionary new];
        fn->_airNames = @{ @"args": args, @"members": members, @"types": types, @"plain": plain };
        NSString *ll = fn->_air, *fname = fn->_fname;
        if (!ll.length || !fname.length) return fn->_airNames;
        NSMutableDictionary *nodes = [NSMutableDictionary new];
        NSString *entryLine = nil; NSString *entryNeedle = [NSString stringWithFormat:@"@%@, ", fname];
        NSArray *lines = [ll componentsSeparatedByString:@"\n"];
        for (NSString *line in lines) {
            if (![line hasPrefix:@"!"]) continue;
            NSRange eq = [line rangeOfString:@" = !{"]; if (eq.location == NSNotFound) continue;
            nodes[[line substringToIndex:eq.location]] = line;
            if (!entryLine && [line rangeOfString:entryNeedle].location != NSNotFound) entryLine = line;
        }
        if (!entryLine) { nvlog("air names: no entry node for %s", fname.UTF8String); return fn->_airNames; }
        NSRange nr = [entryLine rangeOfString:entryNeedle];
        NSArray *erefs = [[entryLine substringFromIndex:nr.location + nr.length] componentsSeparatedByString:@", "];
        if (erefs.count < 2) { nvlog("air names: the entry node for %s has %lu reference(s) after the function, no argument list — "
            "nothing named", fname.UTF8String, (unsigned long)erefs.count); return fn->_airNames; }
        NSString *argsRef = [erefs[1] stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"} "]];
        NSString *argsLine = nodes[argsRef]; if (!argsLine) return fn->_airNames;
        NSRange br = [argsLine rangeOfString:@"!{"]; if (br.location == NSNotFound) return fn->_airNames;
        NSArray *refs = [[[argsLine substringFromIndex:br.location + 2] stringByReplacingOccurrencesOfString:@"}" withString:@""] componentsSeparatedByString:@", "];
        for (NSString *ref0 in refs) {
            NSString *ref = [ref0 stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            NSString *line = nodes[ref]; if (!line) continue;
            NSString *kind = nil;
            if ([line rangeOfString:@"!\"air.buffer\""].location != NSNotFound || [line rangeOfString:@"!\"air.indirect_buffer\""].location != NSNotFound) kind = @"buffer";
            else if ([line rangeOfString:@"!\"air.texture\""].location != NSNotFound) kind = @"texture";
            else if ([line rangeOfString:@"!\"air.sampler\""].location != NSNotFound) kind = @"sampler";
            else continue;
            NSInteger loc = nvmtl_air_i32_after(line, @"air.location_index");
            NSString *name = nvmtl_air_quoted_after(line, @"air.arg_name", 0);
            if (loc < 0 || !name) continue;
            NSString *k = [NSString stringWithFormat:@"%@:%ld", kind, (long)loc];
            args[k] = name;
            NSString *tn = nvmtl_air_quoted_after(line, @"air.arg_type_name", 0); if (tn) types[k] = tn;
            if ([kind isEqualToString:@"buffer"]) {
                NSString *st = nvmtl_air_node_after(line, @"air.struct_type_info", 0, NULL);
                if (st) nvmtl_air_walk_struct(nodes, st, [NSString stringWithFormat:@"%ld", (long)loc], members, types, [NSMutableSet new]);
                if (st) nvmtl_air_plain_struct(nodes, st, loc, plain);
            }
        }
        NSUInteger np = 0; for (NSArray *pm in plain.allValues) np += pm.count;
        nvlog("air names: %s — %lu argument(s), %lu struct member(s) named, %lu plain-struct member(s)", fname.UTF8String, (unsigned long)args.count, (unsigned long)members.count, (unsigned long)np);
        return fn->_airNames;
    }
}

NSUInteger nvmtl_air_max_tg(BigSurfMTLFunction *fn)
{
    NSString *ll = fn ? fn->_air : nil, *fname = fn ? fn->_fname : nil;
    if (!ll.length || !fname.length) return 0;
    for (NSString *needle in @[[NSString stringWithFormat:@"@%@, ", fname], [NSString stringWithFormat:@"@\"%@\", ", fname]])
    for (NSRange r = NSMakeRange(0, ll.length);;) {
        NSRange m = [ll rangeOfString:needle options:NSLiteralSearch range:r];
        if (m.location == NSNotFound) break;
        NSRange ln = [ll lineRangeForRange:m];
        r = NSMakeRange(NSMaxRange(ln), ll.length - NSMaxRange(ln));
        if ([ll characterAtIndex:ln.location] != '!' || [ll rangeOfString:@" = !{" options:NSLiteralSearch range:ln].location == NSNotFound) continue;
        NSString *tail = [ll substringWithRange:NSMakeRange(NSMaxRange(m), NSMaxRange(ln) - NSMaxRange(m))];
        NSArray *refs = [[tail stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"}\r\n "]] componentsSeparatedByString:@", "];
        for (NSUInteger k = 2; k < refs.count; k++) {
            NSString *want = [NSString stringWithFormat:@"\n%@ = !{!\"air.max_work_group_size\", i32 ", refs[k]];
            NSRange a = [ll rangeOfString:want options:NSLiteralSearch];
            if (a.location != NSNotFound)
                return (NSUInteger)MAX(0, [[ll substringWithRange:NSMakeRange(NSMaxRange(a), MIN((NSUInteger)12, ll.length - NSMaxRange(a)))] integerValue]);
        }
        return 0;
    }
    return 0;
}

NSArray<NSDictionary *> *nvmtl_argbuf_fields(BigSurfMTLFunction *function, NSUInteger ownerBufferIndex)
{
    NSDictionary *refl = nvmtl_function_reflection(function);
    if (!refl) return nil;
    NSString *name = function->_fname;
    NSArray *all = refl[@"argument_buffer_fields"];
    if (![all isKindOfClass:[NSArray class]]) return nil;
    NSMutableArray *mine = [NSMutableArray new];
    for (NSDictionary *f in all)
        if ([f[@"buffer_index"] unsignedLongValue] == ownerBufferIndex) [mine addObject:f];
    nvlog("argument encoder: %s buffer(%lu) has %lu field(s)", name.UTF8String, (unsigned long)ownerBufferIndex, (unsigned long)mine.count);
    return mine;
}

// The tokens of one AIR metadata tuple `!N = !{a, b, ...}`, commas inside quoted strings kept
// (`!"texture2d<float, sample>"` is one token).
static NSArray<NSString *> *nvmtl_air_tuple_tokens(NSString *line)
{
    NSRange br = line ? [line rangeOfString:@"!{"] : NSMakeRange(NSNotFound, 0);
    if (br.location == NSNotFound) return @[];
    NSMutableArray *tok = [NSMutableArray array]; NSMutableString *cur = [NSMutableString string]; BOOL q = NO;
    for (NSUInteger i = br.location + 2; i < line.length; i++) {
        unichar c = [line characterAtIndex:i];
        if (c == '"') q = !q;
        if (!q && (c == ',' || c == '}')) {
            NSString *t = [cur stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            if (t.length) [tok addObject:t];
            [cur setString:@""];
            if (c == '}') break;
            continue;
        }
        [cur appendFormat:@"%C", c];
    }
    return tok;
}
// One `air.struct_type_info` tuple: members of `i32 offset, i32 size, i32 count, !"type", !"name",
// !"air.indirect_argument", leaf`. A leaf is either a node with the member's `air.location_index` (its [[id]] inside the
// struct), or, for a nested struct - whose member starts with `!"air.struct_type_info", !child` - `i32 id`, the
// struct's own [[id]]. An encoder addresses a nested member by its struct's id plus its id inside the struct, at the
// struct's offset plus its own (Metal numbers ImageIO's xdr::colorTransformIn trc.lut 11 at byte 64 this way).
static void nvmtl_air_argbuf_walk(NSDictionary *nodes, NSString *node, NSUInteger baseId, NSUInteger baseOff, NSUInteger depth,
                                  NSUInteger bufferIndex, NSMutableArray *out)
{
    if (depth > 16) return;
    NSArray<NSString *> *tok = nvmtl_air_tuple_tokens(nodes[node]);
    for (NSUInteger i = 0; i < tok.count; ) {
        NSString *child = nil; NSUInteger j = i;
        if ([tok[j] isEqualToString:@"!\"air.struct_type_info\""] && j + 1 < tok.count) { child = tok[j + 1]; j += 2; }
        if (j + 6 >= tok.count || ![tok[j] hasPrefix:@"i32 "] || ![tok[j + 1] hasPrefix:@"i32 "] || ![tok[j + 2] hasPrefix:@"i32 "]
            || ![tok[j + 3] hasPrefix:@"!\""] || ![tok[j + 4] hasPrefix:@"!\""] || tok[j + 4].length < 3 || ![tok[j + 4] hasSuffix:@"\""]
            || ![tok[j + 5] isEqualToString:@"!\"air.indirect_argument\""]) {
            i++; continue;
        }
        const NSUInteger off = (NSUInteger)[[tok[j] substringFromIndex:4] integerValue], size = (NSUInteger)[[tok[j + 1] substringFromIndex:4] integerValue];
        NSString *ref = tok[j + 6], *name = [tok[j + 4] substringWithRange:NSMakeRange(2, tok[j + 4].length - 3)];
        if (child) {
            if ([ref hasPrefix:@"i32 "]) nvmtl_air_argbuf_walk(nodes, child, baseId + (NSUInteger)[[ref substringFromIndex:4] integerValue],
                                                               baseOff + off, depth + 1, bufferIndex, out);
        } else if ([ref hasPrefix:@"!"]) {
            NSString *leaf = nodes[ref]; NSInteger rel = leaf ? nvmtl_air_i32_after(leaf, @"air.location_index") : -1;
            NSString *kind = [leaf rangeOfString:@"!\"air.indirect_constant\""].location != NSNotFound ? @"constant"
                           : [leaf rangeOfString:@"!\"air.texture\""].location != NSNotFound ? @"texture"
                           : [leaf rangeOfString:@"!\"air.sampler\""].location != NSNotFound ? @"sampler" : @"other";
            if (rel >= 0)
                [out addObject:@{ @"buffer_index": @(bufferIndex), @"argument_index": @(baseId + (NSUInteger)rel), @"field_offset": @(baseOff + off),
                                  @"size": @(size), @"kind": kind, @"name": name }];
        }
        i = j + 7;
    }
}
// Every member of the argument buffer at [[buffer(bufferIndex)]] as the function's AIR declares it, nested structs
// flattened, and the buffer's size and alignment. The translator's argument_buffer_fields carry only the resources
// a shader reaches; Metal's encoder also covers the constants and the nested structs (ImageIO's HDR converter sizes
// and fills xdr::colorTransformIn, which has no top-level resource, through it).
NSArray<NSDictionary *> *nvmtl_air_argbuf_layout(BigSurfMTLFunction *fn, NSUInteger bufferIndex, NSUInteger *size, NSUInteger *align)
{
    if (size) *size = 0;
    if (align) *align = 0;
    NSString *ll = fn ? fn->_air : nil, *fname = fn ? fn->_fname : nil;
    if (!ll.length || !fname.length) return @[];
    NSMutableDictionary *nodes = [NSMutableDictionary new]; NSString *entryLine = nil; NSRange er = NSMakeRange(NSNotFound, 0);
    NSArray *needles = @[[NSString stringWithFormat:@"@%@, ", fname], [NSString stringWithFormat:@"@\"%@\", ", fname]];
    for (NSString *line in [ll componentsSeparatedByString:@"\n"]) {
        if (![line hasPrefix:@"!"]) continue;
        NSRange eq = [line rangeOfString:@" = !{"]; if (eq.location == NSNotFound) continue;
        nodes[[line substringToIndex:eq.location]] = line;
        if (!entryLine && [line rangeOfString:@"air."].location == NSNotFound)
            for (NSString *needle in needles) { NSRange r = [line rangeOfString:needle]; if (r.location != NSNotFound) { entryLine = line; er = r; break; } }
    }
    if (!entryLine) return @[];
    NSArray *erefs = [[entryLine substringFromIndex:NSMaxRange(er)] componentsSeparatedByString:@", "];
    if (erefs.count < 2) return @[];
    NSString *argsRef = [erefs[1] stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"} "]];
    NSMutableArray *out = [NSMutableArray array];
    for (NSString *ref in nvmtl_air_tuple_tokens(nodes[argsRef])) {
        NSString *line = nodes[ref];
        if ([line rangeOfString:@"!\"air.indirect_buffer\""].location == NSNotFound) continue;
        if (nvmtl_air_i32_after(line, @"air.location_index") != (NSInteger)bufferIndex) continue;
        if (size) *size = (NSUInteger)MAX(0, nvmtl_air_i32_after(line, @"air.arg_type_size"));
        if (align) *align = (NSUInteger)MAX(0, nvmtl_air_i32_after(line, @"air.arg_type_align_size"));
        NSString *st = nvmtl_air_node_after(line, @"air.struct_type_info", 0, NULL);
        if (st) nvmtl_air_argbuf_walk(nodes, st, 0, 0, 0, bufferIndex, out);
        break;
    }
    return out;
}

NSArray<NSDictionary *> *nvmtl_embedded_bindings(BigSurfMTLFunction *function)
{
    if (!function) return nil;
    @synchronized (function) {
        if (function->_embedded) return function->_embedded;
        const char *who = function->_fname.UTF8String ?: "?";
        NSString *ll = function->_air, *stage = function->_stage;
        if (!ll || !stage.length) {
            nvlog("embedded: %s has no AIR to reflect — its argument-buffer resources CANNOT be resolved", who);
            function->_embedded = @[];
            return function->_embedded;
        }
        if (!nvmtl_xlate_ready() || !xlate_refl) {
            nvlog("embedded: no reflection in this translator — %s's argument-buffer resources CANNOT be resolved", who);
            function->_embedded = @[];
            return function->_embedded;
        }
        // #110: parsed once per function (nvmtl_function_reflection keeps it), not again here and in the static samplers.
        NSDictionary *refl = nvmtl_function_reflection(function);
        if (!refl) {
            nvlog("embedded: reflection for %s FAILED (see the reflection line) — resources NOT resolved", who);
            function->_embedded = @[];
            return function->_embedded;
        }
        NSArray *all = refl[@"bindings"];
        NSMutableArray *mine = [NSMutableArray new];
        if ([all isKindOfClass:[NSArray class]]) {
            for (NSDictionary *b in all) {
                if (![b isKindOfClass:[NSDictionary class]]) continue;
                NSString *kind = b[@"kind"];
                if ([kind isEqualToString:@"EmbeddedArgBufferTexture"] ||
                    [kind isEqualToString:@"EmbeddedArgBufferSampler"]) [mine addObject:b];
            }
        } else {
            nvlog("embedded: reflection for %s has no bindings array — resources NOT resolved", who);
        }
        if (mine.count) nvlog("embedded: %s reaches %lu resource(s) through argument buffers", who, (unsigned long)mine.count);
        function->_embedded = mine;
        return function->_embedded;
    }
}

NSData *nvmtl_translate_variant_uncached(BigSurfMTLFunction *fn, NSDictionary *states, NSDictionary *tgLen, NSString **err) {
    if (!states.count && !tgLen.count) return fn->_spirv;
    if (!fn->_air || !nvmtl_xlate_ready()) { if(err)*err=@"specialization has no AIR or translator";return nil; }
    if (states.count && !xlate_sampler) { if(err)*err=@"sampler specialization has no translator";return nil; }
    if (tgLen.count && !xlate_tglen) { if(err)*err=@"this translator cannot size threadgroup memory";return nil; }
    uint32_t lens[32] = {0}; uint32_t high = 0;
    for (NSString *k in tgLen) {
        NSInteger idx = k.integerValue; NSUInteger len = [tgLen[k] unsignedIntegerValue];
        if (idx < 0 || idx >= 32) { nvlog("threadgroup index %ld is outside 0..31 — IGNORED", (long)idx); continue; }
        lens[idx] = (uint32_t)len; if ((uint32_t)idx + 1 > high) high = (uint32_t)idx + 1;
    }
    if (high && xlate_tglen) xlate_tglen(lens, high);
    NSData *data = nil; uint8_t *out=NULL; size_t len=0; char e[1024]={0};
    if (states.count) {
        NSData *json=[NSJSONSerialization dataWithJSONObject:@{@"samplers":states,@"constants":fn->_fc ?: @{}} options:NSJSONWritingSortedKeys error:NULL];
        NSString *s=[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
        if(xlate_sampler(fn->_air.UTF8String,fn->_stage.UTF8String,s.UTF8String,&out,&len,e,sizeof e)) { if(err)*err=@(e); }
        else { data=[NSData dataWithBytes:out length:len]; xlate_free(out,len); }
    } else if (fn->_fc.count) {
        if (!xlate_fc) { if(err)*err=@"this translator has no nvmtl_translate_fc \u2014 rebuild nvmtl_translate"; return nil; }
        NSUInteger capacity = fn->_fc.count;
        __attribute__((objc_precise_lifetime)) NSMutableData *packed = nvmtl_fc_storage(capacity);
        uint32_t *idx = packed.mutableBytes, *sz = idx ? idx + capacity : NULL;
        const uint8_t **pay = sz ? (const uint8_t **)(sz + capacity) : NULL;
        uint8_t (*bytes)[16] = pay ? (uint8_t (*)[16])(pay + capacity) : NULL; size_t nfc = 0;
        if (!packed) { if(err)*err=@"function constant variant allocation failed"; if (high && xlate_tglen) xlate_tglen(NULL, 0); return nil; }
        for (NSString *k in fn->_fc) {
            NSArray *a = fn->_fc[k];
            if (![a isKindOfClass:[NSArray class]] || a.count == 0 || a.count > 16) {
                if(err)*err=[NSString stringWithFormat:@"function constant %@ cannot be carried into the threadgroup variant", k];
                if (high && xlate_tglen) xlate_tglen(NULL, 0);
                return nil;
            }
            idx[nfc] = (uint32_t)k.integerValue; sz[nfc] = (uint32_t)a.count;
            for (NSUInteger j = 0; j < a.count; j++) bytes[nfc][j] = (uint8_t)[a[j] unsignedCharValue];
            pay[nfc] = bytes[nfc]; nfc++;
            if (getenv("NVMTL_ZPROBE")) {
                static const char *FH = "0123456789abcdef";
                char fx[40]; size_t fn2 = 0;
                for (uint32_t q = 0; q < sz[nfc-1] && q < 16; q++) {
                    fx[fn2++] = FH[bytes[nfc-1][q] >> 4]; fx[fn2++] = FH[bytes[nfc-1][q] & 15];
                }
                fx[fn2] = 0;
                nvlog("ZFC idx %-4u size %-2u bytes %s", idx[nfc-1], sz[nfc-1], fx);
            }
        }
        if(xlate_fc(fn->_air.UTF8String,fn->_stage.UTF8String,idx,sz,pay,nfc,&out,&len,e,sizeof e)) { if(err)*err=@(e); }
        else { data=[NSData dataWithBytes:out length:len]; xlate_free(out,len);
               nvlog("threadgroup variant: %s re-specialized with %zu constant(s) -> %lu B",
                     fn->_fname.UTF8String, nfc, (unsigned long)data.length); }
    } else {
        if(xlate(fn->_air.UTF8String,fn->_stage.UTF8String,&out,&len,e,sizeof e)) { if(err)*err=@(e); }
        else { data=[NSData dataWithBytes:out length:len]; xlate_free(out,len); }
    }
    if (high && xlate_tglen) xlate_tglen(NULL, 0);
    return data;
}

NSData *nvmtl_translate_variant(BigSurfMTLFunction *fn, NSDictionary *states, NSDictionary *tgLen, NSString **err) {
    if (!states.count && !tgLen.count) return fn->_spirv;
    if (!fn->_air || !nvmtl_xlate_ready()) return nvmtl_translate_variant_uncached(fn,states,tgLen,err);
    NSDictionary *config=@{@"stage":fn->_stage ?: @"",@"entry":fn->_fname ?: @"",
        @"constants":fn->_fc ?: @{},@"samplers":states ?: @{},@"threadgroup":tgLen ?: @{}};
    NSData *json=[NSJSONSerialization dataWithJSONObject:config options:NSJSONWritingSortedKeys error:NULL];
    BigSurfMTLAirDigest *airDigest=nvmtl_air_state(fn->_air);
    if(!json || !airDigest)return nvmtl_translate_variant_uncached(fn,states,tgLen,err);
    NSString *path=nvmtl_spvcache_path_air(airDigest,json,@"variant1");
    if(!path)return nvmtl_translate_variant_uncached(fn,states,tgLen,err);   // no writable cache folder in this process
    const uint64_t t0=nvmtl_now_ns(); const uint64_t c0 = NVMTL_CPU_NS();uint8_t key[8];nvmtl_key8(path,key);
    NSData *mem=[nvmtl_memo() objectForKey:path];
    if(mem){nvmtl_touch_file(path.fileSystemRepresentation);bs_trace_compile(NVMTL_CL_VARIANT,1,nvmtl_now_ns()-t0,key, c0);return mem;}
    int src=0;NSData *hit=nvmtl_cache_read(path,"spvcache",nvmtl_store_accept_spirv,&src);
    if(hit){[nvmtl_memo() setObject:hit forKey:path cost:hit.length];nvlog("variant cache: hit %s",fn->_fname.UTF8String);bs_trace_compile(NVMTL_CL_VARIANT,src,nvmtl_now_ns()-t0,key, c0);return hit;}
    NSData *result=nvmtl_translate_variant_uncached(fn,states,tgLen,err);
    if(result){if(nvmtl_is_spirv(result))[nvmtl_memo() setObject:result forKey:path cost:result.length];if(path)nvmtl_cache_io_write(path.fileSystemRepresentation,result.bytes,result.length);nvlog("variant cache: miss %s stored=%d",fn->_fname.UTF8String,path!=nil);
               nvmtl_recipe_spool_variant(fn,states,tgLen);}
    bs_trace_compile(NVMTL_CL_VARIANT,0,nvmtl_now_ns()-t0,key, c0);
    return result;
}

NSData *nvmtl_translate_samplers(BigSurfMTLFunction *fn, NSDictionary *states, NSString **err) {
    if (nvmtl_blob_kind(fn->_spirv.bytes, fn->_spirv.length) == NVMTL_BLOB_CONTAINER) {   // #105 N6.3: a variant is SPIR-V, whole
        NSData *s = nvmtl_route_spirv_module(fn, err);
        if (!s || !states.count) return s;
    }
    if (!states.count) return fn->_spirv;
    if (!fn->_air || !nvmtl_xlate_ready() || !xlate_sampler) { if(err)*err=@"sampler specialization has no AIR or translator";return nil; }
    NSData *json=[NSJSONSerialization dataWithJSONObject:@{@"samplers":states,@"constants":fn->_fc ?: @{}} options:NSJSONWritingSortedKeys error:NULL];
    NSString *s=[[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    uint8_t *out=NULL;size_t len=0;char e[1024]={0};const uint64_t t0=nvmtl_now_ns(); const uint64_t c0 = NVMTL_CPU_NS();
    // Disk cache (kind samp1, the pattern of the variant cache): the render sampler variant was translated again at its
    // first draw in every process and boot.
    NSData *kj=[NSJSONSerialization dataWithJSONObject:@{@"stage":fn->_stage ?: @"",@"samplers":states,@"constants":fn->_fc ?: @{}} options:NSJSONWritingSortedKeys error:NULL];
    BigSurfMTLAirDigest *airDigest=kj?nvmtl_air_state(fn->_air):nil;
    NSString *path=airDigest?nvmtl_spvcache_path_air(airDigest,kj,@"samp1"):nil;
    uint8_t key[8];nvmtl_key8(path,key);int src=0;
    NSData *hit=nvmtl_cache_read(path,"spvcache",nvmtl_store_accept_spirv,&src);
    if(hit){bs_trace_compile(NVMTL_CL_SAMPLER,src,nvmtl_now_ns()-t0,key, c0);return hit;}
    if(xlate_sampler(fn->_air.UTF8String,fn->_stage.UTF8String,s.UTF8String,&out,&len,e,sizeof e)) {if(err)*err=@(e);return nil;}
    NSData *data=[NSData dataWithBytes:out length:len];xlate_free(out,len);
    if(path && nvmtl_is_spirv(data))nvmtl_cache_io_write(path.fileSystemRepresentation,data.bytes,data.length);
    bs_trace_compile(NVMTL_CL_SAMPLER,0,nvmtl_now_ns()-t0,key, c0);return data;
}

#pragma mark - address lowering disk cache, shader fill
// NVMTL_AL_SALT: build.py's SHA-256 of nvmtl_addr_post.h and the three SPIR-V passes it includes, the plugin code
// that shapes a lowered module (PLAN-rest R2). A plugin build that changes none of them keeps the al2 files.
#ifndef NVMTL_AL_SALT
#error "NVMTL_AL_SALT is not defined: build the plugin with build.py"
#endif
// Name of the al2 file: SHA-256("al2" | NVMTL_AL_SALT | flags and environment bits | module) under the translator tag.
NSString *nvmtl_lowered_path(const void *data, size_t len, uint32_t variant) {
    CC_SHA256_CTX c; CC_SHA256_Init(&c);
    static const char salt[] = NVMTL_AL_SALT;
    CC_SHA256_Update(&c, "al2", 3); CC_SHA256_Update(&c, salt, sizeof salt - 1); CC_SHA256_Update(&c, &variant, 4);
    for (size_t off = 0; off < len; off += 1u << 30) CC_SHA256_Update(&c, (const char *)data + off, (CC_LONG)MIN((size_t)1u << 30, len - off));
    unsigned char h[CC_SHA256_DIGEST_LENGTH]; CC_SHA256_Final(h, &c);
    return nvmtl_spvcache_path_digest(h, @"al2");
}
// File = lowered module, then the 16 info bytes; a file without SPIR-V magic is a miss.
NSData *nvmtl_lowered_get(NSString *path, uint32_t info[4], int *source) {
    *source = 0;
    NSData *d = path ? nvmtl_cache_read(path, "spvcache", nvmtl_store_accept_spirv, source) : nil;
    if (!d || d.length < 36) { *source = 0; return nil; }
    if (*source == 1) nvmtl_touch_file(path.fileSystemRepresentation);   // R2-W: the trimmer's and the warm's age order
    memcpy(info, (const uint8_t *)d.bytes + d.length - 16, 16);
    return [d subdataWithRange:NSMakeRange(0, d.length - 16)];
}
// R2-W: WindowServer reads its cache files used in the last 3 days once, newest first, on a utility thread: up to
// 256 MB of its SPIR-V cache, then up to 64 MB of the Mesa cache the process uses. Every other process: nothing.
static uint64_t nvmtl_cache_warm_read(nvmtl_warm_list *l, size_t n, uint8_t *buf, size_t len) {
    uint64_t got = 0;
    for (size_t i = 0; i < n; i++) {
        const int fd = open(l->e[i].path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        for (ssize_t r; (r = read(fd, buf, len)) > 0 || (r < 0 && errno == EINTR); ) if (r > 0) got += (uint64_t)r;
        close(fd);
    }
    return got;
}
static void nvmtl_cache_warm(void) {
    const char *me = getprogname();
    if (!me || strcmp(me, "WindowServer")) return;
    NSString *spv = nvmtl_spvcache_dir();
    char mesa[PATH_MAX] = "";
    const char *root = getenv("MESA_SHADER_CACHE_DIR"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    if (!home) { const struct passwd *pw = getpwuid(getuid()); home = pw ? pw->pw_dir : NULL; }
    if (root) snprintf(mesa, sizeof mesa, "%s", root);
    else if (xdg) snprintf(mesa, sizeof mesa, "%s", xdg);
    else if (home) snprintf(mesa, sizeof mesa, "%s/.cache", home);
    char *spvdir = spv ? strdup(spv.fileSystemRepresentation) : NULL, *mesadir = strdup(mesa);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const time_t now = time(NULL), age = 3 * 24 * 3600;
        uint8_t *buf = (uint8_t *)malloc(1u << 20);
        nvmtl_warm_list a = { 0 }, b = { 0 };
        uint64_t read_a = 0, read_b = 0;
        size_t na = 0, nb = 0;
        if (buf && spvdir) {
            nvmtl_warm_list_dir(&a, spvdir, 0);
            na = nvmtl_warm_select(&a, now, age, 256ull << 20, NULL);
            read_a = nvmtl_cache_warm_read(&a, na, buf, 1u << 20);
        }
        if (buf && mesadir && mesadir[0]) {
            static const char *const names[] = { "mesa_shader_cache", "mesa_shader_cache_sf", "mesa_shader_cache_db" };
            for (int i = 0; i < 3; i++) {
                char d[PATH_MAX];
                if (snprintf(d, sizeof d, "%s/%s", mesadir, names[i]) < (int)sizeof d) nvmtl_warm_list_dir(&b, d, 1);
            }
            nb = nvmtl_warm_select(&b, now, age, 64ull << 20, NULL);
            read_b = nvmtl_cache_warm_read(&b, nb, buf, 1u << 20);
        }
        nvlog("cache warm: %zu files %.1f MiB in %.1f ms (spvcache %zu of %zu files %.1f MiB, mesa %s %zu of %zu files %.1f MiB)",
              na + nb, (double)(read_a + read_b) / 1048576.0, (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6,
              na, a.n, (double)read_a / 1048576.0, mesadir ? mesadir : "?", nb, b.n, (double)read_b / 1048576.0);
        nvmtl_warm_list_free(&a); nvmtl_warm_list_free(&b); free(buf); free(spvdir); free(mesadir);
    });
}
void nvmtl_lowered_put(NSString *path, NSData *module, const uint32_t info[4]) {
    if (!nvmtl_is_spirv(module)) return;
    NSMutableData *d = [module mutableCopy]; [d appendBytes:info length:16];
    nvmtl_cache_io_write(path.fileSystemRepresentation, d.bytes, d.length);
}
// For bigsurf-shaderfill's stamp: the SPIR-V cache tag this plugin computes for its translator.
const char *nvmtl_translator_tag(void) { (void)nvmtl_xlate_ready(); return gXlateTag; }
// bigsurf-shaderfill: replays one recipe through the calls the recording process made, so every result lands under the
// key that process computes. 1 done, 0 failed for good (library or function changed, translator error). Single-threaded.
static int nvmtl_fill_replay_one(id<MTLDevice> device, const nvmtl_recipe *r, char *why, size_t whyLen) {
    static NSMutableDictionary<NSString *, id> *libs;
    @autoreleasepool {
        if (!libs) libs = [NSMutableDictionary new];
        // A recorded library, opened once, whose digest still matches the recipe's; nil and why otherwise.
        id (^open_lib)(const char *, const uint8_t *) = ^id(const char *path, const uint8_t *sha) {
            NSString *libraryPath = @(path);
            id l = libs[libraryPath];
            if (!l) {
                NSError *e = nil;
                l = [device newLibraryWithURL:[NSURL fileURLWithPath:libraryPath] error:&e];
                if (!l) { snprintf(why, whyLen, "library: %s", e.localizedDescription.UTF8String ?: "?"); return nil; }
                libs[libraryPath] = l;
            }
            NSString *origin = nil; NSData *key = nil;
            if (![l isKindOfClass:[BigSurfMTLLibrary class]] || !nvmtl_library_origin(l, &origin, &key) || key.length != 32 ||
                memcmp(key.bytes, sha, 32)) { snprintf(why, whyLen, "library %s changed since the recipe", path); return nil; }
            return l;
        };
        BOOL (^same_bitcode)(NSData *, const uint8_t *) = ^BOOL(NSData *b, const uint8_t *sha) {
            uint8_t digest[32];
            if (b) CC_SHA256(b.bytes, (CC_LONG)b.length, digest);
            return b && !memcmp(digest, sha, 32);
        };
        NSString *entry = @(r->entry);
        id lib = open_lib(r->library, r->library_sha);
        if (!lib) return 0;
        if (!same_bitcode([((BigSurfMTLLibrary *)lib)->_fns objectForKey:entry], r->bitcode_sha)) {
            snprintf(why, whyLen, "function changed since the recipe"); return 0; }
        MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
        for (uint32_t i = 0; i < r->n_constants; ++i)
            [cv setConstantValue:r->constants[i].bytes type:(MTLDataType)r->constants[i].type atIndex:r->constants[i].index];
        NSError *e = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:entry constantValues:cv error:&e];
        if (![(id)fn isKindOfClass:[BigSurfMTLFunction class]]) { snprintf(why, whyLen, "function: %s", e.localizedDescription.UTF8String ?: "?"); return 0; }
        if (nvmtl_function_refusal(fn)) { snprintf(why, whyLen, "function: %s", nvmtl_function_refusal(fn).UTF8String); return 0; }   // #891
        if (r->n_linked) {   // #722: the link the recording pipeline made, with its linked functions in its order
            NSMutableArray *cands = [NSMutableArray arrayWithCapacity:r->n_linked];
            for (uint32_t i = 0; i < r->n_linked; ++i) {
                const nvmtl_recipe_linked *l = &r->linked[i];
                id ll = open_lib(l->library, l->library_sha);
                if (!ll) return 0;
                if (!same_bitcode(nvmtl_library_bitcode(ll, @(l->function)), l->bitcode_sha)) {
                    snprintf(why, whyLen, "linked function %s changed since the recipe", l->function); return 0; }
                MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
                fd.name = @(l->function);
                if (strcmp(l->symbol, l->function)) fd.specializedName = @(l->symbol);
                id<MTLFunction> lf = [ll newFunctionWithDescriptor:fd error:&e];
                if (!lf) { snprintf(why, whyLen, "linked function %s: %s", l->function, e.localizedDescription.UTF8String ?: "?"); return 0; }
                [cands addObject:lf];
            }
            MTLLinkedFunctions *lfs = [MTLLinkedFunctions linkedFunctions]; lfs.functions = cands;
            if (!nvmtl_link_stage(fn, lfs, nil, &e)) { snprintf(why, whyLen, "link: %s", e.localizedDescription.UTF8String ?: "?"); return 0; }
        }
        if (r->kind == NVMTL_RECIPE_VARIANT) {
            NSDictionary *st = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:r->state length:r->state_len] options:0 error:NULL];
            NSDictionary *samplers = [st isKindOfClass:[NSDictionary class]] ? st[@"samplers"] : nil, *tg = [st isKindOfClass:[NSDictionary class]] ? st[@"threadgroup"] : nil;
            if (![samplers isKindOfClass:[NSDictionary class]] || ![tg isKindOfClass:[NSDictionary class]]) { snprintf(why, whyLen, "variant state"); return 0; }
            NSString *err = nil;
            if (!nvmtl_translate_variant((BigSurfMTLFunction *)fn, samplers, tg, &err)) { snprintf(why, whyLen, "variant: %s", err.UTF8String ?: "?"); return 0; }
        }
        return 1;
    }
}
// The stores the replay queued are on disk when it returns, so shaderfill finds every file.
int nvmtl_fill_replay(id<MTLDevice> device, const nvmtl_recipe *r, char *why, size_t whyLen) {
    const int done = nvmtl_fill_replay_one(device, r, why, whyLen);
    nvmtl_cache_io_drain();
    return done;
}

#pragma mark - batch 32: visible-function linking
static NSError *nvmtl_link_err(NSString *m) {
    /* "FAILED" keeps this line in the release syslog (nvmtl_log_failure): a refused link makes the caller's
     * pipeline nil, and RenderBox only reports that as a <private> "precondition failure". */
    nvlog("link FAILED: %s", m.UTF8String);
    return [NSError errorWithDomain:@"NVMTL" code:4 userInfo:@{NSLocalizedDescriptionKey: m}];
}

/* MTLFunctionDescriptor.specializedName renames the function it creates, and a linked caller then refers
 * to it by that new name. RenderBox does exactly this for every custom shader: it asks for IconRendering's
 * glassHighlight_v1 / glow_v1 / sdfFill_v1 / shapeAwareGradientMask_v1 / clampToEdges_v1 (and its own
 * distanceGradient_v1 ...) with specializedName "custom_fn" and links it as a privateFunction into
 * primitive_/accumulator_/filter_custom_fragment and custom_effect_fragment, whose AIR references
 * !"custom_fn". The AIR we keep still defines @glassHighlight_v1, and the translator's validate_linkage()
 * refuses any symbol its module does not define ("linked module does not define authored visible function
 * reference \"custom_fn\""), so every such pipeline failed and the icon effect was never drawn.
 * These helpers mirror linked_functions.rs llvm_global()/module_defines(). */
static BOOL nvmtl_llvm_plain_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$' || c == '-';
}
static NSString *nvmtl_llvm_global_name(NSString *sym) {
    const char *s = sym.UTF8String;
    if (!s || !*s) return nil;
    BOOL plain = YES;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '\n' || *p == '\r') return nil;
        if (!nvmtl_llvm_plain_char(*p)) plain = NO;
    }
    if (plain) return [@"@" stringByAppendingString:sym];
    NSString *q = [[sym stringByReplacingOccurrencesOfString:@"\\" withString:@"\\5C"] stringByReplacingOccurrencesOfString:@"\"" withString:@"\\22"];
    return [NSString stringWithFormat:@"@\"%@\"", q];
}
static BOOL nvmtl_air_defines(NSString *ll, NSString *sym) {
    NSString *g = nvmtl_llvm_global_name(sym);
    if (!g || !ll.length) return NO;
    NSString *call = [g stringByAppendingString:@"("];
    __block BOOL found = NO;
    [ll enumerateLinesUsingBlock:^(NSString *line, BOOL *stop) {
        NSUInteger i = 0, n = line.length;
        while (i < n && ([line characterAtIndex:i] == ' ' || [line characterAtIndex:i] == '\t')) i++;
        if (n - i > 7 && [line compare:@"define " options:NSLiteralSearch range:NSMakeRange(i, 7)] == NSOrderedSame &&
            [line rangeOfString:call options:NSLiteralSearch].location != NSNotFound) { found = YES; *stop = YES; }
    }];
    return found;
}
/* Every whole-token use of global `from` (definition, calls, metadata such as !air.visible) becomes `to`.
 * nil when `to` is already a global of this module (nothing is renamed then). */
static NSString *nvmtl_air_rename_global(NSString *ll, NSString *from, NSString *to) {
    NSString *gf = nvmtl_llvm_global_name(from), *gt = nvmtl_llvm_global_name(to);
    if (!gf || !gt || !ll.length) return nil;
    BOOL quoted = [gf hasPrefix:@"@\""];
    NSMutableString *outs = [NSMutableString stringWithCapacity:ll.length + 64];
    NSUInteger pos = 0, n = ll.length, hits = 0;
    for (;;) {
        NSRange r = [ll rangeOfString:gf options:NSLiteralSearch range:NSMakeRange(pos, n - pos)];
        if (r.location == NSNotFound) break;
        NSUInteger end = NSMaxRange(r);
        unichar next = end < n ? [ll characterAtIndex:end] : 0;
        BOOL whole = quoted || end >= n || next >= 128 || !nvmtl_llvm_plain_char((unsigned char)next);
        [outs appendString:[ll substringWithRange:NSMakeRange(pos, r.location - pos)]];
        [outs appendString:whole ? gt : gf];
        if (whole) hits++;
        pos = end;
    }
    if (!hits) return nil;
    [outs appendString:[ll substringFromIndex:pos]];
    if (nvmtl_air_defines(ll, to)) return nil;
    return outs;
}
/* The AIR a linked function contributes, under the name its callers use. */
static NSString *nvmtl_link_candidate_air(BigSurfMTLFunction *cf, NSString **nameOut) {
    NSString *air = cf->_air, *name = cf->_fname;
    if (cf->_specName.length && cf->_fname.length && ![cf->_specName isEqualToString:cf->_fname]) {
        if (nvmtl_air_defines(air, cf->_specName)) name = cf->_specName;
        else {
            NSString *renamed = nvmtl_air_defines(air, cf->_fname) ? nvmtl_air_rename_global(air, cf->_fname, cf->_specName) : nil;
            if (renamed) { air = renamed; name = cf->_specName;
                nvlog("link: \"%s\" renamed to its specializedName \"%s\"", cf->_fname.UTF8String, cf->_specName.UTF8String); }
            else nvlog("link: specializedName \"%s\" of \"%s\" could not be applied - FAILED to rename its AIR", cf->_specName.UTF8String, cf->_fname.UTF8String);
        }
    }
    if (nameOut) *nameOut = name;
    return air;
}
id<MTLFunction> nvmtl_link_kernel(MTLComputePipelineDescriptor *d, NSError **err)
{
    return nvmtl_link_stage(d.computeFunction, d.linkedFunctions, d.preloadedLibraries, err);
}

#pragma mark - batch 41: dynamic libraries
@interface BigSurfMTLDynamicLibrary : NSObject <MTLDynamicLibrary> { @public BigSurfMTLLibrary *_lib; NSString *_installName, *_label; }
- (dispatch_data_t)airData NS_RETURNS_RETAINED;
@end
static char kNVMTLCompileDylibs;
static char kNVMTLRenderVert, kNVMTLRenderFrag;

static BOOL nvmtl_mtlb_dynamic(NSData *raw, NSString **nameOut, NSArray<NSString *> **importsOut)
{
    if (nameOut) *nameOut = nil;
    if (importsOut) *importsOut = @[];
    const uint8_t *b = raw.bytes; NSUInteger n = raw.length;
    if (n < 0x58 || memcmp(b, "MTLB", 4) != 0) return NO;
    uint64_t flo = 0, fls = 0; memcpy(&flo, b + 0x18, 8); memcpy(&fls, b + 0x20, 8);
    if (flo > n || fls > n - flo) return NO;
    NSUInteger pos = (NSUInteger)(flo + fls); uint64_t doff = 0, dsz = 0; BOOL have = NO;
    while (pos + 6 <= n && memcmp(b + pos, "ENDT", 4) != 0) {
        uint16_t len = 0; memcpy(&len, b + pos + 4, 2);
        if (pos + 6 + len > n) return NO;
        if (memcmp(b + pos, "HDYN", 4) == 0 && len == 16) { memcpy(&doff, b + pos + 6, 8); memcpy(&dsz, b + pos + 14, 8); have = YES; }
        pos += 6 + len;
    }
    if (!have) return YES;
    if (doff > n || dsz > n - doff) return NO;
    NSUInteger p = (NSUInteger)doff, end = (NSUInteger)(doff + dsz);
    NSMutableArray<NSString *> *imp = [NSMutableArray new];
    while (p + 6 <= end && memcmp(b + p, "ENDT", 4) != 0) {
        uint16_t len = 0; memcpy(&len, b + p + 4, 2);
        if (p + 6 + len > end) break;
        BOOL isName = memcmp(b + p, "NAME", 4) == 0, isDyn = memcmp(b + p, "DYNL", 4) == 0;
        if ((isName || isDyn) && len > 1 && b[p + 6 + len - 1] == 0) {
            NSString *s = [[NSString alloc] initWithBytes:b + p + 6 length:len - 1 encoding:NSUTF8StringEncoding];
            if (s && isName && nameOut) *nameOut = s;
            if (s && isDyn) [imp addObject:s];
        }
        p += 6 + len;
    }
    if (importsOut) *importsOut = [imp copy];
    return YES;
}

static NSError *nvmtl_b41_err(NSString *m) {
    nvlog("%s", m.UTF8String);
    return [NSError errorWithDomain:@"NVMTL" code:5 userInfo:@{NSLocalizedDescriptionKey: m}];
}

static BigSurfMTLFunction *nvmtl_link_dylibs(BigSurfMTLFunction *fn, NSArray *dylibs, NSError **err)
{
    NSMutableSet<NSString *> *decl = [NSMutableSet new], *def = [NSMutableSet new];
    [fn->_air enumerateLinesUsingBlock:^(NSString *line, BOOL *stop) {
        BOOL isDecl = [line hasPrefix:@"declare"];
        if (!isDecl && ![line hasPrefix:@"define"]) return;
        NSString *s = nvmtl_sym_at(line);
        if (!s.length || [s hasPrefix:@"air."] || [s hasPrefix:@"llvm."]) return;
        [(isDecl ? decl : def) addObject:s];
    }];
    [decl minusSet:def];
    if (!decl.count) return fn;
    if (!xlate_link_ext) { if (err) *err = nvmtl_b41_err(@"dylib: this translator has no nvmtl_link_externs - rebuild nvmtl_translate-merge with patch_xl_extern.py"); return nil; }
    NSMutableArray<BigSurfMTLLibrary *> *libs = [NSMutableArray new];
    NSMutableString *from = [NSMutableString new];
    NSMutableArray *offered = [NSMutableArray arrayWithArray:dylibs ?: @[]];
    NSArray *compiled = fn->_lib ? objc_getAssociatedObject(fn->_lib, &kNVMTLCompileDylibs) : nil;
    [offered addObjectsFromArray:compiled ?: @[]];
    for (id dl in offered) {
        if (![dl isKindOfClass:[BigSurfMTLDynamicLibrary class]]) { [from appendFormat:@" [foreign %@ - skipped]", NSStringFromClass([dl class])]; continue; }
        BigSurfMTLDynamicLibrary *x = dl;
        if (x->_lib && [libs indexOfObjectIdenticalTo:x->_lib] == NSNotFound) { [libs addObject:x->_lib]; [from appendFormat:@" [%@]", x->_installName ?: @"(no installName)"]; }
    }
    NSArray<NSString *> *imports = nil;
    BigSurfMTLLibrary *owner = [fn->_lib isKindOfClass:[BigSurfMTLLibrary class]] ? (BigSurfMTLLibrary *)fn->_lib : nil;
    if (owner) nvmtl_mtlb_dynamic(owner->_raw, NULL, &imports);
    for (NSString *path in imports) {
        BOOL dup = NO;
        for (id dl in offered) if ([dl isKindOfClass:[BigSurfMTLDynamicLibrary class]] && [((BigSurfMTLDynamicLibrary *)dl)->_installName isEqualToString:path]) dup = YES;
        if (dup) continue;
        if (![[NSFileManager defaultManager] fileExistsAtPath:path]) { [from appendFormat:@" [installName %@ NOT ON DISK]", path]; continue; }
        NSError *le = nil;
        id l = [(id<MTLDevice>)gNVMTLMainDevice newLibraryWithURL:[NSURL fileURLWithPath:path] error:&le];
        if ([l isKindOfClass:[BigSurfMTLLibrary class]]) { [libs addObject:l]; [from appendFormat:@" [disk %@]", path]; }
        else [from appendFormat:@" [disk %@ UNREADABLE: %@]", path, le.localizedDescription ?: @"?"];
    }
    NSMutableArray<NSString *> *mods = [NSMutableArray new];
    for (BigSurfMTLLibrary *l in libs) for (NSString *k in l->_airs) { NSString *m = l->_airs[k]; if ([mods indexOfObjectIdenticalTo:m] == NSNotFound) [mods addObject:m]; }
    NSString *want = [[decl.allObjects sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@","];
    size_t n = mods.count;
    const char **mls = calloc(n ? n : 1, sizeof *mls);
    if (!mls) { if (err) *err = nvmtl_b41_err(@"dylib: module table allocation failed"); return nil; }
    for (size_t i = 0; i < n; i++) mls[i] = mods[i].UTF8String;
    uint8_t *out = NULL; size_t len = 0; char e[1024] = {0};
    int rc = xlate_link_ext(fn->_air.UTF8String, mls, n, &out, &len, e, sizeof e);
    free(mls);
    if (rc != 0 || !out) {
        if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"dylib: \"%@\" needs %@ - %s; searched%@", fn->_fname, want, e[0] ? e : "link failed", from.length ? from : @" nothing (no preloadedLibraries, no compile-time libraries, no DYNL)"]);
        return nil;
    }
    NSString *linked = [[NSString alloc] initWithBytes:out length:(len && out[len-1] == 0) ? len - 1 : len encoding:NSUTF8StringEncoding];
    xlate_free(out, len);
    if (!linked) { if (err) *err = nvmtl_b41_err(@"dylib: linked AIR is not UTF-8"); return nil; }
    nvlog("dylib: \"%s\" extern(s) %s resolved from %zu module(s):%s (%lu -> %lu B AIR)", fn->_fname.UTF8String, want.UTF8String, n,
          from.UTF8String, (unsigned long)fn->_air.length, (unsigned long)linked.length);
    BigSurfMTLFunction *df = [BigSurfMTLFunction new];
    df->_spirv = nil; df->_fname = fn->_fname; df->_stage = fn->_stage; df->_air = linked; df->_fc = fn->_fc;
    df->_lib = fn->_lib; df->_fcv = fn->_fcv; df->_specName = fn->_specName; df->_needsLink = YES;
    return df;
}

// IC-2 (PLAN-icons): a link's result by its key (nvmtl_link_key.h), in memory and as an lk2 file in the spvcache. A
// pipeline with a deferred function parsed 103-177 KB of kernel AIR, linked, printed 180 KB of text and hashed it
// before the lk1 cache answered (20-60 ms per pipeline in iconservicesagent).
static BOOL nvmtl_sass_enabled(void);
static _Atomic unsigned long gLk2Hit, gLk2Miss, gLk2Stored;
static NSCache *nvmtl_lk2_memo(void) {
    static NSCache *c; static dispatch_once_t once;
    dispatch_once(&once, ^{ c = [NSCache new]; c.totalCostLimit = 64u << 20; });
    return c;
}
static void nvmtl_air_digest32(NSString *ll, uint8_t out[32]) {
    BigSurfMTLAirDigest *d = nvmtl_air_state(ll);
    if (!d) { memset(out, 0, 32); return; }
    CC_SHA256_CTX c = d->_ctx; CC_SHA256_Final(out, &c);
}
// The key of this link, or nil when a constant cannot be carried (the link reports that itself).
static NSData *nvmtl_link_memo_key(BigSurfMTLFunction *fn, NSDictionary<NSString *, NSString *> *mods,
                                   NSDictionary<NSString *, NSString *> *modSpec, NSDictionary *fc) {
    NSArray *syms = mods.allKeys, *kis = fc.allKeys;
    const size_t nc = syms.count, nk = kis.count;
    nvmtl_link_cand *cand = calloc(nc ? nc : 1, sizeof *cand); nvmtl_link_const *k = calloc(nk ? nk : 1, sizeof *k);
    uint8_t (*bytes)[16] = calloc(nk ? nk : 1, 16);
    NSData *key = nil;
    if (cand && k && bytes) {
        for (size_t i = 0; i < nc; i++) {
            cand[i].symbol = [syms[i] UTF8String]; cand[i].spec = [modSpec[syms[i]] ?: @"" UTF8String];
            nvmtl_air_digest32(mods[syms[i]], cand[i].digest); }
        size_t i = 0;
        for (; i < nk; i++) {
            NSArray *a = fc[kis[i]];
            if (![a isKindOfClass:[NSArray class]] || a.count == 0 || a.count > 16) break;
            k[i].index = (uint32_t)[kis[i] integerValue]; k[i].size = (uint32_t)a.count; k[i].bytes = bytes[i];
            for (NSUInteger j = 0; j < a.count; j++) bytes[i][j] = (uint8_t)[a[j] unsignedCharValue];
        }
        if (i == nk) {
            uint8_t kd[32], out[32]; nvmtl_air_digest32(fn->_air, kd);
            nvmtl_link_key(kd, fn->_stage.UTF8String, fn->_fname.UTF8String, cand, nc, k, nk, out);
            key = [NSData dataWithBytes:out length:sizeof out];
        }
    }
    free(cand); free(k); free(bytes);
    return key;
}
static BigSurfMTLFunction *nvmtl_linked_function(BigSurfMTLFunction *fn, NSString *linked, NSData *spv, NSDictionary *fc) {
    BigSurfMTLFunction *nf = [BigSurfMTLFunction new];
    nf->_spirv = spv; nf->_fname = fn->_fname; nf->_stage = fn->_stage; nf->_air = linked; nf->_fc = [fc copy];
    nf->_lib = fn->_lib; nf->_fcv = fn->_fcv; nf->_specName = fn->_specName;
    return nf;
}

static id<MTLFunction> nvmtl_link_stage_spirv(id<MTLFunction> kIn, MTLLinkedFunctions *lfIn, NSArray *dylibs, NSError **err)
{
    if (err) *err = nil;
    id<MTLFunction> k = kIn;
    if (![(id)k isKindOfClass:[BigSurfMTLFunction class]]) return k;
    BigSurfMTLFunction *fn = (BigSurfMTLFunction *)k;
    if (fn->_air.length && (dylibs.count || nvmtl_air_has(fn->_air, NVMTL_AIR_DYLD_TABLE))) {
        NSError *de = nil; BigSurfMTLFunction *df = nvmtl_link_dylibs(fn, dylibs, &de);
        if (!df) { if (err) *err = de; return nil; }
        fn = df;
    }
    const BOOL viaDylibs = fn != (BigSurfMTLFunction *)k;
    if (!fn->_needsLink) return k;
    NVMTL_LAYER(lay, NVMTL_CL_LSTAGE);   // IC-0: hit 0 a link, -1 a failure
    if (!nvmtl_xlate_ready() || !xlate_vrefs || !xlate_link) {
        if (err) *err = nvmtl_link_err(@"this translator has no nvmtl_link_visible - rebuild nvmtl_translate-merge with patch_xl_link.py");
        return nil;
    }
    NSMutableArray *cands = [NSMutableArray new];
    MTLLinkedFunctions *lf = lfIn;
    if (lf.functions) [cands addObjectsFromArray:lf.functions];
    if ([lf respondsToSelector:@selector(privateFunctions)]) { NSArray *pf = [(id)lf valueForKey:@"privateFunctions"]; if ([pf isKindOfClass:[NSArray class]]) [cands addObjectsFromArray:pf]; }
    for (NSArray *g in lf.groups.allValues) if ([g isKindOfClass:[NSArray class]]) [cands addObjectsFromArray:g];
    NSMutableDictionary<NSString *, NSString *> *mods = [NSMutableDictionary new], *modSpec = [NSMutableDictionary new];
    NSMutableDictionary *fc = [NSMutableDictionary new];
    NSMutableString *seen = [NSMutableString new];
    for (id c in cands) {
        if (![c isKindOfClass:[BigSurfMTLFunction class]]) { [seen appendFormat:@" [foreign %@ %@]", NSStringFromClass([c class]), [c name]]; continue; }
        BigSurfMTLFunction *cf = (BigSurfMTLFunction *)c;
        [seen appendFormat:@" [%@%@%@ air=%lu fc=%lu]", cf->_fname, cf->_specName ? @"/" : @"", cf->_specName ?: @"",
            (unsigned long)cf->_air.length, (unsigned long)cf->_fc.count];
        if (!cf->_air.length) continue;
        NSString *air = nvmtl_link_candidate_air(cf, NULL);
        /* Only names the module really defines: validate_linkage() refuses the whole link otherwise. */
        for (NSString *nm in @[cf->_specName ?: @"", cf.name ?: @"", cf->_fname ?: @""])
            if (nm.length && !mods[nm] && nvmtl_air_defines(air, nm)) { mods[nm] = air; modSpec[nm] = cf->_specName ?: @""; }
        for (NSString *ki in cf->_fc) {
            if (fc[ki] && ![fc[ki] isEqual:cf->_fc[ki]]) nvlog("link: constant %s differs between linked functions - first kept", ki.UTF8String);
            else fc[ki] = cf->_fc[ki];
        }
    }
    [fc addEntriesFromDictionary:fn->_fc ?: @{}];
    BOOL usesTable = nvmtl_air_has(fn->_air, NVMTL_AIR_VISIBLE_TABLE) || nvmtl_air_has(fn->_air, NVMTL_AIR_INTERSECTION_TABLE);
    // IC-2: memo before linking. Not for a kernel that reads a function table, one that went through
    // nvmtl_link_dylibs, a link being dumped, or a kernel the compiled-machine-code route may serve.
    NSData *memoKey = nil; NSString *lk2Path = nil;
    if (!usesTable && !viaDylibs && !nvmtl_link_dump_dir() && !getenv("NVMTL_LINKCACHE_OFF")
        && !(nvmtl_sass_enabled() && fn.functionType == MTLFunctionTypeKernel))
        memoKey = nvmtl_link_memo_key(fn, mods, modSpec, fc);
    if (memoKey) {
        NSArray *m = [nvmtl_lk2_memo() objectForKey:memoKey];
        if (m) { lay.hit = 1; atomic_fetch_add(&gLk2Hit, 1); return nvmtl_linked_function(fn, m[0], m[1], fc); }
        lk2Path = nvmtl_spvcache_path_digest(memoKey.bytes, @"lk2");
        int src = 0; NSData *file = lk2Path ? nvmtl_cache_read(lk2Path, "spvcache", nvmtl_lk2_accept, &src) : nil;
        const uint8_t *fs; const char *fa; uint32_t fsl, fal;
        if (file && nvmtl_lk2_unpack(file.bytes, file.length, &fs, &fsl, &fa, &fal)) {
            NSString *linked = [[NSString alloc] initWithBytes:fa length:fal encoding:NSUTF8StringEncoding];
            NSData *spv = [NSData dataWithBytes:fs length:fsl];
            if (linked) {
                if (src == 1) nvmtl_touch_file(lk2Path.fileSystemRepresentation);   // keep the trimmer's age order
                [nvmtl_lk2_memo() setObject:@[linked, spv] forKey:memoKey cost:file.length];
                const unsigned long h = atomic_fetch_add(&gLk2Hit, 1) + 1;
                if (!(h & (h - 1))) nvlog("lk2: HIT \"%s\" %lu B [%lu hit, %lu miss, %lu stored]", fn->_fname.UTF8String,
                                          (unsigned long)file.length, h, atomic_load(&gLk2Miss), atomic_load(&gLk2Stored));
                lay.hit = 2; return nvmtl_linked_function(fn, linked, spv, fc);
            }
        }
        atomic_fetch_add(&gLk2Miss, 1);
    }
    uint8_t *out = NULL; size_t len = 0; char e[1024] = {0};
    NSArray *refs = nil;
    if (xlate_vrefs(fn->_air.UTF8String, &out, &len, e, sizeof e) == 0) {
        refs = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:out length:len] options:0 error:NULL];
        xlate_free(out, len); out = NULL;
    }
    if (![refs isKindOfClass:[NSArray class]]) {
        if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"\"%@\": cannot read its visible references (%s)", fn->_fname, e]);
        return nil;
    }
    nvlog("link: \"%s\" references %s; %lu linked function(s):%s", fn->_fname.UTF8String,
          [[refs componentsJoinedByString:@","] UTF8String], (unsigned long)cands.count, seen.UTF8String);
    NSMutableArray *missing = [NSMutableArray new];
    for (NSString *s in refs) {
        if (![s isKindOfClass:[NSString class]]) {
            if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"\"%@\": malformed visible reference %@", fn->_fname, [s description]]);
            return nil;
        }
        if (!mods[s]) [missing addObject:s];
    }
    if (missing.count)
        nvlog("link: \"%s\": no linked function supplies %s - left unresolved; translation refuses it if a call survives the constants",
              fn->_fname.UTF8String, [[missing componentsJoinedByString:@", "] UTF8String]);
    NSArray *keys = mods.allKeys; size_t n = keys.count;
    const char **syms = calloc(n ? n : 1, sizeof *syms), **mls = calloc(n ? n : 1, sizeof *mls);
    if (!syms || !mls) { free(syms); free(mls); if (err) *err = nvmtl_link_err(@"link table allocation failed"); return nil; }
    for (size_t i = 0; i < n; i++) { syms[i] = [keys[i] UTF8String]; mls[i] = [mods[keys[i]] UTF8String]; }
    NSMutableArray *tc = [NSMutableArray new];
    int rc;
    if (usesTable) {
        for (id c in (lf.functions ?: @[])) {
            if (![c isKindOfClass:[BigSurfMTLFunction class]] || !((BigSurfMTLFunction *)c)->_air.length) {
                free(syms); free(mls);
                if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"\"%@\": linked function %@ has no AIR this driver can link", fn->_fname, [c name]]);
                return nil;
            }
            [tc addObject:c];
        }
        if (!xlate_link_rt) { free(syms); free(mls); if (err) *err = nvmtl_link_err(@"this translator has no nvmtl_link_runtime - rebuild with patch_xl_vft_ffi.py"); return nil; }
        size_t nr = 0; for (NSString *s in refs) if (mods[s]) nr++;
        const char **rs = calloc(nr ? nr : 1, sizeof *rs), **rm = calloc(nr ? nr : 1, sizeof *rm);
        const char **cs = calloc(tc.count ? tc.count : 1, sizeof *cs), **cm = calloc(tc.count ? tc.count : 1, sizeof *cm);
        size_t j = 0; for (NSString *s in refs) if (mods[s]) { rs[j] = s.UTF8String; rm[j] = [mods[s] UTF8String]; j++; }
        NSMutableArray *keep = [NSMutableArray arrayWithCapacity:tc.count * 2];
        for (NSUInteger i = 0; i < tc.count; i++) { BigSurfMTLFunction *cf = tc[i]; NSString *cn = nil; NSString *ca = nvmtl_link_candidate_air(cf, &cn);
            [keep addObject:cn ?: @""]; [keep addObject:ca ?: @""];
            cs[i] = [keep[2 * i] UTF8String]; cm[i] = [keep[2 * i + 1] UTF8String]; }
        nvlog("link: \"%s\" reads a visible function table - %lu table candidate(s), %zu direct reference(s)", fn->_fname.UTF8String, (unsigned long)tc.count, nr);
        rc = xlate_link_rt(fn->_air.UTF8String, fn->_stage.UTF8String, rs, rm, nr, cs, cm, tc.count, &out, &len, e, sizeof e);
        free(rs); free(rm); free(cs); free(cm);
    } else
    rc = xlate_link(fn->_air.UTF8String, fn->_stage.UTF8String, syms, mls, n, &out, &len, e, sizeof e);
    free(syms); free(mls);
    if (rc != 0 || !out) {
        if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"\"%@\": %s", fn->_fname, e[0] ? e : "link failed"]);
        return nil;
    }
    NSString *linked = [[NSString alloc] initWithBytes:out length:(len && out[len-1] == 0) ? len - 1 : len encoding:NSUTF8StringEncoding];
    xlate_free(out, len);
    if (!linked) { if (err) *err = nvmtl_link_err(@"linked AIR is not UTF-8"); return nil; }
    NSString *dumpDir = nvmtl_link_dump_dir();
    if (dumpDir) {
        NSString *dir = dumpDir;
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
        [fn->_air writeToFile:[dir stringByAppendingFormat:@"/%@.kernel.ll", fn->_fname] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        [linked writeToFile:[dir stringByAppendingFormat:@"/%@.linked.ll", fn->_fname] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        for (NSString *nm in mods) [mods[nm] writeToFile:[dir stringByAppendingFormat:@"/mod.%@.ll", nm] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        nvlog("link: dumped to %s", dir.UTF8String);
    }
    size_t nfc = fc.count, k2 = 0;
    uint32_t *idx = calloc(nfc ? nfc : 1, sizeof *idx), *sz = calloc(nfc ? nfc : 1, sizeof *sz);
    uint8_t (*bytes)[16] = calloc(nfc ? nfc : 1, 16); const uint8_t **pay = calloc(nfc ? nfc : 1, sizeof *pay);
    if (!idx || !sz || !bytes || !pay) { free(idx); free(sz); free(bytes); free(pay); if (err) *err = nvmtl_link_err(@"constant table allocation failed"); return nil; }
    for (NSString *ki in fc) {
        NSArray *a = fc[ki];
        if (![a isKindOfClass:[NSArray class]] || a.count == 0 || a.count > 16) {
            free(idx); free(sz); free(bytes); free(pay);
            if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"constant %@ cannot be carried into the linked kernel", ki]);
            return nil;
        }
        idx[k2] = (uint32_t)ki.integerValue; sz[k2] = (uint32_t)a.count;
        for (NSUInteger j = 0; j < a.count; j++) bytes[k2][j] = (uint8_t)[a[j] unsignedCharValue];
        pay[k2] = bytes[k2]; k2++;
    }
    if (dumpDir) {
        NSMutableString *t = [NSMutableString stringWithFormat:@"stage %@\n", fn->_stage ?: @""];
        for (size_t q = 0; q < k2; q++) {
            [t appendFormat:@"%u %u", idx[q], sz[q]];
            for (uint32_t j = 0; j < sz[q]; j++) [t appendFormat:@" %02x", pay[q][j]];
            [t appendString:@"\n"];
        }
        [t writeToFile:[dumpDir stringByAppendingFormat:@"/%@.fc.txt", fn->_fname] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    }
    // Machine code compiled ahead of time for exactly this link (kernel AIR, chosen bodies, constants) runs
    // instead of a translation: the kernels that have it are the ones the translator cannot express or
    // expresses slowly, and asking it first cost minutes on MPS's depthwise convolution.
    {
        id sass = nvmtl_sass_kernel_for_linked(fn, mods, fc);
        if (sass) {
            free(idx); free(sz); free(bytes); free(pay);
            BigSurfMTLFunction *mf = [BigSurfMTLFunction new];
            mf->_fname = fn->_fname; mf->_stage = fn->_stage; mf->_air = linked; mf->_fc = [fc copy];
            mf->_lib = fn->_lib; mf->_fcv = fn->_fcv; mf->_specName = fn->_specName; mf->_sassKernel = sass;
            nvlog("link: \"%s\" runs from its compiled machine code; no translation", fn->_fname.UTF8String);
            lay.hit = 0;
            return mf;
        }
    }
    NSString *te = nil;
    NSData *spv = nvmtl_translate_link_cached(linked, fn->_stage, idx, sz, pay, k2, &te);
    free(idx); free(sz); free(bytes); free(pay);
    if (!spv && dumpDir)
        [(te ?: @"(no reason)") writeToFile:[dumpDir stringByAppendingFormat:@"/%@.err.txt", fn->_fname] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    if (!spv) { if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"\"%@\" linked (%lu B AIR) but did not translate: %@", fn->_fname, (unsigned long)linked.length, te]); return nil; }
    if (dumpDir)
        [spv writeToFile:[dumpDir stringByAppendingFormat:@"/%@.spv", fn->_fname] atomically:YES];
    nvlog("link: \"%s\" linked %lu -> %lu B AIR, %zu constant(s) -> %lu B SPIR-V", fn->_fname.UTF8String,
          (unsigned long)fn->_air.length, (unsigned long)linked.length, k2, (unsigned long)spv.length);
    if (memoKey) {
        [nvmtl_lk2_memo() setObject:@[linked, spv] forKey:memoKey cost:spv.length + linked.length];
        NSData *air = [linked dataUsingEncoding:NSUTF8StringEncoding];
        NSMutableData *img = air && lk2Path && spv.length <= UINT32_MAX && air.length <= UINT32_MAX
                           ? [NSMutableData dataWithLength:nvmtl_lk2_size((uint32_t)spv.length, (uint32_t)air.length)] : nil;
        if (img) {
            nvmtl_lk2_pack(img.mutableBytes, spv.bytes, (uint32_t)spv.length, air.bytes, (uint32_t)air.length);
            nvmtl_cache_io_write(lk2Path.fileSystemRepresentation, img.bytes, img.length);
            atomic_fetch_add(&gLk2Stored, 1);
        }
    }
    BigSurfMTLFunction *nf = nvmtl_linked_function(fn, linked, spv, fc);
    if (usesTable) objc_setAssociatedObject(nf, &kNVMTLTableFns, [tc copy], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    lay.hit = 0;
    return nf;
}

// The link of a stage at pipeline creation. Under a nir route (#105 N4) a function with visible-function references and
// no dynamic libraries or function tables is linked by the NIR route first (nvmtl_route_link_stage); nir takes its
// container or refuses, nir-fallback also links the SPIR-V module as before, which becomes the container's twin, or
// the stage when the NIR route refuses the link.
id<MTLFunction> nvmtl_link_stage(id<MTLFunction> kIn, MTLLinkedFunctions *lfIn, NSArray *dylibs, NSError **err)
{
    BigSurfMTLFunction *fn = [(id)kIn isKindOfClass:[BigSurfMTLFunction class]] ? (BigSurfMTLFunction *)kIn : nil;
    const int route = nvmtl_shader_route();
    if (route == NVMTL_ROUTE_SPIRV || !fn || !fn->_needsLink || dylibs.count || !fn->_air.length ||
        nvmtl_air_has(fn->_air, NVMTL_AIR_DYLD_TABLE) || nvmtl_air_has(fn->_air, NVMTL_AIR_VISIBLE_TABLE) ||
        nvmtl_air_has(fn->_air, NVMTL_AIR_INTERSECTION_TABLE))
        return nvmtl_link_stage_spirv(kIn, lfIn, dylibs, err);
    NSMutableArray *cands = [NSMutableArray new];
    if (lfIn.functions) [cands addObjectsFromArray:lfIn.functions];
    if ([lfIn respondsToSelector:@selector(privateFunctions)]) { NSArray *pf = [(id)lfIn valueForKey:@"privateFunctions"]; if ([pf isKindOfClass:[NSArray class]]) [cands addObjectsFromArray:pf]; }
    for (NSArray *g in lfIn.groups.allValues) if ([g isKindOfClass:[NSArray class]]) [cands addObjectsFromArray:g];
    NSString *why = nil; int ov = -1;
    BigSurfMTLFunction *nir = nvmtl_route_link_stage(fn, cands, &ov, &why);
    if (ov >= 0) {   // #619: on the override list: linked as SPIR-V under nir as under nir-fallback
        id<MTLFunction> s = nvmtl_link_stage_spirv(kIn, lfIn, dylibs, err);
        if ([(id)s isKindOfClass:[BigSurfMTLFunction class]]) nvmtl_route_link_override(fn, (BigSurfMTLFunction *)s, ov);
        return s;
    }
    if (route == NVMTL_ROUTE_NIR) {
        if (nir) return nir;
        if (err) *err = nvmtl_link_err([NSString stringWithFormat:@"\"%@\": REFUSED by the NIR route (bigsurf_shader_compiler=nir): %@", fn->_fname, why]);
        return nil;
    }
    if (!nir) nvlog("nir-fallback: \"%s\" (%s) link refused by the NIR route (%s) - linked as SPIR-V; a pipeline that uses it is built from SPIR-V",
                    fn->_fname.UTF8String, fn->_stage.UTF8String, why.UTF8String);
    id<MTLFunction> s = nvmtl_link_stage_spirv(kIn, lfIn, dylibs, nir ? NULL : err);
    if (!nir) { if ([(id)s isKindOfClass:[BigSurfMTLFunction class]]) nvmtl_route_link_why((BigSurfMTLFunction *)s, why); return s; }
    if ([(id)s isKindOfClass:[BigSurfMTLFunction class]]) nvmtl_route_link_twin(nir, (BigSurfMTLFunction *)s);
    return nir;
}

#pragma mark - batch 39: function pointers (compute)
@interface BigSurfMTLFunctionHandle : NSObject <MTLFunctionHandle> { @public uint64_t _id; id<MTLFunction> _fn; } @end
@implementation BigSurfMTLFunctionHandle
- (MTLFunctionType)functionType { return _fn.functionType; }
- (NSString *)name { return _fn.name; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _id; return r; }
@end
@interface BigSurfMTLVisibleFunctionTable : NSObject <MTLVisibleFunctionTable> { @public id<MTLBuffer> _buf; NSUInteger _n; } @end
@implementation BigSurfMTLVisibleFunctionTable
- (void)setFunction:(id<MTLFunctionHandle>)f atIndex:(NSUInteger)i {
    if (i >= _n) { nvlog("visible function table: setFunction atIndex:%lu beyond %lu slots - IGNORED", (unsigned long)i, (unsigned long)_n); return; }
    if (f && ![(id)f isKindOfClass:[BigSurfMTLFunctionHandle class]]) { nvlog("visible function table: foreign handle %s - slot %lu set NULL", NSStringFromClass([(id)f class]).UTF8String, (unsigned long)i); f = nil; }
    ((uint64_t *)_buf.contents)[i] = f ? ((BigSurfMTLFunctionHandle *)f)->_id : 0;
}
- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [])fs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setFunction:fs[k] atIndex:r.location + k];
}
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _buf.gpuAddress; return r; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (NSString *)label { return _buf.label; }
- (void)setLabel:(NSString *)l { _buf.label = l; }
- (MTLStorageMode)storageMode { return _buf.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _buf.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _buf.hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _buf.resourceOptions; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (NSUInteger)allocatedSize { return _buf.allocatedSize; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return MTLPurgeableStateNonVolatile; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)t { return nvmtl_owner_check(t); }
- (id)forwardingTargetForSelector:(SEL)s { return _buf; }
@end

#define NVMTL_IFT_BUFFERS 31
#define NVMTL_IFT_OPAQUE 0x8000000000000001ull
@interface BigSurfMTLIntersectionFunctionTable : NSObject <MTLIntersectionFunctionTable> { @public id<MTLBuffer> _buf; NSUInteger _n; } @end
@implementation BigSurfMTLIntersectionFunctionTable
- (uint64_t *)nvmtlWords { return (uint64_t *)_buf.contents; }
- (void)setFunction:(id<MTLFunctionHandle>)f atIndex:(NSUInteger)i {
    if (i >= _n) { nvlog("intersection function table: setFunction atIndex:%lu beyond %lu slots - IGNORED", (unsigned long)i, (unsigned long)_n); return; }
    if (f && ![(id)f isKindOfClass:[BigSurfMTLFunctionHandle class]]) { nvlog("intersection function table: foreign handle %s - slot %lu set NULL", NSStringFromClass([(id)f class]).UTF8String, (unsigned long)i); f = nil; }
    [self nvmtlWords][NVMTL_IFT_BUFFERS + i] = f ? ((BigSurfMTLFunctionHandle *)f)->_id : 0;
}
- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [])fs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setFunction:fs[k] atIndex:r.location + k];
}
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)s atIndex:(NSUInteger)i {
    if (i >= _n) { nvlog("intersection function table: opaque triangle atIndex:%lu beyond %lu slots - IGNORED", (unsigned long)i, (unsigned long)_n); return; }
    [self nvmtlWords][NVMTL_IFT_BUFFERS + i] = NVMTL_IFT_OPAQUE;
}
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setOpaqueTriangleIntersectionFunctionWithSignature:s atIndex:r.location + k];
}
- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)s atIndex:(NSUInteger)i {
    nvlog("intersection function table: opaque CURVE function at %lu is not carried (no curve geometry) - slot left as it was", (unsigned long)i);
}
- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)s withRange:(NSRange)r {
    nvlog("intersection function table: opaque CURVE functions %lu+%lu are not carried (no curve geometry)", (unsigned long)r.location, (unsigned long)r.length);
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i {
    if (i >= NVMTL_IFT_BUFFERS) { nvlog("intersection function table: setBuffer atIndex:%lu beyond Metal's 31 - IGNORED", (unsigned long)i); return; }
    [self nvmtlWords][i] = b ? b.gpuAddress + off : 0;
}
- (void)setBuffers:(const id<MTLBuffer> __nullable [])bs offsets:(const NSUInteger [])offs withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setBuffer:bs[k] offset:offs[k] atIndex:r.location + k];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLVisibleFunctionTable class]]) { nvlog("intersection function table: foreign visible table %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setBuffer:t ? ((BigSurfMTLVisibleFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setVisibleFunctionTable:ts[k] atBufferIndex:r.location + k];
}
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _buf.gpuAddress; return r; }
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (NSString *)label { return _buf.label; }
- (void)setLabel:(NSString *)l { _buf.label = l; }
- (MTLStorageMode)storageMode { return _buf.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _buf.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _buf.hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _buf.resourceOptions; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (NSUInteger)allocatedSize { return _buf.allocatedSize; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)s { return MTLPurgeableStateNonVolatile; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)t { return nvmtl_owner_check(t); }
- (id)forwardingTargetForSelector:(SEL)s { return _buf; }
@end
static id<MTLIntersectionFunctionTable> nvmtl_ift_new(MTLIntersectionFunctionTableDescriptor *d, const char *what) {
    const NSUInteger n = d.functionCount ? d.functionCount : 1, bytes = (NVMTL_IFT_BUFFERS + n) * sizeof(uint64_t);
    id<MTLBuffer> b = [(id<MTLDevice>)gNVMTLMainDevice newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!b) { nvlog("%s: intersection function table of %lu slot(s) - buffer allocation FAILED -> nil", what, (unsigned long)n); return nil; }
    memset(b.contents, 0, bytes);
    BigSurfMTLIntersectionFunctionTable *t = [BigSurfMTLIntersectionFunctionTable new]; t->_buf = b; t->_n = n;
    nvlog("%s: intersection function table, %lu slot(s) -> %p", what, (unsigned long)n, t);
    return t;
}
@implementation BigSurfMTLComputePipelineState (RT3IntersectionTables)
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)d {
    return nvmtl_ift_new(d, "newIntersectionFunctionTableWithDescriptor");
}
@end
@implementation BigSurfMTLComputeCommandEncoder (RT3IntersectionTables)
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLIntersectionFunctionTable class]]) { nvlog("setIntersectionFunctionTable: foreign %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setBuffer:t ? ((BigSurfMTLIntersectionFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setIntersectionFunctionTable:ts[k] atBufferIndex:r.location + k];
}
@end
@implementation BigSurfMTLComputePipelineState (B39FunctionPointers)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)f {
    NSArray *c = _function ? objc_getAssociatedObject(_function, &kNVMTLTableFns) : nil;
    for (NSUInteger k = 0; k < c.count; k++) {
        BigSurfMTLFunction *cf = c[k];
        if (cf == (id)f || [cf.name isEqualToString:f.name]) {
            BigSurfMTLFunctionHandle *h = [BigSurfMTLFunctionHandle new]; h->_id = k + 1; h->_fn = f; return h;
        }
    }
    nvlog("functionHandleWithFunction: \"%s\" is not a linked function of this pipeline (%lu linked) -> nil", f.name.UTF8String, (unsigned long)c.count);
    return nil;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d {
    NSUInteger n = d.functionCount ? d.functionCount : 1;
    id<MTLBuffer> b = [(id<MTLDevice>)gNVMTLMainDevice newBufferWithLength:n * sizeof(uint64_t) options:MTLResourceStorageModeShared];
    if (!b) { nvlog("newVisibleFunctionTableWithDescriptor: %lu slots - buffer allocation FAILED -> nil", (unsigned long)n); return nil; }
    memset(b.contents, 0, n * sizeof(uint64_t));
    BigSurfMTLVisibleFunctionTable *t = [BigSurfMTLVisibleFunctionTable new]; t->_buf = b; t->_n = n;
    nvlog("newVisibleFunctionTableWithDescriptor: %lu slot(s) -> %p", (unsigned long)n, t);
    return t;
}
@end
@implementation BigSurfMTLComputeCommandEncoder (B39FunctionPointers)
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLVisibleFunctionTable class]]) { nvlog("setVisibleFunctionTable: foreign %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setBuffer:t ? ((BigSurfMTLVisibleFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setVisibleFunctionTable:ts[k] atBufferIndex:r.location + k];
}
@end

#pragma mark - batch 41: dynamic libraries (objects), render-stage function tables, binary archives
@implementation BigSurfMTLDynamicLibrary
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSString *)installName { return _installName; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)err {
    NSError *we = nil;
    if (_lib->_raw.length && [_lib->_raw writeToURL:url options:NSDataWritingAtomic error:&we]) return YES;
    if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"dylib serializeToURL: %@ - %@", url.path, we.localizedDescription ?: @"no container bytes"]);
    return NO;
}
- (dispatch_data_t)airData {
    NSData *r = _lib->_raw;
    return dispatch_data_create(r.bytes, r.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
}
@end

id nvmtl_new_dylib(id<MTLLibrary> lib, NSError **err) {
    if (err) *err = nil;
    if (![(id)lib isKindOfClass:[BigSurfMTLLibrary class]]) {
        if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"newDynamicLibrary: %s is not a library this driver made", object_getClassName(lib)]);
        return nil;
    }
    BigSurfMTLLibrary *l = (BigSurfMTLLibrary *)lib; const uint8_t *b = l->_raw.bytes;
    if (l->_raw.length < 0x58 || memcmp(b, "MTLB", 4) != 0 || b[0x0A] != 2) {
        if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"newDynamicLibrary: not a dynamic library (MTLB file type %d) - compile it with MTLLibraryTypeDynamic",
                                       l->_raw.length > 0x0A ? (int)b[0x0A] : -1]);
        return nil;
    }
    NSString *nm = nil; nvmtl_mtlb_dynamic(l->_raw, &nm, NULL);
    BigSurfMTLDynamicLibrary *d = [BigSurfMTLDynamicLibrary new]; d->_lib = l; d->_installName = nm;
    nvlog("newDynamicLibrary: %lu exported function(s), installName %s", (unsigned long)l->_airs.count, nm.UTF8String ?: "(none)");
    return d;
}
id nvmtl_new_dylib_url(NSURL *url, NSError **err) {
    id<MTLLibrary> l = [(id<MTLDevice>)gNVMTLMainDevice newLibraryWithURL:url error:err];
    return l ? nvmtl_new_dylib(l, err) : nil;
}
void nvmtl_note_compile_dylibs(id lib, NSArray *libraries) {
    if (![lib isKindOfClass:[BigSurfMTLLibrary class]] || !libraries.count) return;
    objc_setAssociatedObject(lib, &kNVMTLCompileDylibs, [libraries copy], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

void nvmtl_render_keep_linked(id ps, id<MTLFunction> vf, id<MTLFunction> ff) {
    if (vf && objc_getAssociatedObject(vf, &kNVMTLTableFns)) objc_setAssociatedObject(ps, &kNVMTLRenderVert, vf, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (ff && objc_getAssociatedObject(ff, &kNVMTLTableFns)) objc_setAssociatedObject(ps, &kNVMTLRenderFrag, ff, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static id<MTLVisibleFunctionTable> nvmtl_vft_new(MTLVisibleFunctionTableDescriptor *d, const char *what) {
    NSUInteger n = d.functionCount ? d.functionCount : 1;
    id<MTLBuffer> b = [(id<MTLDevice>)gNVMTLMainDevice newBufferWithLength:n * sizeof(uint64_t) options:MTLResourceStorageModeShared];
    if (!b) { nvlog("%s newVisibleFunctionTableWithDescriptor: %lu slots - buffer allocation FAILED -> nil", what, (unsigned long)n); return nil; }
    memset(b.contents, 0, n * sizeof(uint64_t));
    BigSurfMTLVisibleFunctionTable *t = [BigSurfMTLVisibleFunctionTable new]; t->_buf = b; t->_n = n;
    nvlog("%s newVisibleFunctionTableWithDescriptor: %lu slot(s) -> %p", what, (unsigned long)n, t);
    return t;
}
@implementation BigSurfMTLRenderPipelineState (B41FunctionPointers)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)f stage:(MTLRenderStages)st {
    const void *key = (st & MTLRenderStageFragment) ? &kNVMTLRenderFrag : (st & MTLRenderStageVertex) ? &kNVMTLRenderVert : NULL;
    id lf = key ? objc_getAssociatedObject(self, key) : nil;
    NSArray *c = lf ? objc_getAssociatedObject(lf, &kNVMTLTableFns) : nil;
    for (NSUInteger k = 0; k < c.count; k++) {
        BigSurfMTLFunction *cf = c[k];
        if (cf == (id)f || [cf.name isEqualToString:f.name]) {
            BigSurfMTLFunctionHandle *h = [BigSurfMTLFunctionHandle new]; h->_id = k + 1; h->_fn = f; return h;
        }
    }
    nvlog("render functionHandleWithFunction: \"%s\" stage %lu is not a linked function of this pipeline (%lu linked) -> nil",
          f.name.UTF8String, (unsigned long)st, (unsigned long)c.count);
    return nil;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d stage:(MTLRenderStages)st {
    return nvmtl_vft_new(d, (st & MTLRenderStageFragment) ? "fragment" : "vertex");
}
@end
@implementation BigSurfMTLRenderCommandEncoder (B41FunctionPointers)
- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLVisibleFunctionTable class]]) { nvlog("setFragmentVisibleFunctionTable: foreign %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setFragmentBuffer:t ? ((BigSurfMTLVisibleFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setFragmentVisibleFunctionTable:ts[k] atBufferIndex:r.location + k];
}
- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLVisibleFunctionTable class]]) { nvlog("setVertexVisibleFunctionTable: foreign %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setVertexBuffer:t ? ((BigSurfMTLVisibleFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setVertexVisibleFunctionTable:ts[k] atBufferIndex:r.location + k];
}
@end

@implementation BigSurfMTLRenderPipelineState (RT3IntersectionTables)
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)d stage:(MTLRenderStages)st {
    return nvmtl_ift_new(d, "render newIntersectionFunctionTableWithDescriptor");
}
@end
@implementation BigSurfMTLRenderCommandEncoder (RT3IntersectionTables)
- (void)setVertexIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLIntersectionFunctionTable class]]) { nvlog("setVertexIntersectionFunctionTable: foreign %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setVertexBuffer:t ? ((BigSurfMTLIntersectionFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setFragmentIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)i {
    if (t && ![(id)t isKindOfClass:[BigSurfMTLIntersectionFunctionTable class]]) { nvlog("setFragmentIntersectionFunctionTable: foreign %s - REFUSED", NSStringFromClass([(id)t class]).UTF8String); return; }
    [self setFragmentBuffer:t ? ((BigSurfMTLIntersectionFunctionTable *)t)->_buf : nil offset:0 atIndex:i];
}
- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setVertexIntersectionFunctionTable:ts[k] atBufferIndex:r.location + k];
}
- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [])ts withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; k++) [self setFragmentIntersectionFunctionTable:ts[k] atBufferIndex:r.location + k];
}
@end
@interface BigSurfMTLBinaryArchive : NSObject <MTLBinaryArchive> { @public NSMutableSet<NSString *> *_keys; NSString *_label; } @end
static uint64_t nvmtl_fnv64(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; s && *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ull; }
    return h;
}
static NSString *nvmtl_fn_key(id<MTLFunction> f) {
    if (![(id)f isKindOfClass:[BigSurfMTLFunction class]]) return nil;
    BigSurfMTLFunction *fn = (BigSurfMTLFunction *)f;
    NSData *fc = fn->_fc.count ? [NSJSONSerialization dataWithJSONObject:fn->_fc options:NSJSONWritingSortedKeys error:NULL] : nil;
    NSString *fcs = fc ? [[NSString alloc] initWithData:fc encoding:NSUTF8StringEncoding] : @"";
    return [NSString stringWithFormat:@"%@#%016llx#%016llx", fn->_fname, nvmtl_fnv64(fn->_air.UTF8String), nvmtl_fnv64(fcs.UTF8String)];
}
NSString *nvmtl_archive_key_compute(id<MTLFunction> f) {
    NSString *k = nvmtl_fn_key(f); return k ? [@"compute:" stringByAppendingString:k] : nil;
}
NSString *nvmtl_archive_key_render(MTLRenderPipelineDescriptor *d) {
    NSString *v = nvmtl_fn_key(d.vertexFunction), *f = nvmtl_fn_key(d.fragmentFunction);
    return (v && f) ? [NSString stringWithFormat:@"render:%@|%@", v, f] : nil;
}
@implementation BigSurfMTLBinaryArchive
- (id<MTLDevice>)device { return (id<MTLDevice>)gNVMTLMainDevice; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (BOOL)nvmtlAdd:(NSString *)key what:(const char *)what error:(NSError **)err {
    if (!key) { if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"binary archive: %s names a function this driver did not make - not added", what]); return NO; }
    @synchronized (self) { [_keys addObject:key]; }
    nvlog("binary archive %p: added %s", self, key.UTF8String);
    return YES;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)err {
    NSString *refused = nvmtl_refused_stage("addComputePipelineFunctions", d.computeFunction);   // #891: as the pipeline fails
    if (refused) { nvmtl_fail(err, refused); return NO; }
    return [self nvmtlAdd:nvmtl_archive_key_compute(d.computeFunction) what:"addComputePipelineFunctions" error:err];
}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    NSString *refused = nvmtl_refused_stage("addRenderPipelineFunctions", d.vertexFunction) ?: nvmtl_refused_stage("addRenderPipelineFunctions", d.fragmentFunction);
    if (refused) { nvmtl_fail(err, refused); return NO; }   // #891: as the pipeline fails
    return [self nvmtlAdd:nvmtl_archive_key_render(d) what:"addRenderPipelineFunctions" error:err];
}
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)d error:(NSError **)err {
    if (err) *err = nvmtl_b41_err(@"binary archive: tile render pipelines are not implemented by this driver - not added");
    return NO;
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)d error:(NSError **)err {
    if (err) *err = nvmtl_b41_err(@"binary archive: mesh render pipelines are not implemented by this driver yet - not added");
    return NO;
}
- (BOOL)addLibraryWithDescriptor:(MTLStitchedLibraryDescriptor *)d error:(NSError **)err {
    nvlog("binary archive %p: addLibraryWithDescriptor - a stitched library compiles on demand here; nothing to record", self);
    return YES;
}
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)d library:(id<MTLLibrary>)lib error:(NSError **)err {
    return [self nvmtlAdd:[@"function:" stringByAppendingString:d.name ?: @"(nil)"] what:"addFunctionWithDescriptor" error:err];
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)err {
    NSArray *keys; @synchronized (self) { keys = [_keys.allObjects sortedArrayUsingSelector:@selector(compare:)]; }
    NSError *pe = nil;
    NSData *pl = [NSPropertyListSerialization dataWithPropertyList:@{@"format": @"BigSurfMTLBinaryArchive", @"version": @1, @"keys": keys}
                                                            format:NSPropertyListBinaryFormat_v1_0 options:0 error:&pe];
    if (pl && [pl writeToURL:url options:NSDataWritingAtomic error:&pe]) { nvlog("binary archive %p: serialized %lu key(s) to %s", self, (unsigned long)keys.count, url.path.UTF8String); return YES; }
    if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"binary archive serializeToURL: %@ - %@", url.path, pe.localizedDescription ?: @"?"]);
    return NO;
}
@end
id nvmtl_new_binary_archive(MTLBinaryArchiveDescriptor *d, NSError **err) {
    if (err) *err = nil;
    BigSurfMTLBinaryArchive *a = [BigSurfMTLBinaryArchive new]; a->_keys = [NSMutableSet new];
    if (d.url) {
        NSData *data = [NSData dataWithContentsOfURL:d.url];
        if (!data) { if (err) *err = nvmtl_b41_err([NSString stringWithFormat:@"newBinaryArchiveWithDescriptor: cannot read %@", d.url.path ?: d.url.absoluteString]); return nil; }
        NSDictionary *pl = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
        if ([pl isKindOfClass:[NSDictionary class]] && [pl[@"format"] isEqual:@"BigSurfMTLBinaryArchive"] && [pl[@"keys"] isKindOfClass:[NSArray class]]) {
            for (id k in pl[@"keys"]) if ([k isKindOfClass:[NSString class]]) [a->_keys addObject:k];
        } else
            nvlog("newBinaryArchiveWithDescriptor: %s is not an archive this driver wrote (%lu B) - opened EMPTY, every lookup misses",
                  d.url.path.UTF8String, (unsigned long)data.length);
    }
    nvlog("newBinaryArchiveWithDescriptor: %s -> %p, %lu key(s)", d.url ? d.url.path.UTF8String : "(new)", a, (unsigned long)a->_keys.count);
    return a;
}
NSString *nvmtl_archive_refusal(NSArray *archives, NSString *key) {
    if (!archives.count) return nil;
    for (id a in archives)
        if (![a isKindOfClass:[BigSurfMTLBinaryArchive class]]) {
            nvlog("binary archive: fail-on-miss against a foreign %s - NOT enforced", NSStringFromClass([a class]).UTF8String);
            return nil;
        }
    if (!key) return nil;
    for (BigSurfMTLBinaryArchive *a in archives) { @synchronized (a) { if ([a->_keys containsObject:key]) return nil; } }
    return [NSString stringWithFormat:@"Unable to find %@ in binary archives (MTLPipelineOptionFailOnBinaryArchiveMiss, %lu archive(s) searched)",
            key, (unsigned long)archives.count];
}

#pragma mark - batch 42a: mesh shaders (compute emulation - NVK has no VK_EXT_mesh_shader)
static NSArray *nvmtl_lowered_stage_arguments(BigSurfMTLComputePipelineState *kp, BigSurfMTLFunction *stageFn) {
    if (!kp || !kp->_function || !stageFn) return @[];
    NSDictionary *names = nvmtl_air_names(stageFn);
    NSMutableArray *out = [NSMutableArray new];
    for (BigSurfMTLArgument *a in nvmtl_arguments_for_function(kp->_function)) {
        if (a->_type == MTLArgumentTypeBuffer && (a->_index == 29 || a->_index == 30)) continue;
        NSString *k = [NSString stringWithFormat:@"%@:%lu", a->_type == MTLArgumentTypeBuffer ? @"buffer" : a->_type == MTLArgumentTypeTexture ? @"texture" : @"sampler", (unsigned long)a->_index];
        NSString *n = names[@"args"][k]; if ([n isKindOfClass:[NSString class]]) a->_name = n;
        [out addObject:a];
    }
    return out;
}
@interface BigSurfMTLMeshInfo : NSObject { @public BigSurfMTLComputePipelineState *_k, *_o, *_ki; BigSurfMTLRenderPipelineState *_psi;
    uint32_t _lay[9], _layi[9], _cap, _capi; NSString *_name, *_indWhy;
    NSUInteger _tgMesh, _tgObj, _gridAsk;
} @end
@implementation BigSurfMTLMeshInfo @end
static char kNVMTLMeshInfo;
static NSUInteger nvmtl_mesh_stage_max(BigSurfMTLMeshInfo *_Nonnull mi, BigSurfMTLComputePipelineState *_Nullable k, NSUInteger rec, const char *_Nonnull stage) {
    if (rec) return rec;
    if (k) return [k maxTotalThreadsPerThreadgroup];
    uint32_t inv = 0; nvmtl_vk_limits(NULL, NULL, NULL, &inv, NULL);
    NSUInteger v = inv ?: nvmtl_compute_maxt();
    nvlog("mesh pipeline \"%s\": the %s stage's lowered kernel is out of reach - its limit answers the device's %lu", mi->_name.UTF8String, stage, (unsigned long)v);
    return v;
}
@implementation BigSurfMTLRenderPipelineState (AppsPSOMesh)
- (NSUInteger)objectThreadExecutionWidth { BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(self, &kNVMTLMeshInfo);
    return mi && mi->_o ? [mi->_o threadExecutionWidth] : [self threadExecutionWidth]; }
- (NSUInteger)meshThreadExecutionWidth { BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(self, &kNVMTLMeshInfo);
    return mi && mi->_k ? [mi->_k threadExecutionWidth] : [self threadExecutionWidth]; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(self, &kNVMTLMeshInfo);
    return mi && mi->_o ? nvmtl_mesh_stage_max(mi, mi->_o, mi->_tgObj, "object") : 0; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(self, &kNVMTLMeshInfo);
    return mi ? nvmtl_mesh_stage_max(mi, mi->_k, mi->_tgMesh, "mesh") : 0; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(self, &kNVMTLMeshInfo);
    return !mi ? 0 : mi->_o ? mi->_cap : (mi->_gridAsk ?: 1024); }
@end
@interface BigSurfMTLMeshBinds : NSObject { @public NSMutableDictionary *_obj, *_mesh; } @end
@implementation BigSurfMTLMeshBinds @end
static char kNVMTLMeshBinds;

static id nvmtl_mesh_fail(NSError **err, NSString *why) {
    nvlog("mesh pipeline: %s", why.UTF8String);
    if (err) *err = [NSError errorWithDomain:@"NVMTL" code:42 userInfo:@{NSLocalizedDescriptionKey: why}];
    return nil;
}

static NSData *nvmtl_mesh_translate(NSString *ll, NSString *stage, NSString **why) {
    uint32_t idx0 = 0, sz0 = 0; const uint8_t *pay0 = NULL;
    return nvmtl_translate_with_fc(ll, stage, &idx0, &sz0, &pay0, 0, why);
}

static NSData *nvmtl_mesh_translate_fc(NSString *ll, NSString *stage, NSDictionary *fc, NSString **why) {
    size_t n = fc.count;
    if (!n) return nvmtl_mesh_translate(ll, stage, why);
    NSMutableData *st = [NSMutableData dataWithLength:n * (2 * sizeof(uint32_t) + sizeof(void *))];
    uint32_t *idx = st.mutableBytes, *sz = idx + n; const uint8_t **pay = (const uint8_t **)(sz + n);
    NSMutableArray *keep = [NSMutableArray new]; size_t k = 0;
    for (NSString *key in fc) {
        NSArray *b = fc[key];
        if (![b isKindOfClass:[NSArray class]] || !b.count) { if (why) *why = [NSString stringWithFormat:@"function constant %@ has no bytes", key]; return nil; }
        NSMutableData *d = [NSMutableData dataWithLength:b.count];
        for (NSUInteger j = 0; j < b.count; j++) ((uint8_t *)d.mutableBytes)[j] = [b[j] unsignedCharValue];
        [keep addObject:d];
        idx[k] = (uint32_t)key.integerValue; sz[k] = (uint32_t)b.count; pay[k] = d.bytes; k++;
    }
    NSData *r = nvmtl_translate_with_fc(ll, stage, idx, sz, pay, n, why);
    (void)keep;
    return r;
}

static NSString *nvmtl_mesh_text(uint8_t *p, size_t n) {
    if (!p) return nil;
    NSString *s = [[NSString alloc] initWithBytes:p length:(n && p[n-1] == 0) ? n - 1 : n encoding:NSUTF8StringEncoding];
    xlate_free(p, n);
    return s;
}

@implementation BigSurfMTLDevice (B42Mesh)
- (BigSurfMTLRenderPipelineState *)nvmtlMeshVariant:(BigSurfMTLFunction *)mf object:(BigSurfMTLFunction *)of fragment:(id)ffn desc:(MTLMeshRenderPipelineDescriptor *)md
    mode:(uint32_t)mode cap:(uint32_t)cap layout:(uint32_t *)lay kernel:(BigSurfMTLComputePipelineState **)kout object:(BigSurfMTLComputePipelineState **)oout why:(NSString **)why {
    uint8_t *oo = NULL, *ko = NULL, *vo = NULL; size_t on = 0, kn = 0, vn = 0; char e[1024] = {0};
    if (xlate_lower_mesh2(of ? of->_air.UTF8String : NULL, of ? of->_fname.UTF8String : NULL, mf->_air.UTF8String, mf->_fname.UTF8String,
                          mode, cap, &oo, &on, &ko, &kn, &vo, &vn, lay, e, sizeof e) != 0 || !ko || !vo || (mode == 1 && !oo)) {
        if (oo) xlate_free(oo, on); if (ko) xlate_free(ko, kn); if (vo) xlate_free(vo, vn);
        *why = [NSString stringWithFormat:@"\"%@\"%@ did not lower (mode %u): %s", mf->_fname, of ? [NSString stringWithFormat:@" behind \"%@\"", of->_fname] : @"", mode, e[0] ? e : "no reason given"];
        return nil;
    }
    NSString *oll = nvmtl_mesh_text(oo, on), *kll = nvmtl_mesh_text(ko, kn), *vll = nvmtl_mesh_text(vo, vn);
    if (!kll || !vll || (mode == 1 && !oll)) { *why = @"lowered AIR is not UTF-8"; return nil; }
    if (getenv("NVMTL_MESH_DUMP")) {
        NSString *dir = @(getenv("NVMTL_MESH_DUMP"));
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
        [kll writeToFile:[dir stringByAppendingFormat:@"/%@.m%u.kernel.ll", mf->_fname, mode] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        [vll writeToFile:[dir stringByAppendingFormat:@"/%@.m%u.vertex.ll", mf->_fname, mode] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        if (oll) [oll writeToFile:[dir stringByAppendingFormat:@"/%@.object.ll", of->_fname] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    }
    NSString *w = nil; NSError *pe = nil;
    if (mode == 1) {
        NSData *ospv = nvmtl_mesh_translate_fc(oll, @"kernel", of->_fc, &w);
        if (!ospv) { *why = [NSString stringWithFormat:@"object \"%@\" lowered kernel did not translate: %@", of->_fname, w]; return nil; }
        BigSurfMTLFunction *okf = [BigSurfMTLFunction new];
        okf->_spirv = ospv; okf->_fname = of->_fname; okf->_stage = @"kernel"; okf->_air = oll; okf->_lib = of->_lib;
        BigSurfMTLComputePipelineState *op = (BigSurfMTLComputePipelineState *)[self newComputePipelineStateWithFunction:okf error:&pe];
        if (!op) { *why = [NSString stringWithFormat:@"object \"%@\": no compute pipeline (%@)", of->_fname, pe.localizedDescription ?: @"?"]; return nil; }
        *oout = op;
    }
    NSData *kspv = nvmtl_mesh_translate_fc(kll, @"kernel", mf->_fc, &w);
    if (!kspv) { *why = [NSString stringWithFormat:@"\"%@\" lowered kernel (mode %u) did not translate: %@", mf->_fname, mode, w]; return nil; }
    NSData *vspv = nvmtl_mesh_translate(vll, @"vertex", &w);
    if (!vspv) { *why = [NSString stringWithFormat:@"\"%@\" generated vertex (mode %u) did not translate: %@", mf->_fname, mode, w]; return nil; }
    BigSurfMTLFunction *kf = [BigSurfMTLFunction new];
    kf->_spirv = kspv; kf->_fname = mf->_fname; kf->_stage = @"kernel"; kf->_air = kll; kf->_lib = mf->_lib;
    BigSurfMTLComputePipelineState *kp = (BigSurfMTLComputePipelineState *)[self newComputePipelineStateWithFunction:kf error:&pe];
    if (!kp) { *why = [NSString stringWithFormat:@"\"%@\" lowered kernel: no compute pipeline (%@)", mf->_fname, pe.localizedDescription ?: @"?"]; return nil; }
    BigSurfMTLFunction *vf = [BigSurfMTLFunction new];
    vf->_spirv = vspv; vf->_fname = @"m2v_mesh_vs"; vf->_stage = @"vertex"; vf->_air = vll; vf->_lib = mf->_lib;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    if (md.label) d.label = md.label;
    d.vertexFunction = vf; d.fragmentFunction = ffn;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *a = md.colorAttachments[i], *b = d.colorAttachments[i];
        b.pixelFormat = a.pixelFormat; b.blendingEnabled = a.blendingEnabled; b.writeMask = a.writeMask;
        b.sourceRGBBlendFactor = a.sourceRGBBlendFactor; b.destinationRGBBlendFactor = a.destinationRGBBlendFactor; b.rgbBlendOperation = a.rgbBlendOperation;
        b.sourceAlphaBlendFactor = a.sourceAlphaBlendFactor; b.destinationAlphaBlendFactor = a.destinationAlphaBlendFactor; b.alphaBlendOperation = a.alphaBlendOperation;
    }
    d.depthAttachmentPixelFormat = md.depthAttachmentPixelFormat; d.stencilAttachmentPixelFormat = md.stencilAttachmentPixelFormat;
    d.rasterSampleCount = md.rasterSampleCount ?: 1; d.alphaToCoverageEnabled = md.alphaToCoverageEnabled;
    d.fragmentLinkedFunctions = md.fragmentLinkedFunctions;
    d.supportIndirectCommandBuffers = md.supportIndirectCommandBuffers;
    BigSurfMTLRenderPipelineState *ps = (BigSurfMTLRenderPipelineState *)[self newRenderPipelineStateWithDescriptor:d error:&pe];
    if (!ps) { *why = [NSString stringWithFormat:@"\"%@\" + \"%@\": no render pipeline (%@)", mf->_fname, [ffn name], pe.localizedDescription ?: @"?"]; return nil; }
    *kout = kp;
    nvlog("mesh pipeline: \"%s\" mode %u -> %s%lu B kernel + %lu B vertex SPIR-V, block %u B (NV %u NP %u k %u) tr %u rs %u cap %u",
          mf->_fname.UTF8String, mode, of ? "object + " : "", (unsigned long)kspv.length, (unsigned long)vspv.length,
          lay[6], lay[0], lay[1], lay[2], lay[7], lay[8], cap);
    return ps;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)md options:(MTLPipelineOption)o
    reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)err {
    if (err) *err = nil;
    if (r) *r = nil;
    id ofn = md.objectFunction, mfn = md.meshFunction, ffn = md.fragmentFunction;
    if (![mfn isKindOfClass:[BigSurfMTLFunction class]] || ![ffn isKindOfClass:[BigSurfMTLFunction class]] || (ofn && ![ofn isKindOfClass:[BigSurfMTLFunction class]]))
        return nvmtl_mesh_fail(err, [NSString stringWithFormat:@"REFUSED - these functions are not ours: object %s, mesh %s, fragment %s",
                                     ofn ? object_getClassName(ofn) : "-", object_getClassName(mfn), object_getClassName(ffn)]);
    BigSurfMTLFunction *mf = (BigSurfMTLFunction *)mfn, *of = (BigSurfMTLFunction *)ofn;
    { NSString *refused = nvmtl_refused_stage("mesh pipeline", ffn);   // #891: before the mesh stages are lowered
      if (refused) return nvmtl_fail(err, refused); }
    if (![mf->_stage isEqualToString:@"mesh"] || !mf->_air.length)
        return nvmtl_mesh_fail(err, [NSString stringWithFormat:@"REFUSED - \"%@\" is a %@ function with %lu B of AIR, not a [[mesh]] function",
                                     mf->_fname, mf->_stage, (unsigned long)mf->_air.length]);
    if (of && (![of->_stage isEqualToString:@"object"] || !of->_air.length))
        return nvmtl_mesh_fail(err, [NSString stringWithFormat:@"REFUSED - \"%@\" is a %@ function with %lu B of AIR, not an [[object]] function",
                                     of->_fname, of->_stage, (unsigned long)of->_air.length]);
    { NSString *tw = nvmtl_tg_mismatch(mf, md.maxTotalThreadsPerMeshThreadgroup, "mesh pipeline");
      if (!tw && of) tw = nvmtl_tg_mismatch(of, md.maxTotalThreadsPerObjectThreadgroup, "object pipeline");
      if (tw) return nvmtl_fail(err, tw); }
    if (!nvmtl_xlate_ready() || !xlate_lower_mesh2)
        return nvmtl_mesh_fail(err, @"REFUSED - this translator has no nvmtl_lower_mesh2 (rebuild nvmtl_translate-merge with patch_xl_mesh2.py)");
    uint32_t cap = of ? (uint32_t)(md.maxTotalThreadgroupsPerMeshGrid ?: 1024) : 0;
    BigSurfMTLMeshInfo *mi = [BigSurfMTLMeshInfo new]; mi->_name = mf->_fname; mi->_cap = cap;
    NSString *why = nil; BigSurfMTLComputePipelineState *kp = nil, *op = nil;
    BigSurfMTLRenderPipelineState *ps = [self nvmtlMeshVariant:mf object:of fragment:ffn desc:md mode:(of ? 1 : 0) cap:cap layout:mi->_lay kernel:&kp object:&op why:&why];
    if (!ps) return nvmtl_mesh_fail(err, why);
    mi->_k = kp; mi->_o = op;
    mi->_tgMesh = nvmtl_air_max_tg(mf) ?: md.maxTotalThreadsPerMeshThreadgroup;
    mi->_tgObj = of ? (nvmtl_air_max_tg(of) ?: md.maxTotalThreadsPerObjectThreadgroup) : 0;
    mi->_gridAsk = md.maxTotalThreadgroupsPerMeshGrid;
    if (!of) {
        mi->_capi = 16384;
        BigSurfMTLComputePipelineState *ki = nil, *unused = nil; NSString *w2 = nil;
        BigSurfMTLRenderPipelineState *psi = [self nvmtlMeshVariant:mf object:nil fragment:ffn desc:md mode:2 cap:mi->_capi layout:mi->_layi kernel:&ki object:&unused why:&w2];
        if (psi) { mi->_psi = psi; mi->_ki = ki; }
        else { mi->_indWhy = w2; nvlog("mesh pipeline: \"%s\" has NO indirect variant (%s) - drawMeshThreadgroupsWithIndirectBuffer: will be refused; direct draws are unaffected",
                                       mf->_fname.UTF8String, w2.UTF8String); }
    }
    objc_setAssociatedObject(ps, &kNVMTLMeshInfo, mi, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    nvlog("mesh pipeline: \"%s\"%s%s / fragment %s -> %p (indirect variant %s, %lu+%lu constant(s))", mf->_fname.UTF8String, of ? " behind " : "",
          of ? of->_fname.UTF8String : "", [[ffn name] UTF8String], (__bridge void *)ps, of ? "n/a" : (mi->_psi ? "yes" : "NO"),
          (unsigned long)(of ? of->_fc.count : 0), (unsigned long)mf->_fc.count);
    if (r && ps) {
        BigSurfMTLRenderPipelineReflection *rr = [BigSurfMTLRenderPipelineReflection new];
        rr->_o = of ? nvmtl_lowered_stage_arguments(mi->_o, of) : @[];
        rr->_m = nvmtl_lowered_stage_arguments(mi->_k, mf);
        rr->_f = nvmtl_arguments_for_function((BigSurfMTLFunction *)ffn);
        *r = (MTLRenderPipelineReflection *)rr;
    }
    return ps;
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)md options:(MTLPipelineOption)o
    completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)h {
    NSError *e = nil; MTLRenderPipelineReflection *rf = nil;
    id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithMeshDescriptor:md options:o reflection:&rf error:&e];
    if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, rf, e); });
}
@end

@implementation BigSurfMTLRenderCommandEncoder (B42Mesh)
static NSMutableDictionary *nvmtl_mesh_table(BigSurfMTLRenderCommandEncoder *e, BOOL object) {
    BigSurfMTLMeshBinds *mb = objc_getAssociatedObject(e, &kNVMTLMeshBinds);
    if (!mb) { mb = [BigSurfMTLMeshBinds new]; mb->_obj = [NSMutableDictionary new]; mb->_mesh = [NSMutableDictionary new];
               objc_setAssociatedObject(e, &kNVMTLMeshBinds, mb, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
    return object ? mb->_obj : mb->_mesh;
}
static void nvmtl_mesh_note(BigSurfMTLRenderCommandEncoder *e, BOOL object, char kind, NSUInteger i, NSArray *v) {
    NSString *k = [NSString stringWithFormat:@"%c%lu", kind, (unsigned long)i];
    NSMutableDictionary *t = nvmtl_mesh_table(e, object);
    if (v) t[k] = v; else [t removeObjectForKey:k];
}
static void nvmtl_mesh_note_offset(BigSurfMTLRenderCommandEncoder *e, BOOL object, NSUInteger i, NSUInteger off) {
    NSMutableDictionary *t = nvmtl_mesh_table(e, object); NSString *k = [NSString stringWithFormat:@"b%lu", (unsigned long)i];
    NSArray *v = t[k];
    if (v.count == 2) t[k] = @[v[0], @(off)];
    else nvlog("mesh: set%sBufferOffset at %lu with no buffer bound there - ignored", object ? "Object" : "Mesh", (unsigned long)i);
}
static void nvmtl_mesh_replay(BigSurfMTLRenderCommandEncoder *e, NSDictionary *t) {
    for (NSString *k in t) {
        NSArray *v = t[k]; unichar c = [k characterAtIndex:0]; NSUInteger i = (NSUInteger)[[k substringFromIndex:1] integerValue];
        if (c == 'b') {
            if ([v[0] isKindOfClass:[NSData class]]) [e setVertexBytes:[v[0] bytes] length:[v[0] length] atIndex:i];
            else [e setVertexBuffer:v[0] offset:[v[1] unsignedIntegerValue] atIndex:i];
        } else if (c == 't') [e setVertexTexture:v[0] atIndex:i];
        else if (c == 's') {
            if (v.count == 3) [e setVertexSamplerState:v[0] lodMinClamp:[v[1] floatValue] lodMaxClamp:[v[2] floatValue] atIndex:i];
            else [e setVertexSamplerState:v[0] atIndex:i];
        }
    }
}
#define NVMTL_MESH_BINDERS(Stage, OBJ, FWD) \
- (void)set##Stage##Buffer:(id<MTLBuffer>)b offset:(NSUInteger)off atIndex:(NSUInteger)i { nvmtl_mesh_note(self, OBJ, 'b', i, b ? @[b, @(off)] : nil); if (FWD) [self setVertexBuffer:b offset:off atIndex:i]; } \
- (void)set##Stage##BufferOffset:(NSUInteger)off atIndex:(NSUInteger)i { nvmtl_mesh_note_offset(self, OBJ, i, off); if (FWD) [self setVertexBufferOffset:off atIndex:i]; } \
- (void)set##Stage##Buffers:(const id<MTLBuffer> __unsafe_unretained [])b offsets:(const NSUInteger *)o withRange:(NSRange)r { \
    for (NSUInteger k = 0; k < r.length; k++) [self set##Stage##Buffer:b[k] offset:o[k] atIndex:r.location + k]; } \
- (void)set##Stage##Bytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { \
    nvmtl_mesh_note(self, OBJ, 'b', i, b ? @[[NSData dataWithBytes:b length:l]] : nil); if (FWD) [self setVertexBytes:b length:l atIndex:i]; } \
- (void)set##Stage##Texture:(id<MTLTexture>)t atIndex:(NSUInteger)i { nvmtl_mesh_note(self, OBJ, 't', i, t ? @[t] : nil); if (FWD) [self setVertexTexture:t atIndex:i]; } \
- (void)set##Stage##Textures:(const id<MTLTexture> __unsafe_unretained [])t withRange:(NSRange)r { \
    for (NSUInteger k = 0; k < r.length; k++) [self set##Stage##Texture:t[k] atIndex:r.location + k]; } \
- (void)set##Stage##SamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { nvmtl_mesh_note(self, OBJ, 's', i, s ? @[s] : nil); if (FWD) [self setVertexSamplerState:s atIndex:i]; } \
- (void)set##Stage##SamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { \
    nvmtl_mesh_note(self, OBJ, 's', i, s ? @[s, @(lo), @(hi)] : nil); if (FWD) [self setVertexSamplerState:s lodMinClamp:lo lodMaxClamp:hi atIndex:i]; } \
- (void)set##Stage##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s withRange:(NSRange)r { \
    for (NSUInteger k = 0; k < r.length; k++) [self set##Stage##SamplerState:s[k] atIndex:r.location + k]; } \
- (void)set##Stage##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r { \
    for (NSUInteger k = 0; k < r.length; k++) [self set##Stage##SamplerState:s[k] lodMinClamp:lo[k] lodMaxClamp:hi[k] atIndex:r.location + k]; }
NVMTL_MESH_BINDERS(Mesh, NO, YES)
NVMTL_MESH_BINDERS(Object, YES, NO)
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)l atIndex:(NSUInteger)i {
    static int told; if (told++ < 4) nvlog("mesh: setObjectThreadgroupMemoryLength:%lu atIndex:%lu is NOT carried - an object reading that threadgroup memory reads its static size", (unsigned long)l, (unsigned long)i);
}
- (BigSurfMTLBuffer *)nvmtlMeshScratch:(uint64_t)bytes header:(const uint32_t *)h {
    BigSurfMTLBuffer *sb = (BigSurfMTLBuffer *)[(id<MTLDevice>)gNVMTLMainDevice newBufferWithLength:(NSUInteger)bytes options:MTLResourceStorageModePrivate];
    if (!sb) { nvlog("mesh: %llu B scratch buffer allocation FAILED - NOT drawn", bytes); return nil; }
    BigSurfMTLBuffer *hb = [BigSurfMTLBuffer new];
    if (nvmtl_vk_buffer_create(32, 1, &hb->_b) || !hb->_b.map) { nvlog("mesh: header staging buffer FAILED - NOT drawn"); return nil; }
    memcpy(hb->_b.map, h, 32);
    if (!_cb->_resources) _cb->_resources = [BigSurfMTLResSet new];
    if (!_cb->_scratch) _cb->_scratch = [NSMutableArray new];
    [_cb->_resources addObject:sb]; [_cb->_scratch addObject:hb];
    nvmtl_vk_cmd_end_render(&_cb->_c);
    nvmtl_vk_cmd_barrier(&_cb->_c);
    if (nvmtl_vk_cmd_fill_buffer(&_cb->_c, &sb->_b, 0, (size_t)bytes, 0)) nvlog("mesh: scratch clear FAILED - counts may be stale");
    nvmtl_vk_cmd_barrier(&_cb->_c);
    if (nvmtl_vk_cmd_copy_buffer(&_cb->_c, &hb->_b, 0, &sb->_b, 0, 32)) nvlog("mesh: header copy FAILED - the draw reads zero args");
    nvmtl_vk_cmd_barrier(&_cb->_c);
    return sb;
}
- (BOOL)nvmtlMeshResume {
    if (![self nvmtlBeginPassLoad:NVMTL_LOAD_ALL]) {
        _begun = NO; nvlog("mesh: render pass could not RESUME after the mesh stage - the rest of this encoder is not drawn"); return NO; }
    nvmtl_vk_cmd_set_cull(&_cb->_c, _cull);
    if (_hasVP) nvmtl_vk_cmd_set_viewport(&_cb->_c, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
    if (_hasSC) nvmtl_vk_cmd_set_scissor(&_cb->_c, (int32_t)_sc[0], (int32_t)_sc[1], _sc[2], _sc[3]);
    [self nvmtlApplyDepthStencil];
    return YES;
}
- (void)nvmtlMeshObjectDraw:(MTLSize)g object:(MTLSize)ot mesh:(MTLSize)mt info:(BigSurfMTLMeshInfo *)mi {
    uint64_t nobj = (uint64_t)g.width * g.height * g.depth;
    if (!nobj || !ot.width || !ot.height || !ot.depth || !mt.width || !mt.height || !mt.depth) return;
    uint32_t tr = mi->_lay[7], rs = mi->_lay[8], block = mi->_lay[6];
    uint64_t bytes = tr + nobj * rs + nobj * (uint64_t)mi->_cap * block;
    if (bytes > 0x7fffffffull) { nvlog("mesh: %llu objects x (%u rec + %u x %u B) = %llu B scratch does not fit - NOT drawn", nobj, rs, mi->_cap, block, bytes); return; }
    uint32_t h[8] = { 0, (uint32_t)nobj, 1, 0,   0, (uint32_t)nobj, 0, 0 };
    BigSurfMTLBuffer *sb = [self nvmtlMeshScratch:bytes header:h];
    if (!sb) return;
    [_cb->_resources addObject:mi->_k]; [_cb->_resources addObject:mi->_o]; [_cb->_resources addObject:_ps];
    BigSurfMTLMeshBinds *mb = objc_getAssociatedObject(self, &kNVMTLMeshBinds);
    nvmtl_mesh_replay(self, mb ? mb->_obj : nil);
    nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 29, &sb->_b, 0);
    nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 30, &sb->_b, 0);
    nvmtl_bind_embedded(_cb, NVMTL_SET_VERTEX, mi->_o->_function, nvmtl_enc_bufs(self, YES));
    uint32_t ol[3] = { (uint32_t)ot.width, (uint32_t)ot.height, (uint32_t)ot.depth };
    uint32_t tt[3] = { (uint32_t)(g.width * ot.width), (uint32_t)(g.height * ot.height), (uint32_t)(g.depth * ot.depth) };
    nvmtl_vk_cmd_dispatch_threads(&_cb->_c, &mi->_o->_p, tt, ol);
    nvmtl_vk_cmd_barrier(&_cb->_c);
    nvmtl_mesh_replay(self, mb ? mb->_mesh : nil);
    nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 29, &sb->_b, 0);
    nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 30, &sb->_b, 0);
    nvmtl_bind_embedded(_cb, NVMTL_SET_VERTEX, mi->_k->_function, nvmtl_enc_bufs(self, YES));
    uint32_t ml[3] = { (uint32_t)mt.width, (uint32_t)mt.height, (uint32_t)mt.depth };
    nvmtl_vk_cmd_dispatch_indirect_tg(&_cb->_c, &mi->_k->_p, &sb->_b, 0, ml);
    nvmtl_vk_cmd_barrier(&_cb->_c);
    if (![self nvmtlMeshResume]) return;
    MTLPrimitiveType pt = mi->_lay[2] == 3 ? MTLPrimitiveTypeTriangle : mi->_lay[2] == 2 ? MTLPrimitiveTypeLine : MTLPrimitiveTypePoint;
    static int told; if (told++ < 4) nvlog("mesh: \"%s\" %llu object threadgroup(s) x %ux%ux%u, mesh %ux%ux%u, cap %u -> %llu B scratch", mi->_name.UTF8String,
                                             nobj, ol[0], ol[1], ol[2], ml[0], ml[1], ml[2], mi->_cap, bytes);
    [self drawPrimitives:pt indirectBuffer:(id<MTLBuffer>)sb indirectBufferOffset:16];
}
- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)ot threadsPerMeshThreadgroup:(MTLSize)mt {
    if (!_begun || !_ps) { nvlog("mesh: draw with no pipeline set"); return; }
    BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(_ps, &kNVMTLMeshInfo);
    if (!mi) { nvlog("mesh: drawMeshThreadgroups with a pipeline that has no mesh stage (%s) - NOT drawn", _ps->_fname.UTF8String); return; }
    if (mi->_o) { [self nvmtlMeshObjectDraw:g object:ot mesh:mt info:mi]; return; }
    uint64_t T = (uint64_t)g.width * g.height * g.depth, bytes = T * mi->_lay[6], verts = T * mi->_lay[1] * mi->_lay[2];
    if (!T || !mt.width || !mt.height || !mt.depth) return;
    if (bytes > 0x7fffffffull || verts > 0xffffffffull) { nvlog("mesh: %llu threadgroups x %u B does not fit - NOT drawn", T, mi->_lay[6]); return; }
    BigSurfMTLBuffer *sb = (BigSurfMTLBuffer *)[(id<MTLDevice>)gNVMTLMainDevice newBufferWithLength:(NSUInteger)bytes options:MTLResourceStorageModePrivate];
    if (!sb) { nvlog("mesh: %llu B scratch buffer allocation FAILED - NOT drawn", bytes); return; }
    if (!_cb->_resources) _cb->_resources = [BigSurfMTLResSet new];
    [_cb->_resources addObject:sb]; [_cb->_resources addObject:mi->_k]; [_cb->_resources addObject:_ps];
    nvmtl_vk_cmd_end_render(&_cb->_c);
    nvmtl_vk_cmd_barrier(&_cb->_c);
    if (nvmtl_vk_cmd_fill_buffer(&_cb->_c, &sb->_b, 0, (size_t)bytes, 0)) nvlog("mesh: scratch clear FAILED - counts may be stale");
    nvmtl_vk_cmd_barrier(&_cb->_c);
    nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 30, &sb->_b, 0);
    nvmtl_bind_embedded(_cb, NVMTL_SET_VERTEX, mi->_k->_function, nvmtl_enc_bufs(self, YES));
    uint32_t l[3] = { (uint32_t)mt.width, (uint32_t)mt.height, (uint32_t)mt.depth };
    uint32_t t[3] = { (uint32_t)(g.width * mt.width), (uint32_t)(g.height * mt.height), (uint32_t)(g.depth * mt.depth) };
    nvmtl_vk_cmd_dispatch_threads(&_cb->_c, &mi->_k->_p, t, l);
    nvmtl_vk_cmd_barrier(&_cb->_c);
    if (![self nvmtlBeginPassLoad:NVMTL_LOAD_ALL]) {
        _begun = NO; nvlog("mesh: render pass could not RESUME after the mesh stage - the rest of this encoder is not drawn"); return; }
    nvmtl_vk_cmd_set_cull(&_cb->_c, _cull);
    if (_hasVP) nvmtl_vk_cmd_set_viewport(&_cb->_c, _vp[0], _vp[1], _vp[2], _vp[3], _vp[4], _vp[5]);
    if (_hasSC) nvmtl_vk_cmd_set_scissor(&_cb->_c, (int32_t)_sc[0], (int32_t)_sc[1], _sc[2], _sc[3]);
    [self nvmtlApplyDepthStencil];
    MTLPrimitiveType pt = mi->_lay[2] == 3 ? MTLPrimitiveTypeTriangle : mi->_lay[2] == 2 ? MTLPrimitiveTypeLine : MTLPrimitiveTypePoint;
    static int told; if (told++ < 4) nvlog("mesh: \"%s\" %llu threadgroup(s) x %ux%ux%u -> %llu B scratch, %llu vertices", mi->_name.UTF8String,
                                             T, l[0], l[1], l[2], bytes, verts);
    [self drawPrimitives:pt vertexStart:0 vertexCount:(NSUInteger)verts instanceCount:1 baseInstance:0];
}
- (void)drawMeshThreads:(MTLSize)n threadsPerObjectThreadgroup:(MTLSize)ot threadsPerMeshThreadgroup:(MTLSize)mt {
    if (!mt.width || !mt.height || !mt.depth) return;
    MTLSize g = MTLSizeMake((n.width + mt.width - 1) / mt.width, (n.height + mt.height - 1) / mt.height, (n.depth + mt.depth - 1) / mt.depth);
    [self drawMeshThreadgroups:g threadsPerObjectThreadgroup:ot threadsPerMeshThreadgroup:mt];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)off
    threadsPerObjectThreadgroup:(MTLSize)ot threadsPerMeshThreadgroup:(MTLSize)mt {
    if (!_begun || !_ps) { nvlog("mesh: indirect draw with no pipeline set"); return; }
    BigSurfMTLMeshInfo *mi = objc_getAssociatedObject(_ps, &kNVMTLMeshInfo);
    if (!mi) { nvlog("mesh: drawMeshThreadgroupsWithIndirectBuffer: with a pipeline that has no mesh stage (%s) - NOT drawn", _ps->_fname.UTF8String); return; }
    static int told42c;
    if (mi->_o) { if (told42c++ < 4) nvlog("mesh: \"%s\" object stage + INDIRECT draw is batch 42c - NOT drawn", mi->_name.UTF8String); return; }
    if (!mi->_psi) { if (told42c++ < 4) nvlog("mesh: \"%s\" has no indirect variant (%s) - NOT drawn", mi->_name.UTF8String, mi->_indWhy.UTF8String ?: "?"); return; }
    BigSurfMTLBuffer *ab = (BigSurfMTLBuffer *)b;
    if (!ab || off + 12 > ab->_b.size) { nvlog("mesh: indirect buffer %p offset %lu does not hold 12 bytes - NOT drawn", (__bridge void *)b, (unsigned long)off); return; }
    if (!mt.width || !mt.height || !mt.depth) return;
    uint32_t tr = mi->_layi[7], block = mi->_layi[6];
    uint64_t bytes = tr + 16 + (uint64_t)mi->_capi * block;
    uint32_t h[8] = { 0, 1, 1, 0,   0, 1, 0, 0 };
    nvmtl_buffer_sync_in(ab);
    nvmtl_retain_resource(_cb, ab);
    BigSurfMTLBuffer *sb = [self nvmtlMeshScratch:bytes header:h];
    if (!sb) return;
    if (nvmtl_vk_cmd_copy_buffer(&_cb->_c, &ab->_b, off, &sb->_b, tr, 12)) nvlog("mesh: indirect grid copy FAILED - the kernel reads a zero grid");
    nvmtl_vk_cmd_barrier(&_cb->_c);
    [_cb->_resources addObject:mi->_ki]; [_cb->_resources addObject:mi->_psi];
    nvmtl_vk_bind_buffer(&_cb->_c, NVMTL_SET_VERTEX, 30, &sb->_b, 0);
    nvmtl_bind_embedded(_cb, NVMTL_SET_VERTEX, mi->_ki->_function, nvmtl_enc_bufs(self, YES));
    uint32_t ml[3] = { (uint32_t)mt.width, (uint32_t)mt.height, (uint32_t)mt.depth };
    nvmtl_vk_cmd_dispatch_indirect_tg(&_cb->_c, &mi->_ki->_p, &ab->_b, off, ml);
    nvmtl_vk_cmd_barrier(&_cb->_c);
    if (![self nvmtlMeshResume]) return;
    MTLPrimitiveType pt = mi->_layi[2] == 3 ? MTLPrimitiveTypeTriangle : mi->_layi[2] == 2 ? MTLPrimitiveTypeLine : MTLPrimitiveTypePoint;
    static int told; if (told++ < 4) nvlog("mesh: \"%s\" INDIRECT from %p+%lu, mesh %ux%ux%u, cap %u -> %llu B scratch", mi->_name.UTF8String,
                                             (__bridge void *)b, (unsigned long)off, ml[0], ml[1], ml[2], mi->_capi, bytes);
    BigSurfMTLRenderPipelineState *keep = _ps; _ps = mi->_psi;
    [self drawPrimitives:pt indirectBuffer:(id<MTLBuffer>)sb indirectBufferOffset:16];
    _ps = keep;
}
@end
