#ifndef NVMTL_TRACE_GATE_H
#define NVMTL_TRACE_GATE_H
#include <stdint.h>
#include <string.h>

// Which processes write trace records (PLAN-icons IC-0). WindowServer is the trial process: every record kind, the
// large budget, command ids without a pid. Clients write encode and compile records only, with their pid in the high
// half of a command id: System Settings and its appearance helpers (R4, R3) and iconservicesagent, which renders the
// icons Settings shows.
enum { NVMTL_TRACE_NONE = 0, NVMTL_TRACE_TRIAL = 1, NVMTL_TRACE_CLIENT = 2, NVMTL_TRACE_CHESS = 3 };

static inline int nvmtl_trace_role(const char *progname) {
    if (!progname) return NVMTL_TRACE_NONE;
    if (!strcmp(progname, "WindowServer")) return NVMTL_TRACE_TRIAL;
    static const char *const clients[] = { "System Settings", "ThemeWidgetControlViewService", "Appearance",
                                           "iconservicesagent" };
    for (unsigned i = 0; i < sizeof clients / sizeof *clients; ++i)
        if (!strcmp(progname, clients[i])) return NVMTL_TRACE_CLIENT;
    return !strcmp(progname, "Chess") ? NVMTL_TRACE_CHESS : NVMTL_TRACE_NONE;
}

// Chess needs a separately chosen 12 s slot inside the regular trace.
static inline int nvmtl_trace_chess_after(const char *args, uint64_t *seconds) {
    const char key[] = "bigsurf-chess-trace-after=";
    const char *at = strstr(args, key);
    if (!at || (at != args && at[-1] != ' ')) return 0;
    at += sizeof key - 1;
    uint64_t n = 0;
    if (*at < '0' || *at > '9') return 0;
    do {
        n = n * 10 + (uint64_t)(*at++ - '0');
        if (n > 86400) return 0;
    } while (*at >= '0' && *at <= '9');
    if (*at && *at != ' ') return 0;
    *seconds = n;
    return 1;
}
// Records a process may keep. Window mode (bigsurf-present-trace-after=): WindowServer's 90 s of the #118 workload took
// 189,302 on the internal panel (Round A) and 271,742 with the XDR at 5K120 as Main Display (#741 B1: two command
// buffers a frame, 15,456 commits against 10,867), so 2^19 holds the XDR with 1.9x to spare (728 bytes a record, 382 MB
// touched in WindowServer); a client writes a few per command buffer and compile. Otherwise 2048 records in the first 60 s.
static inline uint64_t nvmtl_trace_budget(int role, int windowed) {
    if (!windowed) return 2048;
    return role == NVMTL_TRACE_TRIAL ? 524288 : role == NVMTL_TRACE_CLIENT ? 65536 : 2048;
}
#endif
