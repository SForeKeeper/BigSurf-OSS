#ifndef NVMTL_ROUTE_OVERRIDE_H
#define NVMTL_ROUTE_OVERRIDE_H
// Per-function SPIR-V override (#619): functions the owner pins to the SPIR-V route on a nir or nir-fallback boot,
// because the NIR route compiles them wrongly or their GPU jobs time out, until the compiler is fixed. Plain C, so the
// host tests run it.
//
// The file (NVMTL_ROUTE_OVERRIDE_FILE, root-owned, edited by the owner) is read once per process when the plugin
// loads, under a nir route only. One entry per line; '#' starts a comment; blank lines are ignored:
//
//   <entry> [process=<program>] [air=<hex>]   [# why: the miscompile or hang, printed by tools/route-report.py]
//
//   entry    the Metal function name, as the route counter file's fn=, pl= and fallback= lines spell it
//   process  only in this program: the name as the counter file's name spells it (.nvmtl-route.<program>.<uid>:
//            getprogname() with every character outside [A-Za-z0-9._-] made '_', so "System Settings" is
//            System_Settings)
//   air      only this AIR: a prefix (8 to 64 hex digits, even) of the SHA-256 of the entry's bitcode, the fourth
//            field of a fn= line (12 digits there)
//
// A function is the entry name plus its library entry's AIR bitcode: both are the same in every process and every
// boot until the library changes (an OS update), and the bitcode's SHA-256 is what the nircache key hashes. Function
// constants are not part of an entry: every specialization of a listed function moves.
// A line that does not parse (unknown key, a key twice, bad hex, an over-long name) is skipped and counted; a missing,
// unreadable or over-long file means no overrides. Either way the plugin logs one line.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NVMTL_ROUTE_OVERRIDE_FILE "/Library/GPUBundles/BigSurfShaderStore/route-override.conf"
#define NVMTL_ROUTE_OVERRIDE_ENV "NVMTL_ROUTE_OVERRIDE"   // another file, for one test process; WindowServer ignores it
#define NVMTL_ROUTE_OVERRIDE_MAX 64
#define NVMTL_ROUTE_OVERRIDE_BYTES 65536
#define NVMTL_ROUTE_OVERRIDE_WHY "override: on the SPIR-V list"

typedef struct {
    char entry[160];
    uint8_t air[32]; unsigned air_len;   // the AIR hash prefix in bytes; 0: any AIR
    unsigned line;                       // its line in the file
} nvmtl_route_override;
typedef struct {
    unsigned n;                          // entries for this process
    unsigned other_process;              // well-formed entries narrowed to another program
    unsigned malformed, dropped;         // lines skipped as malformed; entries past NVMTL_ROUTE_OVERRIDE_MAX
    unsigned first_bad_line; char first_bad[80];
    nvmtl_route_override e[NVMTL_ROUTE_OVERRIDE_MAX];
} nvmtl_route_override_list;

