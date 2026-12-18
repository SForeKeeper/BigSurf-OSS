#ifndef NVMTL_BSN_LIB_H
#define NVMTL_BSN_LIB_H
// libbigsurf_air2nir.dylib as the plugin loads it (#105 N6.3, plan 3.2 items 6-7): dlopen'd beside the ICD at the first
// compile under a nir route, never under spirv. Plain C, so the host test loads the arm64 host build through it.
//
// The nir cache tag is "sha256-" SHA-256("<dylib digest hex>+<bsn_build_id()>"); the dylib digest comes from
// Contents/Resources/libbigsurf_air2nir.dylib.sha256 ("<LC_UUID> <sha256 hex>\n", written by
// tools/stage-metal-plugin.py like the translator's) when its UUID is the loaded image's, else from hashing the file.
// When the kit names the build id its ICD was built with (Contents/Resources/libbigsurf_air2nir.build-id, one line),
// a library of another build is refused here; the ICD refuses such containers in any case (bsn_container_view).
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <CommonCrypto/CommonDigest.h>
#include "nvmtl_xlate_tag.h"
#include "../../SurfinAir/frontend/bsn.h"

typedef int (*nvmtl_bsn_compile_fn)(const void *, size_t, const char *, uint32_t, const bsn_constant *, uint32_t,
                                    const bsn_options *, void **, size_t *, char *, size_t);
typedef int (*nvmtl_bsn_link_fn)(const void *, size_t, const void *, size_t, void **, size_t *, char *, size_t);
typedef void (*nvmtl_bsn_free_fn)(void *, size_t);
typedef const char *(*nvmtl_bsn_build_id_fn)(void);

typedef struct {
    void *handle;
    nvmtl_bsn_compile_fn compile;
    nvmtl_bsn_link_fn link;
    nvmtl_bsn_free_fn release;
    char build_id[BSN_BUILD_ID_BYTES];
    char tag[80];                        // "sha256-<64 hex>"
    char why[512];                       // why the library is not usable (empty when it is)
} nvmtl_bsn_lib;

// The library beside the ICD at icd_path ("<dir>/libbigsurf_air2nir.dylib"). 0 when it fits.
static inline int nvmtl_bsn_lib_path(const char *icd_path, char *out, size_t cap)
{
    const char *slash = icd_path ? strrchr(icd_path, '/') : NULL;
    if (!slash) return -1;
    const int n = snprintf(out, cap, "%.*s/libbigsurf_air2nir.dylib", (int)(slash - icd_path), icd_path);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}
// A build id as bsn_build_id() spells it: "<commit>+<digest>", printable, shorter than BSN_BUILD_ID_BYTES.
static inline int nvmtl_bsn_build_id_ok(const char *id)
{
    if (!id) return 0;
    const size_t n = strnlen(id, BSN_BUILD_ID_BYTES);
    if (!n || n >= BSN_BUILD_ID_BYTES) return 0;
    const char *plus = strchr(id, '+');
    if (!plus || plus == id || !plus[1]) return 0;
    for (size_t i = 0; i < n; i++) if (id[i] <= ' ' || id[i] > '~') return 0;
    return 1;
}
// The nir tag from the dylib's digest ("sha256-<hex>", nvmtl_xlate_tag_*) and its build id.
static inline void nvmtl_bsn_tag_of(const char *dylib_tag, const char *build_id, char *tag, size_t cap)
{
    char text[sizeof ((nvmtl_bsn_lib *)0)->tag + BSN_BUILD_ID_BYTES + 2];
    const int n = snprintf(text, sizeof text, "%s+%s", dylib_tag, build_id);
    uint8_t d[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(text, (CC_LONG)(n > 0 ? n : 0), d);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    snprintf(tag, cap, "sha256-%s", hex);
}
// Loads the library at path. sidecar/uuid: the tag sidecar and the loaded image's LC_UUID (NULL: hash the file);
// expected: the build id the kit's ICD was built with (NULL: not known to the plugin). 0 and a usable *l, or -1 and
// l->why set (the handle is closed).
static inline int nvmtl_bsn_lib_open_with_sidecar(nvmtl_bsn_lib *l, const char *path, const char *sidecar,
                                                 const char *(*uuid_of)(void *), const char *expected, int require_sidecar)
{
    memset(l, 0, sizeof *l);
    l->handle = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
    if (!l->handle) { const char *e = dlerror(); snprintf(l->why, sizeof l->why, "dlopen %s: %s", path ? path : "(no path)", e ? e : "?"); return -1; }
    l->compile = (nvmtl_bsn_compile_fn)dlsym(l->handle, "bsn_compile");
    l->link = (nvmtl_bsn_link_fn)dlsym(l->handle, "bsn_link");
    l->release = (nvmtl_bsn_free_fn)dlsym(l->handle, "bsn_free");
    nvmtl_bsn_build_id_fn bid = (nvmtl_bsn_build_id_fn)dlsym(l->handle, "bsn_build_id");
    const char *id = bid ? bid() : NULL;
    if (!l->compile || !l->link || !l->release || !bid)
        snprintf(l->why, sizeof l->why, "%s lacks bsn_compile/bsn_link/bsn_free/bsn_build_id", path);
    else if (!nvmtl_bsn_build_id_ok(id))
        snprintf(l->why, sizeof l->why, "%s reports a malformed build id", path);
    else if (expected && strcmp(id, expected))
        snprintf(l->why, sizeof l->why, "%s is build %s, the ICD is build %s", path, id, expected);
    if (l->why[0]) { dlclose(l->handle); l->handle = NULL; return -1; }
    snprintf(l->build_id, sizeof l->build_id, "%s", id);
    char digest[80] = "";
    const char *uuid = uuid_of ? uuid_of((void *)l->compile) : NULL;
    const int has_sidecar = sidecar && uuid && !nvmtl_xlate_tag_sidecar(sidecar, uuid, digest, sizeof digest);
    if (require_sidecar && !has_sidecar) {
        snprintf(l->why, sizeof l->why, "%s has no matching UUID/digest sidecar", path);
        dlclose(l->handle); l->handle = NULL; return -1;
    }
    if (!has_sidecar &&
        nvmtl_xlate_tag_hash(path, digest, sizeof digest)) {
        snprintf(l->why, sizeof l->why, "%s cannot be read to tag its cache", path);
        dlclose(l->handle); l->handle = NULL; return -1;
    }
    nvmtl_bsn_tag_of(digest, l->build_id, l->tag, sizeof l->tag);
    return 0;
}
static inline int nvmtl_bsn_lib_open(nvmtl_bsn_lib *l, const char *path, const char *sidecar, const char *(*uuid_of)(void *),
                                     const char *expected)
{
    return nvmtl_bsn_lib_open_with_sidecar(l, path, sidecar, uuid_of, expected, 0);
}
// One line of a small text file (the kit's build-id file), trailing newline removed; 0 when read.
static inline int nvmtl_bsn_read_line(const char *path, char *out, size_t cap)
{
    FILE *f = path ? fopen(path, "r") : NULL;
    if (!f) return -1;
    const int ok = fgets(out, (int)cap, f) != NULL;
    fclose(f);
    if (!ok) return -1;
    out[strcspn(out, "\r\n")] = 0;
    return out[0] ? 0 : -1;
}
#endif
