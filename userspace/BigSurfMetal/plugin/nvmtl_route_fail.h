#ifndef NVMTL_ROUTE_FAIL_H
#define NVMTL_ROUTE_FAIL_H
// Refusal records (#619 follow-up): under a nir route, a function the direct route (AIR -> NIR) refuses is written
// once per process as the inputs of that compile, so the refusal can be replayed on the host (tools/route-ledger.py
// verify) and the compiler work ranked by what it blocks. Two files beside the route counter file
// (nvmtl_route_stats.h: NVMTL_ROUTE_STATS_DIR, or the process's own temporary directory when its sandbox may not create
// files there; asked without trying, so a refused create is never reported):
//   .nvmtl-air.<AIR SHA-256>              the function's AIR bitcode (and each linked function's), written once by
//                                         whichever process refuses it first; at most NVMTL_ROUTE_FAIL_AIR_MAX bytes
//   .nvmtl-fail.<id>.<program>.<uid>      the record: key=value lines (nvmtl_route_fail_format)
// id: SHA-256 over the AIR hash, stage, entry, function constants, compile options and linked functions, first 16
// bytes: one record per distinct compile. The names start with '.', so bigsurf-shaderfill's intake leaves them
// (nvmtl_spool_intake). A process writes at most NVMTL_ROUTE_FAIL_MAX records; later refusals are counted only.
// The reason a refusal carries is "[<code>( @<site>)?] <detail>": code is stable ([A-Za-z0-9._-]), given where the
// refusal is made (bsn_compile's text, bsn.h, or the plugin's own check in NVMTLShaderRoute.m). Plain C.
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#define NVMTL_ROUTE_FAIL_PREFIX ".nvmtl-fail."
#define NVMTL_ROUTE_AIR_PREFIX ".nvmtl-air."
#define NVMTL_ROUTE_FAIL_MAX 64
#define NVMTL_ROUTE_FAIL_AIR_MAX (4u << 20)
#define NVMTL_ROUTE_FAIL_TEXT 65536
#define NVMTL_ROUTE_FAIL_CODE 64

// The code of a bsn_status (bsn.h), for a frontend library that predates refusal codes.
static inline const char *nvmtl_route_fail_status_code(int status)
{
    switch (status) {
    case -1: return "argument"; case -2: return "frontend"; case -3: return "adapter"; case -4: return "tessellation";
    case -5: return "mesh"; case -6: return "linked-extern"; case -7: return "visible-function-table";
    case -8: return "build-id"; case -9: return "container"; default: return "internal";
    }
}
static inline int nvmtl_route_fail_code_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}
// Splits "[<code>( @<site>)?] <detail>" into code, site ("" when none) and *detail. A reason without a code is code
// "uncoded" with the whole text as detail. Returns 1 when the reason carried a code.
static inline int nvmtl_route_fail_parse(const char *reason, char code[NVMTL_ROUTE_FAIL_CODE], char *site, size_t site_cap,
                                         const char **detail)
{
    const char *r = reason ? reason : "";
    snprintf(code, NVMTL_ROUTE_FAIL_CODE, "uncoded"); if (site_cap) site[0] = 0; *detail = r;
    if (r[0] != '[') return 0;
    size_t n = 1;
    while (nvmtl_route_fail_code_char(r[n])) n++;
    if (n == 1 || n - 1 >= NVMTL_ROUTE_FAIL_CODE || (r[n] != ']' && (r[n] != ' ' || r[n + 1] != '@'))) return 0;
    const char *close = strchr(r + n, ']');
    if (!close) return 0;
    snprintf(code, NVMTL_ROUTE_FAIL_CODE, "%.*s", (int)(n - 1), r + 1);
    if (r[n] == ' ' && site_cap) snprintf(site, site_cap, "%.*s", (int)(close - (r + n + 2)), r + n + 2);
    *detail = close[1] == ' ' ? close + 2 : close + 1;
    return 1;
}

// The process's records so far: ids written (or tried), and refusals past the cap.
typedef struct { unsigned n; unsigned long dropped; uint8_t id[NVMTL_ROUTE_FAIL_MAX][16]; } nvmtl_route_fail_seen;
// 1: a new id, to be written (now remembered); 0: this process recorded it already; -1: past the cap (counted).
static inline int nvmtl_route_fail_admit(nvmtl_route_fail_seen *s, const uint8_t id[16])
{
    for (unsigned i = 0; i < s->n; i++) if (!memcmp(s->id[i], id, 16)) return 0;
    if (s->n == NVMTL_ROUTE_FAIL_MAX) { s->dropped++; return -1; }
    memcpy(s->id[s->n++], id, 16);
    return 1;
}

