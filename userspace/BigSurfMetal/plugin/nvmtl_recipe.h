/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// Shader recipes: the inputs of one compile, recorded at a miss and replayed by bigsurf-shaderfill.
// Plain C. The id names inputs only; every result stays under its own cache layer's key.
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NVMTL_RECIPE_VERSION 1u
#define NVMTL_RECIPE_LIBRARY_PREFIX "/System/Library/"
#define NVMTL_RECIPE_PATH_MAX 1024
#define NVMTL_RECIPE_ENTRY_MAX 256
// #725: VideoToolbox's VTMTSComputeFunction declares 204 constants, VTMTSComputeFunction1x1 is specialized with 242.
#define NVMTL_RECIPE_CONSTANTS_MAX 256
#define NVMTL_RECIPE_CONSTANT_BYTES 64
#define NVMTL_RECIPE_STATE_MAX 8192
// #722: a link-time recipe's linked functions (the pipeline's MTLLinkedFunctions that resolve the entry's visible-
// function references; RenderBox's custom_effect_fragment takes IconRendering's four).
#define NVMTL_RECIPE_LINKED_MAX 8
// The longest valid encoding (every field at its cap, PrecompileTests): 71 540 B, of which 256 constants of 155 B
// ([u32,u32,"128 hex"]) 39 680, the state's hex 16 382, 8 linked functions of 1 742 B 13 936, the rest 1 542. No field
// is escaped (nvmtl_recipe_encode).
#define NVMTL_RECIPE_FILE_MAX 131072
// A spool file that does not decode is left alone this long (its writer may still be writing), then removed.
#define NVMTL_RECIPE_SPOOL_GRACE_S 60

// ENTRY: a library entry without constants (its SPIR-V is the entry key's, <bitcode>.<stage>; #620).
enum { NVMTL_RECIPE_FC = 1, NVMTL_RECIPE_VARIANT = 2, NVMTL_RECIPE_ENTRY = 3 };

typedef struct { uint32_t index, type, length; uint8_t bytes[NVMTL_RECIPE_CONSTANT_BYTES]; } nvmtl_recipe_constant;
typedef struct {                         // a linked function: the symbol the references use, its library entry
    char symbol[NVMTL_RECIPE_ENTRY_MAX], function[NVMTL_RECIPE_ENTRY_MAX], library[NVMTL_RECIPE_PATH_MAX];
    uint8_t library_sha[32], bitcode_sha[32];
} nvmtl_recipe_linked;
typedef struct {
    uint32_t kind;                       // FC: function constants; VARIANT: + compute sampler/threadgroup state; ENTRY: none
    char library[NVMTL_RECIPE_PATH_MAX];
    uint8_t library_sha[32], bitcode_sha[32];
    char stage[16], entry[NVMTL_RECIPE_ENTRY_MAX];
    uint32_t n_constants;
    nvmtl_recipe_constant constants[NVMTL_RECIPE_CONSTANTS_MAX];
    uint32_t state_len;                  // JSON text, VARIANT only
    char state[NVMTL_RECIPE_STATE_MAX];
    uint32_t n_linked;                   // link time only (#722), in the pipeline's order
    nvmtl_recipe_linked linked[NVMTL_RECIPE_LINKED_MAX];
} nvmtl_recipe;

