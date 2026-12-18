// #619 follow-up, host tests only: a libbigsurf_air2nir.dylib stand-in that refuses the entries named in
// BSN_TEST_REFUSE (comma-separated) as the frontend refuses ("[<code> @<site>] <text>", bsn.h) and passes every other
// call to the real library at BSN_TEST_REAL, so the plugin's refusal records can be driven over the noop xe shim.
// Build: xcrun clang -arch x86_64 -dynamiclib -Wall -Wextra -Werror tests/RefuseFrontend.c -o libbigsurf_air2nir.dylib
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*compile_fn)(const void *, size_t, const char *, uint32_t, const void *, uint32_t, const void *, void **, size_t *, char *, size_t);
typedef int (*link_fn)(const void *, size_t, const void *, size_t, void **, size_t *, char *, size_t);
typedef void (*free_fn)(void *, size_t);
typedef const char *(*id_fn)(void);

static void *real(const char *name)
{
    static void *h;
    if (!h) h = dlopen(getenv("BSN_TEST_REAL"), RTLD_NOW | RTLD_LOCAL);
    return h ? dlsym(h, name) : NULL;
}
static int refused(const char *entry)
{
    const char *list = getenv("BSN_TEST_REFUSE");
    const size_t n = entry ? strlen(entry) : 0;
    for (const char *p = list; p && *p; ) {
        const char *c = strchr(p, ',');
        const size_t k = c ? (size_t)(c - p) : strlen(p);
        if (k == n && !strncmp(p, entry, n)) return 1;
        p = c ? c + 1 : p + k;
    }
    return 0;
}
__attribute__((visibility("default"))) int bsn_compile(const void *bc, size_t len, const char *entry, uint32_t stage, const void *cs,
                                                       uint32_t nc, const void *o, void **out, size_t *out_len, char *err, size_t err_len)
{
    if (refused(entry)) {
        if (err && err_len) snprintf(err, err_len, "[test-refusal @RefuseFrontend.c:1] refused by the test: %s", entry);
        *out = NULL; *out_len = 0;
        return -2;
    }
    compile_fn f = (compile_fn)real("bsn_compile");
    return f ? f(bc, len, entry, stage, cs, nc, o, out, out_len, err, err_len) : -10;
}
__attribute__((visibility("default"))) int bsn_link(const void *a, size_t an, const void *b, size_t bn, void **out, size_t *out_len, char *err, size_t err_len)
{
    link_fn f = (link_fn)real("bsn_link");
    return f ? f(a, an, b, bn, out, out_len, err, err_len) : -10;
}
__attribute__((visibility("default"))) void bsn_free(void *p, size_t n)
{
    free_fn f = (free_fn)real("bsn_free");
    if (f) f(p, n);
}
__attribute__((visibility("default"))) const char *bsn_build_id(void)
{
    id_fn f = (id_fn)real("bsn_build_id");
    return f ? f() : "";
}