typedef struct { uint32_t index, type, length; const uint8_t *bytes; } nvmtl_route_fail_constant;
typedef struct { const char *symbol, *function; uint8_t sha[32]; } nvmtl_route_fail_linked;
// One refused compile. options: the bsn_options bytes up to n_linked (the compiler's inputs besides bitcode, entry,
// stage, constants and linked functions), or NULL for a refusal made before the options were (a plugin check).
typedef struct {
    const char *program, *route, *plugin, *frontend, *stage, *entry, *reason, *library;
    int pid, status;                     // status: bsn_compile's return, or 0 for the plugin's own refusal
    unsigned uid;
    long when;
    uint8_t air_sha[32]; size_t air_bytes; int air_kept;
    const uint8_t *library_sha;          // 32 bytes or NULL
    uint32_t n_constants; const nvmtl_route_fail_constant *constants;
    const void *options; size_t options_len;
    uint32_t n_linked; const nvmtl_route_fail_linked *linked;
} nvmtl_route_fail;

static inline void nvmtl_route_fail_hex(const uint8_t *b, size_t n, char *out)
{
    static const char x[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = x[b[i] >> 4]; out[2 * i + 1] = x[b[i] & 15]; }
    out[2 * n] = 0;
}
// The record's id: what makes two compiles the same one.
static inline void nvmtl_route_fail_id(const nvmtl_route_fail *f, uint8_t id[16])
{
    CC_SHA256_CTX k; CC_SHA256_Init(&k); uint8_t d[32];
    CC_SHA256_Update(&k, "bsn-fail1", 9); CC_SHA256_Update(&k, f->air_sha, 32);
    const char *st = f->stage ? f->stage : "", *en = f->entry ? f->entry : "";
    CC_SHA256_Update(&k, st, (CC_LONG)strlen(st) + 1); CC_SHA256_Update(&k, en, (CC_LONG)strlen(en) + 1);
    for (uint32_t i = 0; i < f->n_constants; i++) {
        const uint32_t h[3] = { f->constants[i].index, f->constants[i].type, f->constants[i].length };
        CC_SHA256_Update(&k, h, sizeof h); CC_SHA256_Update(&k, f->constants[i].bytes, f->constants[i].length);
    }
    const uint32_t ol = (uint32_t)f->options_len; CC_SHA256_Update(&k, &ol, sizeof ol);
    if (f->options_len) CC_SHA256_Update(&k, f->options, (CC_LONG)f->options_len);
    for (uint32_t i = 0; i < f->n_linked; i++) {
        const char *ls = f->linked[i].symbol ? f->linked[i].symbol : "";
        CC_SHA256_Update(&k, ls, (CC_LONG)strlen(ls) + 1); CC_SHA256_Update(&k, f->linked[i].sha, 32);
    }
    CC_SHA256_Final(d, &k); memcpy(id, d, 16);
}
// .nvmtl-fail.<id hex>.<program>.<uid> (the program reduced as nvmtl_route_stats_name reduces it). 0 on success.
static inline int nvmtl_route_fail_name(const uint8_t id[16], const char *prog, unsigned uid, char *out, size_t cap)
{
    char h[33], p[64]; size_t i = 0;
    nvmtl_route_fail_hex(id, 16, h);
    for (const char *q = prog && *prog ? prog : "unknown"; *q && i < sizeof p - 1; q++)
        p[i++] = nvmtl_route_fail_code_char(*q) ? *q : '_';
    p[i] = 0;
    const int n = snprintf(out, cap, NVMTL_ROUTE_FAIL_PREFIX "%s.%s.%u", h, p, uid);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}
static inline void nvmtl_route_air_name(const uint8_t sha[32], char out[80])
{
    char h[65]; nvmtl_route_fail_hex(sha, 32, h); snprintf(out, 80, NVMTL_ROUTE_AIR_PREFIX "%s", h);
}