static inline int nvmtl_recipe_text_ok(const char *s, size_t cap, size_t min) {
    size_t n = strnlen(s, cap);
    if (n == cap || n < min) return 0;
    for (size_t i = 0; i < n; ++i) if (s[i] < 0x20 || s[i] > 0x7e || s[i] == '"' || s[i] == '\\') return 0;
    return 1;
}
// Sorts the constants by index; a repeated index is refused.
static inline int nvmtl_recipe_canonical(nvmtl_recipe *r) {
    if (r->n_constants > NVMTL_RECIPE_CONSTANTS_MAX) return -1;
    for (uint32_t a = 1; a < r->n_constants; ++a)
        for (uint32_t b = a; b > 0 && r->constants[b - 1].index > r->constants[b].index; --b) {
            nvmtl_recipe_constant x = r->constants[b]; r->constants[b] = r->constants[b - 1]; r->constants[b - 1] = x;
        }
    for (uint32_t a = 1; a < r->n_constants; ++a) if (r->constants[a - 1].index == r->constants[a].index) return -1;
    return 0;
}
static inline int nvmtl_recipe_library_ok(const char library[NVMTL_RECIPE_PATH_MAX]) {
    if (!nvmtl_recipe_text_ok(library, NVMTL_RECIPE_PATH_MAX, sizeof NVMTL_RECIPE_LIBRARY_PREFIX)) return 0;
    if (strncmp(library, NVMTL_RECIPE_LIBRARY_PREFIX, sizeof NVMTL_RECIPE_LIBRARY_PREFIX - 1)) return 0;
    return !strstr(library, "/../") && !strstr(library, "/./") && !strstr(library, "//");
}
// 1 when the recipe may be spooled or replayed: libraries under /System/Library/, sizes in bounds, canonical order.
static inline int nvmtl_recipe_valid(const nvmtl_recipe *r) {
    static const char *const stages[] = { "vertex", "fragment", "kernel", "mesh", "object" };
    if (r->kind != NVMTL_RECIPE_FC && r->kind != NVMTL_RECIPE_VARIANT && r->kind != NVMTL_RECIPE_ENTRY) return 0;
    if (!nvmtl_recipe_library_ok(r->library) || r->n_linked > NVMTL_RECIPE_LINKED_MAX) return 0;
    for (uint32_t i = 0; i < r->n_linked; ++i) {
        const nvmtl_recipe_linked *l = &r->linked[i];
        if (!nvmtl_recipe_library_ok(l->library) || !nvmtl_recipe_text_ok(l->symbol, sizeof l->symbol, 1) ||
            !nvmtl_recipe_text_ok(l->function, sizeof l->function, 1)) return 0;
    }
    int stage = 0;
    for (size_t i = 0; i < sizeof stages / sizeof *stages; ++i) stage |= strncmp(r->stage, stages[i], sizeof r->stage) == 0;
    if (!stage || !nvmtl_recipe_text_ok(r->entry, sizeof r->entry, 1)) return 0;
    if (r->n_constants > NVMTL_RECIPE_CONSTANTS_MAX || (r->kind == NVMTL_RECIPE_FC && !r->n_constants) ||
        (r->kind == NVMTL_RECIPE_ENTRY && r->n_constants)) return 0;
    for (uint32_t i = 0; i < r->n_constants; ++i) {
        const nvmtl_recipe_constant *c = &r->constants[i];
        if (!c->length || c->length > NVMTL_RECIPE_CONSTANT_BYTES || (i && r->constants[i - 1].index >= c->index)) return 0;
    }
    if ((r->kind == NVMTL_RECIPE_VARIANT) != (r->state_len > 0) || r->state_len >= sizeof r->state) return 0;
    for (uint32_t i = 0; i < r->state_len; ++i) if (r->state[i] < 0x20 || r->state[i] > 0x7e) return 0;
    return 1;
}
// SHA-256("BIGSURF-RECIPE\0" | u32 version | bitcode SHA-256 | stage\0 | entry\0 | u32 count |
//         (u32 index, u32 type, u32 length, bytes) by index | u32 state length, state when present |
//         "linked\0" | u32 count | (bitcode SHA-256 | symbol\0 | function\0) in order, when there are linked functions).
// Library paths and digests are not in it: they locate the functions, the bitcode digests name them. A recipe without
// linked functions keeps the id it had before they were recorded (#722).
static inline void nvmtl_recipe_id(const nvmtl_recipe *r, uint8_t id[32]) {
    CC_SHA256_CTX c; CC_SHA256_Init(&c);
    const uint32_t version = NVMTL_RECIPE_VERSION, n = r->n_constants;
    CC_SHA256_Update(&c, "BIGSURF-RECIPE", 15);
    CC_SHA256_Update(&c, &version, 4);
    CC_SHA256_Update(&c, r->bitcode_sha, 32);
    CC_SHA256_Update(&c, r->stage, (CC_LONG)strnlen(r->stage, sizeof r->stage) + 1);
    CC_SHA256_Update(&c, r->entry, (CC_LONG)strnlen(r->entry, sizeof r->entry) + 1);
    CC_SHA256_Update(&c, &n, 4);
    for (uint32_t i = 0; i < n && i < NVMTL_RECIPE_CONSTANTS_MAX; ++i) {
        const nvmtl_recipe_constant *k = &r->constants[i];
        CC_SHA256_Update(&c, &k->index, 4); CC_SHA256_Update(&c, &k->type, 4); CC_SHA256_Update(&c, &k->length, 4);
        CC_SHA256_Update(&c, k->bytes, k->length <= NVMTL_RECIPE_CONSTANT_BYTES ? k->length : 0);
    }
    if (r->state_len) { CC_SHA256_Update(&c, &r->state_len, 4); CC_SHA256_Update(&c, r->state, r->state_len); }
    if (r->n_linked) {
        const uint32_t nl = r->n_linked;
        CC_SHA256_Update(&c, "linked", 7); CC_SHA256_Update(&c, &nl, 4);
        for (uint32_t i = 0; i < nl && i < NVMTL_RECIPE_LINKED_MAX; ++i) {
            const nvmtl_recipe_linked *l = &r->linked[i];
            CC_SHA256_Update(&c, l->bitcode_sha, 32);
            CC_SHA256_Update(&c, l->symbol, (CC_LONG)strnlen(l->symbol, sizeof l->symbol) + 1);
            CC_SHA256_Update(&c, l->function, (CC_LONG)strnlen(l->function, sizeof l->function) + 1);
        }
    }
    CC_SHA256_Final(id, &c);
}
static inline void nvmtl_recipe_hex(const uint8_t *in, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) { out[2 * i] = digits[in[i] >> 4]; out[2 * i + 1] = digits[in[i] & 15]; }
    out[2 * n] = 0;
}
static inline int nvmtl_recipe_unhex(const char *in, size_t n, uint8_t *out) {
    for (size_t i = 0; i < 2 * n; ++i) {
        const char c = in[i]; const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return -1;
        if (i & 1) out[i / 2] |= (uint8_t)v; else out[i / 2] = (uint8_t)(v << 4);
    }
    return 0;
}
// One-line JSON in a fixed key order; the state is hex and every text field is printable ASCII without '"' or '\\'
// (nvmtl_recipe_valid), so no field needs escaping. "linked" is written only when there are linked functions (#722;
// the census reads symbol, function, library, library_sha256, bitcode_sha256). Returns the length or -1.
static inline int nvmtl_recipe_encode(const nvmtl_recipe *r, char *out, size_t cap) {
    char ls[65], bs[65]; nvmtl_recipe_hex(r->library_sha, 32, ls); nvmtl_recipe_hex(r->bitcode_sha, 32, bs);
    size_t w = 0;
#define NVMTL_RECIPE_PUT(...) do { int k_ = snprintf(out + w, w < cap ? cap - w : 0, __VA_ARGS__); \
                                   if (k_ < 0 || (w += (size_t)k_) >= cap) return -1; } while (0)
    NVMTL_RECIPE_PUT("{\"v\":%u,\"kind\":%u,\"library\":\"%s\",\"library_sha256\":\"%s\",\"bitcode_sha256\":\"%s\","
                     "\"stage\":\"%s\",\"entry\":\"%s\",\"constants\":[", NVMTL_RECIPE_VERSION, r->kind, r->library, ls, bs,
                     r->stage, r->entry);
    for (uint32_t i = 0; i < r->n_constants; ++i) {
        char hex[2 * NVMTL_RECIPE_CONSTANT_BYTES + 1];
        nvmtl_recipe_hex(r->constants[i].bytes, r->constants[i].length, hex);
        NVMTL_RECIPE_PUT("%s[%u,%u,\"%s\"]", i ? "," : "", r->constants[i].index, r->constants[i].type, hex);
    }
    NVMTL_RECIPE_PUT("],\"state\":\"");
    for (uint32_t i = 0; i < r->state_len; ++i) NVMTL_RECIPE_PUT("%02x", (unsigned char)r->state[i]);
    NVMTL_RECIPE_PUT("\"");
    for (uint32_t i = 0; i < r->n_linked && i < NVMTL_RECIPE_LINKED_MAX; ++i) {
        const nvmtl_recipe_linked *l = &r->linked[i];
        nvmtl_recipe_hex(l->library_sha, 32, ls); nvmtl_recipe_hex(l->bitcode_sha, 32, bs);
        NVMTL_RECIPE_PUT("%s{\"symbol\":\"%s\",\"function\":\"%s\",\"library\":\"%s\",\"library_sha256\":\"%s\",\"bitcode_sha256\":\"%s\"}",
                         i ? "," : ",\"linked\":[", l->symbol, l->function, l->library, ls, bs);
    }
    NVMTL_RECIPE_PUT("%s}\n", r->n_linked ? "]" : "");
