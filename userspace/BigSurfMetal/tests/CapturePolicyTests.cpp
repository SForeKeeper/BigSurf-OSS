#include <cassert>
#include "../plugin/nvmtl_capture_policy.h"

static_assert(NVMTL_CAPTURE_TRACE_LINES == 2500);
static_assert(NVMTL_CAPTURE_TRACE_BYTES == 2 * 1024 * 1024);
static_assert(NVMTL_CAPTURE_PIXEL_FILES == 16);
static_assert(NVMTL_CAPTURE_PIXEL_BYTES == 16 * 1024 * 1024);
static_assert(NVMTL_CAPTURE_PIXEL_MAX == 2 * 1024 * 1024);
static_assert(NVMTL_CAPTURE_DURATION_NS == 60ull * 1000000000ull);

int main() {
    // Exact process-name matching is supplied by the production caller. Exercise
    // every process/selector combination in its production selection helper.
    for (int settings = 0; settings < 2; ++settings)
        for (int icons = 0; icons < 2; ++icons)
            for (int settings_optin = 0; settings_optin < 2; ++settings_optin)
                for (int icons_optin = 0; icons_optin < 2; ++icons_optin)
                    assert(nvmtl_capture_select(settings, icons, settings_optin, icons_optin)
                        == ((settings && settings_optin) || (icons && icons_optin)));

    nvmtl_capture_policy p{};
    assert(!nvmtl_capture_live(&p, 100));
    assert(!nvmtl_capture_trace(&p, 100, 1));
    assert(!nvmtl_capture_pixel(&p, 100, 1));
    nvmtl_capture_arm(&p);
    // Plugin load/arming does not start the clock; the first render pass does.
    assert(!nvmtl_capture_live(&p, 100));
    assert(!nvmtl_capture_trace(&p, 100, 1));
    assert(!nvmtl_capture_pixel(&p, 100, 1));
    nvmtl_capture_start(&p, 100);
    nvmtl_capture_start(&p, 200);
    assert(p.started_ns == 100);
    assert(!nvmtl_capture_live(&p, 99));
    assert(nvmtl_capture_live(&p, 100));
    assert(nvmtl_capture_trace(&p, 100, 700));
    assert(!nvmtl_capture_trace(&p, 100, NVMTL_CAPTURE_TRACE_BYTES));
    assert(p.trace_bytes == 700 && p.trace_lines == 1);
    assert(nvmtl_capture_trace(&p, 100, NVMTL_CAPTURE_TRACE_BYTES - 700));
    assert(!nvmtl_capture_trace(&p, 100, 1));

    nvmtl_capture_arm(&p);
    nvmtl_capture_start(&p, 10);
    for (unsigned i = 0; i < NVMTL_CAPTURE_TRACE_LINES; ++i)
        assert(nvmtl_capture_trace(&p, 11, 1));
    assert(!nvmtl_capture_trace(&p, 11, 1));
    assert(p.trace_lines == NVMTL_CAPTURE_TRACE_LINES);

    nvmtl_capture_arm(&p);
    nvmtl_capture_start(&p, 20);
    assert(!nvmtl_capture_pixel(&p, 21, 0));
    assert(!nvmtl_capture_pixel(&p, 21, NVMTL_CAPTURE_PIXEL_MAX + 1));
    assert(!p.pixel_files && !p.pixel_bytes);
    assert(nvmtl_capture_pixel(&p, 21, NVMTL_CAPTURE_PIXEL_MAX));
    for (unsigned i = 1; i < NVMTL_CAPTURE_PIXEL_BYTES / NVMTL_CAPTURE_PIXEL_MAX; ++i)
        assert(nvmtl_capture_pixel(&p, 21, NVMTL_CAPTURE_PIXEL_MAX));
    assert(!nvmtl_capture_pixel(&p, 21, 1));
    assert(p.pixel_bytes == NVMTL_CAPTURE_PIXEL_BYTES);
    // File count is independent of total bytes; sixteen 1-byte captures fit.
    nvmtl_capture_arm(&p);
    nvmtl_capture_start(&p, 30);
    for (unsigned i = 0; i < NVMTL_CAPTURE_PIXEL_FILES; ++i)
        assert(nvmtl_capture_pixel(&p, 31, 1));
    assert(!nvmtl_capture_pixel(&p, 31, 1));
    assert(p.pixel_files == NVMTL_CAPTURE_PIXEL_FILES);

    nvmtl_capture_arm(&p);
    // Pre-PASS uploads/queries may arrive long after arming. Rejected admissions
    // must neither start the window nor spend the first render pass's budgets.
    const uint64_t first_pass = 2 * NVMTL_CAPTURE_DURATION_NS;
    const uint64_t pre_pass_times[] = {1, NVMTL_CAPTURE_DURATION_NS, first_pass - 1};
    for (uint64_t now : pre_pass_times) {
        assert(!nvmtl_capture_live(&p, now));
        assert(!nvmtl_capture_trace(&p, now, 700));
        assert(!nvmtl_capture_pixel(&p, now, NVMTL_CAPTURE_PIXEL_MAX));
        assert(!p.started_ns && !p.trace_lines && !p.trace_bytes);
        assert(!p.pixel_files && !p.pixel_bytes);
    }
    nvmtl_capture_start(&p, first_pass);
    nvmtl_capture_start(&p, first_pass + 10);
    assert(p.started_ns == first_pass);
    const uint64_t last_live = first_pass + NVMTL_CAPTURE_DURATION_NS - 1;
    assert(nvmtl_capture_trace(&p, last_live, 700));
    assert(nvmtl_capture_pixel(&p, last_live, NVMTL_CAPTURE_PIXEL_MAX));
    const uint64_t expired = first_pass + NVMTL_CAPTURE_DURATION_NS;
    assert(!nvmtl_capture_live(&p, expired));
    assert(!nvmtl_capture_trace(&p, expired, 1));
    assert(!nvmtl_capture_pixel(&p, expired, 1));
    assert(p.trace_lines == 1 && p.trace_bytes == 700);
    assert(p.pixel_files == 1 && p.pixel_bytes == NVMTL_CAPTURE_PIXEL_MAX);
    nvmtl_capture_arm(&p);
    nvmtl_capture_start(&p, 50);
    nvmtl_capture_disarm(&p);
    assert(!nvmtl_capture_live(&p, 51));
    assert(!nvmtl_capture_trace(&p, 51, 1));
    assert(!nvmtl_capture_pixel(&p, 51, 1));
}
