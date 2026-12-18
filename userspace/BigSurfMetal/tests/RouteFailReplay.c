// #619 follow-up: replays one refusal record (plugin/nvmtl_route_fail.h) through a libbigsurf_air2nir.dylib on the
// development Mac, with the inputs the plugin gave bsn_compile on the Surface: the AIR beside the record, entry, stage,
// function constants, the bsn_options bytes and the linked functions. A record made before the options were (one of
// the plugin's own checks) gets the options nvmtl_shader_module passes. Prints one JSON line:
//   {"rc": <bsn_status>, "code": "<code>", "site": "<file:line>", "detail": "<text>", "container_bytes": <n>}
// rc 0 (code "") when the compiler now accepts it. Exit 0 when the replay ran, 2 usage, 3 an unreadable record or AIR,
// 4 the frontend library did not load. Used by tools/route-ledger.py verify.
// Build: xcrun clang -Wall -Wextra -Werror tests/RouteFailReplay.c -o route-fail-replay
// Run:   route-fail-replay <libbigsurf_air2nir.dylib> <record file>
#include <stdlib.h>
#include "../plugin/nvmtl_bsn_lib.h"
#include "../plugin/nvmtl_shader_route.h"
#include "../plugin/nvmtl_route_fail.h"

static void *slurp(const char *path, size_t max, size_t *n)
{
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); const long len = ftell(f); fseek(f, 0, SEEK_SET);
    if (len < 0 || (size_t)len > max) { fclose(f); return NULL; }
    char *b = malloc((size_t)len + 1);
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); b = NULL; }
    fclose(f);
    if (b) { b[len] = 0; *n = (size_t)len; }
    return b;
}
static int unhex(const char *h, uint8_t *out, size_t cap, size_t *n)
{
    const size_t len = strlen(h);
    if (len % 2 || len / 2 > cap) return -1;
    for (size_t i = 0; i < len / 2; i++) { unsigned v; if (sscanf(h + 2 * i, "%2x", &v) != 1) return -1; out[i] = (uint8_t)v; }
    *n = len / 2; return 0;
}
static void json_str(const char *s)
{
    putchar('"');
    for (; s && *s; s++) {
        if (*s == '"' || *s == '\\') printf("\\%c", *s);
        else if ((unsigned char)*s < 0x20) printf("\\u%04x", (unsigned char)*s);
        else putchar(*s);
    }
    putchar('"');
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: route-fail-replay <libbigsurf_air2nir.dylib> <record>\n"); return 2; }
    size_t tn = 0; char *text = slurp(argv[2], NVMTL_ROUTE_FAIL_TEXT, &tn);
    if (!text || strncmp(text, "nvmtl-route-fail 1\n", 19)) { fprintf(stderr, "%s: not a refusal record\n", argv[2]); return 3; }
    char dir[1024]; snprintf(dir, sizeof dir, "%s", argv[2]); char *slash = strrchr(dir, '/'); if (slash) *slash = 0; else snprintf(dir, sizeof dir, ".");
    const char *stage = NULL, *entry = NULL, *airfile = NULL, *options = NULL;
    enum { MAXC = 1024 };
    static uint8_t cbytes[MAXC][64]; static bsn_constant cs[MAXC]; uint32_t nc = 0;
    bsn_linked_function lk[16]; uint32_t nl = 0;
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strchr(line, '='); if (!eq) continue;
        *eq = 0; char *v = eq + 1;
        if (!strcmp(line, "stage")) stage = v;
        else if (!strcmp(line, "entry")) entry = v;
        else if (!strcmp(line, "air.file")) airfile = v;
        else if (!strcmp(line, "options")) options = v;
        else if (!strcmp(line, "constant") && nc < MAXC) {
            unsigned idx, type, len; char hex[160]; size_t n = 0;
            if (sscanf(v, "%u\t%u\t%u\t%159s", &idx, &type, &len, hex) != 4 || unhex(hex, cbytes[nc], 64, &n)) { fprintf(stderr, "bad constant line\n"); return 3; }
            cs[nc] = (bsn_constant){ idx, type, cbytes[nc], len > n ? (uint32_t)n : len }; nc++;
        } else if (!strcmp(line, "link") && nl < 16) {
            char *t1 = strchr(v, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            if (!t2) { fprintf(stderr, "bad link line\n"); return 3; }
            *t1 = *t2 = 0;
            char p[1200]; snprintf(p, sizeof p, "%s/%s", dir, t2 + 1); size_t n = 0;
            void *b = slurp(p, NVMTL_ROUTE_FAIL_AIR_MAX, &n);
            if (!b) { fprintf(stderr, "%s: linked AIR missing\n", p); return 3; }
            lk[nl++] = (bsn_linked_function){ v, t1 + 1, b, n };
        }
    }
    const int st = stage ? nvmtl_bsn_stage_of(stage) : -1;
    if (st < 0 || !entry || !airfile || !strcmp(airfile, "-")) { fprintf(stderr, "%s: no stage, entry or AIR file\n", argv[2]); return 3; }
    char ap[1200]; snprintf(ap, sizeof ap, "%s/%s", dir, airfile); size_t an = 0;
    void *air = slurp(ap, NVMTL_ROUTE_FAIL_AIR_MAX, &an);
    if (!air) { fprintf(stderr, "%s: unreadable\n", ap); return 3; }
    static const uint32_t one[3] = { 1, 1, 1 }, zero[32] = { 0 };
    bsn_options o; nvmtl_bsn_options_for(st, one, zero, st == BSN_STAGE_KERNEL ? 32 : 0, 0, &o);
    if (options && strcmp(options, "-")) {
        size_t n = 0;
        if (unhex(options, (uint8_t *)&o, offsetof(bsn_options, n_linked), &n) || n != offsetof(bsn_options, n_linked)) {
            fprintf(stderr, "options are not this build's bsn_options\n"); return 3; }
        o.size = sizeof o;
    }
    o.n_linked = nl; o.linked = nl ? lk : NULL;
    nvmtl_bsn_lib l;
    if (nvmtl_bsn_lib_open(&l, argv[1], NULL, NULL, NULL)) { fprintf(stderr, "%s\n", l.why); return 4; }
    void *out = NULL; size_t len = 0; char e[1024] = { 0 };
    const int rc = l.compile(air, an, entry, (uint32_t)st, nc ? cs : NULL, nc, &o, &out, &len, e, sizeof e);
    if (out) l.release(out, len);
    char code[NVMTL_ROUTE_FAIL_CODE], site[160]; const char *detail = "";
    if (rc != BSN_OK && !nvmtl_route_fail_parse(e, code, site, sizeof site, &detail)) snprintf(code, sizeof code, "%s", nvmtl_route_fail_status_code(rc));
    printf("{\"rc\": %d, \"code\": ", rc); json_str(rc == BSN_OK ? "" : code);
    printf(", \"site\": "); json_str(rc == BSN_OK ? "" : site);
    printf(", \"detail\": "); json_str(rc == BSN_OK ? "" : detail);
    printf(", \"container_bytes\": %zu}\n", rc == BSN_OK ? len : 0);
    return 0;
}