// The record's text. Tabs, newlines and carriage returns in names and the detail become blanks. -1 when it does not fit.
static inline int nvmtl_route_fail_format(const nvmtl_route_fail *f, char *out, size_t cap)
{
    size_t n = 0;
#define NVMTL_RF_PUT(...) do { const int k_ = snprintf(out + n, n < cap ? cap - n : 0, __VA_ARGS__); if (k_ < 0) return -1; n += (size_t)k_; } while (0)
#define NVMTL_RF_FIELD(v) do { const size_t s_ = n; NVMTL_RF_PUT("%s", (v) && *(v) ? (v) : "-"); \
        for (size_t j_ = s_; j_ < n && j_ < cap; j_++) if (out[j_] == '\t' || out[j_] == '\n' || out[j_] == '\r') out[j_] = ' '; } while (0)
    char code[NVMTL_ROUTE_FAIL_CODE], site[160], hex[2 * NVMTL_ROUTE_FAIL_TEXT / 8 + 1]; const char *detail;
    const int coded = nvmtl_route_fail_parse(f->reason, code, site, sizeof site, &detail);
    if (!coded && f->status) snprintf(code, sizeof code, "%s", nvmtl_route_fail_status_code(f->status));
    uint8_t id[16]; nvmtl_route_fail_id(f, id); nvmtl_route_fail_hex(id, 16, hex);
    NVMTL_RF_PUT("nvmtl-route-fail 1\nid=%s\nprogram=", hex); NVMTL_RF_FIELD(f->program);
    NVMTL_RF_PUT("\npid=%d\nuid=%u\nroute=", f->pid, f->uid); NVMTL_RF_FIELD(f->route);
    NVMTL_RF_PUT("\nplugin="); NVMTL_RF_FIELD(f->plugin);
    NVMTL_RF_PUT("\nfrontend="); NVMTL_RF_FIELD(f->frontend);
    NVMTL_RF_PUT("\nwritten=%ld\nstage=", f->when); NVMTL_RF_FIELD(f->stage);
    NVMTL_RF_PUT("\nentry="); NVMTL_RF_FIELD(f->entry);
    NVMTL_RF_PUT("\ncode=%s\nsite=", code); NVMTL_RF_FIELD(site);
    if (f->status) NVMTL_RF_PUT("\nstatus=%d", f->status); else NVMTL_RF_PUT("\nstatus=-");
    NVMTL_RF_PUT("\ndetail="); NVMTL_RF_FIELD(detail);
    nvmtl_route_fail_hex(f->air_sha, 32, hex);
    char air[80]; nvmtl_route_air_name(f->air_sha, air);
    NVMTL_RF_PUT("\nair.sha256=%s\nair.bytes=%zu\nair.file=%s\nlibrary=", hex, f->air_bytes, f->air_kept ? air : "-");
    NVMTL_RF_FIELD(f->library);
    if (f->library_sha) { nvmtl_route_fail_hex(f->library_sha, 32, hex); NVMTL_RF_PUT("\nlibrary.sha256=%s", hex); }
    else NVMTL_RF_PUT("\nlibrary.sha256=-");
    NVMTL_RF_PUT("\nconstants=%u\n", f->n_constants);
    for (uint32_t i = 0; i < f->n_constants; i++) {
        const uint32_t len = f->constants[i].length > 64 ? 64 : f->constants[i].length;
        nvmtl_route_fail_hex(f->constants[i].bytes, len, hex);
        NVMTL_RF_PUT("constant=%u\t%u\t%u\t%s\n", f->constants[i].index, f->constants[i].type, f->constants[i].length, hex);
    }
    if (f->options && f->options_len && f->options_len * 2 < sizeof hex) {
        nvmtl_route_fail_hex(f->options, f->options_len, hex); NVMTL_RF_PUT("options=%s\n", hex);
    } else NVMTL_RF_PUT("options=-\n");
    NVMTL_RF_PUT("linked=%u\n", f->n_linked);
    for (uint32_t i = 0; i < f->n_linked; i++) {
        nvmtl_route_air_name(f->linked[i].sha, air);
        NVMTL_RF_PUT("link="); NVMTL_RF_FIELD(f->linked[i].symbol); NVMTL_RF_PUT("\t"); NVMTL_RF_FIELD(f->linked[i].function);
        NVMTL_RF_PUT("\t%s\n", air);
    }
#undef NVMTL_RF_FIELD
#undef NVMTL_RF_PUT
    return n < cap ? (int)n : -1;
}
#endif
