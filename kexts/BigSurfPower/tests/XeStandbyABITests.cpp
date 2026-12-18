// The read budget of one standby snapshot (BigSurfXeStandbyABI.h), which BigSurfXe's bsxe_standby_snapshot enforces
// with bsxe_standby_read_budget_ok before it returns a sample.
#include "../BigSurfXeStandbyABI.h"
#include <cassert>
#include <cstddef>
#include <cstdint>

int main() {
    bsxe_standby_snapshot snapshot {};
    snapshot.read_ops = BSXE_STANDBY_READ_BUDGET;
    assert(bsxe_standby_read_budget_ok(&snapshot));
    snapshot.read_ops++;
    assert(!bsxe_standby_read_budget_ok(&snapshot));
    assert(!bsxe_standby_read_budget_ok(nullptr));
    static_assert(BSXE_STANDBY_READ_BUDGET == 4 + 4 * BSXE_STANDBY_MAX_GTS,
                  "VRR control, DC state, DMC counter and one DPCD transfer, plus residency, C state, RC_CONTROL "
                  "and RC_STATE per GT");
    static_assert(offsetof(bsxe_standby_request, before) < offsetof(bsxe_standby_request, after), "boundary order");
    return 0;
}
