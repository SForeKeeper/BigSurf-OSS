// The address lowering's plugin side (PLAN-rest R2), included once by nvmtl_vk.c after the translator pointers,
// nvmtl_table_ubo and nvmtl_align_guard_on: everything between the module a pipeline asks for and the bytes the al2
// cache stores, apart from libnvmtl_translate. build.py hashes this file and the three SPIR-V passes it includes into
// NVMTL_AL_SALT, the al2 key's salt, so a plugin update that changes none of them keeps the cache.
#ifndef NVMTL_ADDR_POST_H
#define NVMTL_ADDR_POST_H
#include "nvmtl_physical_bounds.h"
#include "nvmtl_independent_helpers.h"
static NSData *nvmtl_safe_physical_shader(const void *data, size_t len) {
    if (len % sizeof(uint32_t)) { nvlog("physical bounds: malformed shader size"); return nil; }
    NSMutableData *result = [NSMutableData dataWithBytes:data length:len];
    int n = nvmtl_relax_physical_bounds(result.mutableBytes, len / sizeof(uint32_t));
    if (n < 0) { nvlog("physical bounds: malformed shader or allocation failure"); return nil; }
    if (n) nvlog("physical bounds: relaxed %d allocation-relative access chains", n);
    return nvmtl_independent_helpers(result);
}
#include "nvmtl_readonly_metadata.h"
static int nvmtl_spirv_ssbo_table(const void *spv, size_t n)
{
    const uint32_t *w = (const uint32_t *)spv; size_t nw = n / 4;
    if (nw < 5 || w[0] != 0x07230203u) return 0;
    uint32_t tid = 0;
    for (size_t i = 5; i < nw; ) { uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) return 0;
        if (op == 71 && len >= 4 && w[i + 2] == 33 && w[i + 3] == 640) tid = w[i + 1];
        i += len; }
    if (!tid) return 0;
    for (size_t i = 5; i < nw; ) { uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) return 0;
        if (op == 59 && len >= 4 && w[i + 2] == tid) return w[i + 3] == 12;
        i += len; }
    return 0;
}
static _Atomic unsigned long long g_g1_refused;
static NSData *nvmtl_address_shader_g0(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    if (info) memset(info, 0, 4 * sizeof *info);
    __attribute__((objc_precise_lifetime)) NSData *prepared = nvmtl_preserve_readonly_metadata([NSData dataWithBytes:data length:len]);
    data = prepared.bytes; len = prepared.length;
    static unsigned said;
    if (!nvmtl_xlate_ready() || !xlate_lower || !xlate_free) {
        if (said++ < 40) nvlog("address lowering UNAVAILABLE (translator exports no nvmtl_lower_buffer_addresses): shader kept as-is");
        return nvmtl_safe_physical_shader(data, len);
    }
    uint8_t *out = NULL; size_t n = 0; char err[512] = {0};
    const int ubo = nvmtl_table_ubo();
    const int ex = xlate_lower_ex && (nvmtl_align_guard_on() || ubo);
    if (ex ? xlate_lower_ex(data, len, flags | (ubo ? 2u : 0u), &out, &n, info, err, sizeof err) : xlate_lower(data, len, &out, &n, err, sizeof err)) {
        if (info) memset(info, 0, 4 * sizeof *info);
        if (said++ < 40) nvlog("address lowering REFUSED, shader kept as-is: %s", err);
        return nvmtl_safe_physical_shader(data, len);
    }
    if (info && !nvmtl_align_guard_on()) memset(info, 0, 4 * sizeof *info);
    NSData *result = nvmtl_safe_physical_shader(out, n); xlate_free(out, n); return result;
}
static NSData *nvmtl_address_shader_g_uncached(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    NSData *d = nvmtl_address_shader_g0(data, len, flags, info);
    if (d && nvmtl_table_ubo() && nvmtl_spirv_ssbo_table(d.bytes, d.length)) {
        const unsigned long long k = atomic_fetch_add(&g_g1_refused, 1) + 1;
        if (k <= 16 || !(k & (k - 1))) nvlog("G1: a module still declares a STORAGE-buffer table at 640 while the table is Uniform - REFUSED (%llu so far; NVMTL_TABLE_SSBO=1 restores it)", k);
        return nil;
    }
    return d;
}
#endif