// The program name as the counter file spells it (nvmtl_route_stats_name's rule).
static inline void nvmtl_route_override_program(const char *prog, char *out, size_t cap)
{
    size_t i = 0;
    for (const char *q = prog && *prog ? prog : "unknown"; *q && i + 1 < cap; q++)
        out[i++] = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '.' || *q == '-' || *q == '_' ? *q : '_';
    if (cap) out[i] = 0;
}
static inline int nvmtl_route_override_hex(const char *s, size_t n, uint8_t *out, unsigned *len)
{
    if (n < 8 || n > 64 || n % 2) return -1;
    for (size_t i = 0; i < n; i++) {
        const char c = s[i];
        const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return -1;
        if (i % 2) out[i / 2] |= (uint8_t)v; else out[i / 2] = (uint8_t)(v << 4);
    }
    *len = (unsigned)(n / 2);
    return 0;
}
// One line (NUL-terminated, no newline): 1 an entry in *e and its program narrowing in program (empty: any), 0 blank
// or comment, -1 malformed with *why.
static inline int nvmtl_route_override_line(const char *line, nvmtl_route_override *e, char *program, size_t pcap, const char **why)
{
    memset(e, 0, sizeof *e); if (pcap) program[0] = 0;
    const char *p = line; int have_entry = 0, have_process = 0, have_air = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\r') p++;
        if (!*p || *p == '#') break;
        const char *t = p; while (*p && *p != ' ' && *p != '\t' && *p != '\r') p++;
        const size_t n = (size_t)(p - t);
        if (n > 8 && !strncmp(t, "process=", 8)) {
            if (have_process) { *why = "process= twice"; return -1; }
            if (n - 8 >= pcap) { *why = "process name too long"; return -1; }
            for (size_t i = 8; i < n; i++) {
                const char c = t[i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) {
                    *why = "process name outside [A-Za-z0-9._-]"; return -1; }
            }
            memcpy(program, t + 8, n - 8); program[n - 8] = 0; have_process = 1;
        } else if (n > 4 && !strncmp(t, "air=", 4)) {
            if (have_air) { *why = "air= twice"; return -1; }
            if (nvmtl_route_override_hex(t + 4, n - 4, e->air, &e->air_len)) { *why = "air= is not 8 to 64 hex digits (even)"; return -1; }
            have_air = 1;
        } else if (memchr(t, '=', n)) {
            *why = "unknown key"; return -1;
        } else {
            if (have_entry) { *why = "more than one function name"; return -1; }
            if (n >= sizeof e->entry) { *why = "function name too long"; return -1; }
            memcpy(e->entry, t, n); e->entry[n] = 0; have_entry = 1;
        }
    }
    if (!have_entry) {
        if (have_process || have_air) { *why = "no function name"; return -1; }
        return 0;
    }
    return 1;
}
// The file's text (len bytes, need not be NUL-terminated) into *l for the process named program (getprogname()).
static inline void nvmtl_route_override_parse(const char *text, size_t len, const char *program, nvmtl_route_override_list *l)
{
    memset(l, 0, sizeof *l);
    char me[64]; nvmtl_route_override_program(program, me, sizeof me);
    size_t at = 0; unsigned lineno = 0;
    while (at < len) {
        const char *nl = memchr(text + at, '\n', len - at);
        const size_t n = nl ? (size_t)(nl - (text + at)) : len - at;
        lineno++;
        char line[512]; const char *why = NULL; int r;
        nvmtl_route_override e; char prog[64];
        if (n >= sizeof line) { r = -1; why = "line longer than 511 bytes"; }
        else if (memchr(text + at, 0, n)) { r = -1; why = "NUL byte in the line"; }
        else { memcpy(line, text + at, n); line[n] = 0; r = nvmtl_route_override_line(line, &e, prog, sizeof prog, &why); }
        at += n + (nl ? 1 : 0);
        if (r == 0) continue;
        if (r < 0) {
            if (!l->malformed++) { l->first_bad_line = lineno; snprintf(l->first_bad, sizeof l->first_bad, "%s", why); }
            continue;
        }
        if (prog[0] && strcmp(prog, me)) { l->other_process++; continue; }
        if (l->n == NVMTL_ROUTE_OVERRIDE_MAX) { l->dropped++; continue; }
        e.line = lineno; l->e[l->n++] = e;
    }
}
// Reads path into *l. 0; -1 with errno when the file cannot be opened, is not a regular file (EINVAL) or is larger
// than NVMTL_ROUTE_OVERRIDE_BYTES (EFBIG): *l is then empty.
static inline int nvmtl_route_override_load(const char *path, const char *program, nvmtl_route_override_list *l)
{
    memset(l, 0, sizeof *l);
    const int fd = path ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
    if (fd < 0) { if (!path) errno = ENOENT; return -1; }
    struct stat st; char *buf = NULL; ssize_t got = 0; int e = 0;
    if (fstat(fd, &st)) e = errno;
    else if (!S_ISREG(st.st_mode)) e = EINVAL;
    else if (st.st_size > NVMTL_ROUTE_OVERRIDE_BYTES) e = EFBIG;
    else if (!(buf = malloc((size_t)st.st_size + 1))) e = ENOMEM;
    else {
        while (got < st.st_size) {
            const ssize_t k = read(fd, buf + got, (size_t)(st.st_size - got));
            if (k < 0 && errno == EINTR) continue;
            if (k < 0) { e = errno; break; }
            if (k == 0) break;
            got += k;
        }
    }
    close(fd);
    if (!e) nvmtl_route_override_parse(buf, (size_t)got, program, l);
    free(buf);
    if (e) { errno = e; return -1; }
    return 0;
}
// The entry that moves function entry with AIR hash air_sha (NULL: not computed yet): its index; -1 none; -2 an
// entry of that name is narrowed by AIR, so ask again with the hash. Linear over at most NVMTL_ROUTE_OVERRIDE_MAX
// entries of this process; an empty list returns at once.
static inline int nvmtl_route_override_find(const nvmtl_route_override_list *l, const char *entry, const uint8_t *air_sha)
{
    if (!l || !l->n || !entry) return -1;
    int need = 0;
    for (unsigned i = 0; i < l->n; i++) {
        const nvmtl_route_override *e = &l->e[i];
        if (strcmp(e->entry, entry)) continue;
        if (!e->air_len) return (int)i;
        if (!air_sha) { need = 1; continue; }
        if (!memcmp(e->air, air_sha, e->air_len)) return (int)i;
    }
    return need ? -2 : -1;
}
#endif