#undef NVMTL_RECIPE_PUT
    return (int)w;
}
// Strict reader of exactly what nvmtl_recipe_encode writes. 0 on success; the result still needs nvmtl_recipe_valid.
static inline int nvmtl_recipe_lit(const char **p, const char *end, const char *lit) {
    const size_t n = strlen(lit);
    if ((size_t)(end - *p) < n || memcmp(*p, lit, n)) return -1;
    *p += n; return 0;
}
static inline int nvmtl_recipe_u32(const char **p, const char *end, uint32_t *v) {
    uint64_t x = 0; const char *s = *p;
    while (*p < end && **p >= '0' && **p <= '9' && *p - s < 10) x = x * 10 + (uint64_t)(*(*p)++ - '0');
    if (*p == s || x > UINT32_MAX) return -1;
    *v = (uint32_t)x; return 0;
}
static inline int nvmtl_recipe_str(const char **p, const char *end, char *out, size_t cap) {
    const char *q = memchr(*p, '"', (size_t)(end - *p));
    if (!q || (size_t)(q - *p) >= cap) return -1;
    memcpy(out, *p, (size_t)(q - *p)); out[q - *p] = 0; *p = q; return 0;
}
static inline int nvmtl_recipe_decode(const char *text, size_t len, nvmtl_recipe *r) {
    const char *p = text, *end = text + len; uint32_t version = 0; char hex[2 * NVMTL_RECIPE_STATE_MAX + 1];
    memset(r, 0, sizeof *r);
    if (nvmtl_recipe_lit(&p, end, "{\"v\":") || nvmtl_recipe_u32(&p, end, &version) || version != NVMTL_RECIPE_VERSION) return -1;
    if (nvmtl_recipe_lit(&p, end, ",\"kind\":") || nvmtl_recipe_u32(&p, end, &r->kind)) return -1;
    if (nvmtl_recipe_lit(&p, end, ",\"library\":\"") || nvmtl_recipe_str(&p, end, r->library, sizeof r->library)) return -1;
    if (nvmtl_recipe_lit(&p, end, "\",\"library_sha256\":\"") || nvmtl_recipe_str(&p, end, hex, 65) || strlen(hex) != 64 ||
        nvmtl_recipe_unhex(hex, 32, r->library_sha)) return -1;
    if (nvmtl_recipe_lit(&p, end, "\",\"bitcode_sha256\":\"") || nvmtl_recipe_str(&p, end, hex, 65) || strlen(hex) != 64 ||
        nvmtl_recipe_unhex(hex, 32, r->bitcode_sha)) return -1;
    if (nvmtl_recipe_lit(&p, end, "\",\"stage\":\"") || nvmtl_recipe_str(&p, end, r->stage, sizeof r->stage)) return -1;
    if (nvmtl_recipe_lit(&p, end, "\",\"entry\":\"") || nvmtl_recipe_str(&p, end, r->entry, sizeof r->entry)) return -1;
    if (nvmtl_recipe_lit(&p, end, "\",\"constants\":[")) return -1;
    while (p < end && *p != ']') {
        if (r->n_constants == NVMTL_RECIPE_CONSTANTS_MAX) return -1;
        nvmtl_recipe_constant *c = &r->constants[r->n_constants];
        if (r->n_constants && nvmtl_recipe_lit(&p, end, ",")) return -1;
        if (nvmtl_recipe_lit(&p, end, "[") || nvmtl_recipe_u32(&p, end, &c->index) || nvmtl_recipe_lit(&p, end, ",") ||
            nvmtl_recipe_u32(&p, end, &c->type) || nvmtl_recipe_lit(&p, end, ",\"") ||
            nvmtl_recipe_str(&p, end, hex, 2 * NVMTL_RECIPE_CONSTANT_BYTES + 1)) return -1;
        const size_t n = strlen(hex);
        if (!n || n % 2 || nvmtl_recipe_unhex(hex, n / 2, c->bytes) || nvmtl_recipe_lit(&p, end, "\"]")) return -1;
        c->length = (uint32_t)(n / 2); r->n_constants++;
    }
    if (nvmtl_recipe_lit(&p, end, "],\"state\":\"") || nvmtl_recipe_str(&p, end, hex, sizeof hex)) return -1;
    const size_t n = strlen(hex);
    if (n % 2 || n / 2 >= sizeof r->state || nvmtl_recipe_unhex(hex, n / 2, (uint8_t *)r->state)) return -1;
    r->state_len = (uint32_t)(n / 2);
    if (nvmtl_recipe_lit(&p, end, "\"")) return -1;
    if (!nvmtl_recipe_lit(&p, end, ",\"linked\":[")) {   // present only with at least one linked function
        do {
            if (r->n_linked == NVMTL_RECIPE_LINKED_MAX) return -1;
            nvmtl_recipe_linked *l = &r->linked[r->n_linked];
            if ((r->n_linked && nvmtl_recipe_lit(&p, end, ",")) ||
                nvmtl_recipe_lit(&p, end, "{\"symbol\":\"") || nvmtl_recipe_str(&p, end, l->symbol, sizeof l->symbol) ||
                nvmtl_recipe_lit(&p, end, "\",\"function\":\"") || nvmtl_recipe_str(&p, end, l->function, sizeof l->function) ||
                nvmtl_recipe_lit(&p, end, "\",\"library\":\"") || nvmtl_recipe_str(&p, end, l->library, sizeof l->library) ||
                nvmtl_recipe_lit(&p, end, "\",\"library_sha256\":\"") || nvmtl_recipe_str(&p, end, hex, 65) || strlen(hex) != 64 ||
                nvmtl_recipe_unhex(hex, 32, l->library_sha) ||
                nvmtl_recipe_lit(&p, end, "\",\"bitcode_sha256\":\"") || nvmtl_recipe_str(&p, end, hex, 65) || strlen(hex) != 64 ||
                nvmtl_recipe_unhex(hex, 32, l->bitcode_sha) || nvmtl_recipe_lit(&p, end, "\"}")) return -1;
            r->n_linked++;
        } while (p < end && *p == ',');
        if (nvmtl_recipe_lit(&p, end, "]")) return -1;
    }
    if (nvmtl_recipe_lit(&p, end, "}\n") || p != end) return -1;
    return 0;
}
static inline int nvmtl_recipe_write_all(int fd, const char *b, size_t n) {
    while (n) { ssize_t k = write(fd, b, n); if (k < 0 && errno == EINTR) continue; if (k <= 0) return -1; b += k; n -= (size_t)k; }
    return 0;
}
// 0 when the process's sandbox would refuse creating files in the folder dir, asked without trying (no violation
// report); else 1.
typedef int (*nvmtl_may_create_fn)(const char *dir);
// libsystem_sandbox exports these; the SDK has no header. sandbox_check returns 1 when the operation is denied, 0 when
// allowed (or unsandboxed). It resolves the path and answers 1 for one that does not exist, so it is asked about the
// spool folder (the spools' rules are subpaths, the folder's answer is its files'), and a missing folder is left to
// open (ENOENT: no store installed). WindowServer's profile allows file-read-metadata everywhere.
extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
extern const int SANDBOX_CHECK_NO_REPORT;
#define NVMTL_SANDBOX_FILTER_PATH 1
static inline int nvmtl_sandbox_may_create(const char *dir) {
    struct stat st;
    return lstat(dir, &st) || sandbox_check(getpid(), "file-write-create", NVMTL_SANDBOX_FILTER_PATH | SANDBOX_CHECK_NO_REPORT, dir) != 1;
}
// Adds the recipe to the spool as <id>.json (O_CREAT|O_EXCL; an existing name is success). Returns 0, or -1 with errno;
// EPERM without touching the spool when may_create (optional) says the create would be refused.
static inline int nvmtl_recipe_drop_gated(const char *spool, nvmtl_recipe *r, nvmtl_may_create_fn may_create) {
    if (nvmtl_recipe_canonical(r) || !nvmtl_recipe_valid(r)) { errno = EINVAL; return -1; }
    char *text = malloc(NVMTL_RECIPE_FILE_MAX);
    const int n = text ? nvmtl_recipe_encode(r, text, NVMTL_RECIPE_FILE_MAX) : -1;
    if (n < 0) { free(text); errno = text ? E2BIG : ENOMEM; return -1; }
    uint8_t id[32]; char name[65], path[NVMTL_RECIPE_PATH_MAX + 80];
    nvmtl_recipe_id(r, id); nvmtl_recipe_hex(id, 32, name);
    if (snprintf(path, sizeof path, "%s/%s.json", spool, name) >= (int)sizeof path) { free(text); errno = ENAMETOOLONG; return -1; }
    if (may_create && !may_create(spool)) { free(text); errno = EPERM; return -1; }
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) { const int e = errno; free(text); errno = e; return e == EEXIST ? 0 : -1; }
    const int bad = nvmtl_recipe_write_all(fd, text, (size_t)n);
    free(text);
    if (close(fd) || bad) { const int e = errno; unlink(path); errno = e; return -1; }
    return 0;
}
static inline int nvmtl_recipe_drop(const char *spool, nvmtl_recipe *r) { return nvmtl_recipe_drop_gated(spool, r, NULL); }
// The subfolder of a process's own temporary directory that takes its recipes when its sandbox refuses both spools.
#define NVMTL_RECIPE_OWN_SPOOL "BigSurfRecipeSpool"
// Spools r in spool, else in alt (when set), else in own[0], then own[1] (each when set), moving on only while the
// process may not create files in the last one (EPERM, EACCES: WindowServer's sandbox and <store>/spool; #168/#721
// mediaanalysisd, photoanalysisd and app extensions, whose sandboxes refuse both spools). A missing spool (ENOENT: no
// store installed) is the result. Returns the spool written, or NULL with errno (*tried = the last spool attempted).
static inline const char *nvmtl_recipe_spool_to(const char *spool, const char *alt, const char *const own[2], nvmtl_recipe *r,
                                                nvmtl_may_create_fn may_create, const char **tried) {
    const char *dirs[4] = { spool, alt, own ? own[0] : NULL, own ? own[1] : NULL };
    for (int i = 0; i < 4; i++) {
        if (!dirs[i]) continue;
        if (i && (errno != EPERM && errno != EACCES)) return NULL;
        *tried = dirs[i];
        if (!nvmtl_recipe_drop_gated(dirs[i], r, may_create)) return dirs[i];
    }
    return NULL;
}
// Reads <dir>/<name> into a decoded, valid recipe whose id is the name. 0 on success.
static inline int nvmtl_recipe_load(int dirfd, const char *name, nvmtl_recipe *r, struct stat *st) {
    const size_t nl = strlen(name);
    if (nl != 69 || strcmp(name + 64, ".json")) return -1;
    const int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    char *text = malloc(NVMTL_RECIPE_FILE_MAX + 1);
    size_t got = 0; int bad = !text || fstat(fd, st) || !S_ISREG(st->st_mode) || st->st_size > NVMTL_RECIPE_FILE_MAX;
    while (!bad) { ssize_t k = read(fd, text + got, NVMTL_RECIPE_FILE_MAX + 1 - got);
                   if (k < 0 && errno == EINTR) continue; if (k < 0) bad = 1; if (k <= 0) break; got += (size_t)k; }
    close(fd);
    bad = bad || got > NVMTL_RECIPE_FILE_MAX || nvmtl_recipe_decode(text, got, r) || !nvmtl_recipe_valid(r);
    free(text);
    if (bad) return -1;
    uint8_t id[32]; char hex[65]; nvmtl_recipe_id(r, id); nvmtl_recipe_hex(id, 32, hex);
    return memcmp(hex, name, 64) ? -1 : 0;
}
// 1 when path is a directory (not a link) owned by root with the sticky bit, as the kit install makes a spool.
static inline int nvmtl_spool_dir_trusted(const char *path) {
    struct stat st;
    return path && !lstat(path, &st) && S_ISDIR(st.st_mode) && st.st_uid == 0 && (st.st_mode & S_ISVTX);
}
typedef struct { unsigned moved, duplicate, rejected, waiting; } nvmtl_spool_counts;
// Moves every valid spool file into recipes/ (written there by temp file + rename, so a reader sees whole files).
// A file that does not decode or whose name is not its id waits NVMTL_RECIPE_SPOOL_GRACE_S after its mtime, then goes.
static inline int nvmtl_spool_intake(const char *spool, const char *recipes, int64_t now_s, nvmtl_spool_counts *out) {
    memset(out, 0, sizeof *out);
    DIR *d = opendir(spool);
    if (!d) return -1;
    const int sfd = dirfd(d), rfd = open(recipes, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rfd < 0) { closedir(d); return -1; }
    nvmtl_recipe *r = malloc(sizeof *r);
    char *text = malloc(NVMTL_RECIPE_FILE_MAX);
    for (struct dirent *e; r && text && (e = readdir(d)); ) {
        if (e->d_name[0] == '.') continue;
        struct stat st = {0};
        if (nvmtl_recipe_load(sfd, e->d_name, r, &st)) {
            if (!fstatat(sfd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) && now_s - (int64_t)st.st_mtime < NVMTL_RECIPE_SPOOL_GRACE_S
                && S_ISREG(st.st_mode)) out->waiting++;
            else { unlinkat(sfd, e->d_name, 0); out->rejected++; }
            continue;
        }
        struct stat have;
        if (!fstatat(rfd, e->d_name, &have, AT_SYMLINK_NOFOLLOW)) { unlinkat(sfd, e->d_name, 0); out->duplicate++; continue; }
        const int n = nvmtl_recipe_encode(r, text, NVMTL_RECIPE_FILE_MAX);
        char tmp[96]; snprintf(tmp, sizeof tmp, ".%.64s.%d.tmp", e->d_name, getpid());
        const int fd = n < 0 ? -1 : openat(rfd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
        int bad = fd < 0;
        // The recipe keeps the spool file's mtime: replay order is the order in which processes recorded recipes.
        const struct timespec times[2] = { st.st_atimespec, st.st_mtimespec };
        if (!bad) { bad = nvmtl_recipe_write_all(fd, text, (size_t)n) || futimens(fd, times); bad |= close(fd) != 0; }
        if (!bad && !renameat(rfd, tmp, rfd, e->d_name)) { unlinkat(sfd, e->d_name, 0); out->moved++; }
        else if (fd >= 0) unlinkat(rfd, tmp, 0);
    }
    free(text); free(r);
    close(rfd); closedir(d);
    return 0;
}
