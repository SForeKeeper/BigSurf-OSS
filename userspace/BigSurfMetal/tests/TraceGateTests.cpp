#include <cassert>
#include "../plugin/nvmtl_trace_gate.h"

int main() {
    // Roles by process name.
    assert(nvmtl_trace_role("WindowServer") == NVMTL_TRACE_TRIAL);
    assert(nvmtl_trace_role("System Settings") == NVMTL_TRACE_CLIENT);
    assert(nvmtl_trace_role("ThemeWidgetControlViewService") == NVMTL_TRACE_CLIENT);
    assert(nvmtl_trace_role("Appearance") == NVMTL_TRACE_CLIENT);
    assert(nvmtl_trace_role("iconservicesagent") == NVMTL_TRACE_CLIENT);
    assert(nvmtl_trace_role("iconservicesd") == NVMTL_TRACE_NONE);
    assert(nvmtl_trace_role("WindowServerX") == NVMTL_TRACE_NONE);
    assert(nvmtl_trace_role("") == NVMTL_TRACE_NONE);
    assert(nvmtl_trace_role(nullptr) == NVMTL_TRACE_NONE);
    // Budgets per role and mode.
    assert(nvmtl_trace_role("Chess") == NVMTL_TRACE_CHESS);
    assert(nvmtl_trace_role("ChessHelper") == NVMTL_TRACE_NONE);
    uint64_t chess_after = 0;
    assert(nvmtl_trace_chess_after("bigsurf-present-trace=1 bigsurf-chess-trace-after=410 -v", &chess_after));
    assert(chess_after == 410);
    assert(!nvmtl_trace_chess_after("foo=bigsurf-chess-trace-after=410", &chess_after));
    assert(!nvmtl_trace_chess_after("bigsurf-chess-trace-after=-1", &chess_after));
    assert(!nvmtl_trace_chess_after("bigsurf-chess-trace-after=90000", &chess_after));
    assert(!nvmtl_trace_chess_after("bigsurf-chess-trace-after=410bad", &chess_after));
    assert(nvmtl_trace_budget(NVMTL_TRACE_TRIAL, 1) == 524288);
    assert(nvmtl_trace_budget(NVMTL_TRACE_CLIENT, 1) == 65536);
    assert(nvmtl_trace_budget(NVMTL_TRACE_TRIAL, 0) == 2048);
    assert(nvmtl_trace_budget(NVMTL_TRACE_CLIENT, 0) == 2048);
    assert(nvmtl_trace_budget(NVMTL_TRACE_NONE, 1) == 2048);
    return 0;
}
