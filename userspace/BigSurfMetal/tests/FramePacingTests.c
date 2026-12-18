// The FramePacing calls that feed Apple's Metal Performance HUD (plugin/nvmtl_framepacing.h): when they are on, the
// order and count per command buffer on every path the plugin takes (scheduled then completed, completion with no
// separate schedule, error with no GPU time, a second commit or completion); when off, none at all; the time
// conversion to mach ticks.
// Build and run: xcrun clang -O1 -g -fsanitize=address,undefined -Wall -Wextra tests/FramePacingTests.c -o /tmp/fpt && /tmp/fpt
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../plugin/nvmtl_framepacing.h"

static char log_[64]; static unsigned nlog; static uint64_t last_a, last_b;
static void created(void *cb, uint64_t t) { (void)cb; log_[nlog++] = 'C'; last_a = t; }
static void committed(void *cb) { (void)cb; log_[nlog++] = 'M'; }
static void scheduled(void *cb, uint64_t a, uint64_t b) { (void)cb; log_[nlog++] = 'S'; last_a = a; last_b = b; }
static void completed(void *cb, uint64_t a, uint64_t b) { (void)cb; log_[nlog++] = 'D'; last_a = a; last_b = b; }
static const nvmtl_fp_hooks H = { created, committed, scheduled, completed };
static void reset(void) { memset(log_, 0, sizeof log_); nlog = 0; }

int main(void)
{
    int cb;
    // decide: all hooks and (HUD or env 1); env 0 wins
    nvmtl_fp_hooks partial = H; partial.completed = NULL;
    assert(nvmtl_fp_decide(&H, 1, NULL) == 1);
    assert(nvmtl_fp_decide(&H, 0, NULL) == 0);
    assert(nvmtl_fp_decide(&H, 0, "1") == 1);
    assert(nvmtl_fp_decide(&H, 1, "0") == 0);
    assert(nvmtl_fp_decide(&partial, 1, "1") == 0);   // macOS without the hooks (or FramePacing not loaded)

    // on: commit, scheduled, completed; repeats send nothing
    { nvmtl_fp_cb s = {0}; reset();
      nvmtl_fp_commit(&s, &H, 1, &cb, 111); assert(last_a == 111);
      nvmtl_fp_commit(&s, &H, 1, &cb, 111);
      nvmtl_fp_scheduled(&s, &H, &cb, 5, 6); nvmtl_fp_scheduled(&s, &H, &cb, 7, 8);
      assert(last_a == 5 && last_b == 6);
      nvmtl_fp_completed(&s, &H, &cb, 9, 1000, 2000); nvmtl_fp_completed(&s, &H, &cb, 9, 1, 2);
      assert(!strcmp(log_, "CMSD") && last_a == 1000 && last_b == 2000); }
    // completion with no schedule first (a lost or failed buffer): a schedule at the completion, then the completion
    { nvmtl_fp_cb s = {0}; reset();
      nvmtl_fp_commit(&s, &H, 1, &cb, 1);
      nvmtl_fp_completed(&s, &H, &cb, 77, 0, 0);
      assert(!strcmp(log_, "CMSD") && last_a == 0 && last_b == 0); }
    // a buffer released uncommitted, or finished before a commit: nothing
    { nvmtl_fp_cb s = {0}; reset();
      nvmtl_fp_scheduled(&s, &H, &cb, 1, 2); nvmtl_fp_completed(&s, &H, &cb, 3, 4, 5);
      assert(nlog == 0); }
    // off-cost budget: 10000 buffers through every path with the HUD off make no call
    { reset();
      for (unsigned i = 0; i < 10000; i++) {
          nvmtl_fp_cb s = {0};
          nvmtl_fp_commit(&s, &H, 0, &cb, i);
          nvmtl_fp_scheduled(&s, &H, &cb, i, i);
          nvmtl_fp_completed(&s, &H, &cb, i, i, i);
      }
      assert(nlog == 0); }

    // seconds on CLOCK_UPTIME_RAW to mach ticks: Intel's 1/1 timebase, Apple silicon's 125/3, no time
    assert(nvmtl_fp_mat(1.5, 1, 1) == 1500000000ull);
    assert(nvmtl_fp_mat(1.5, 125, 3) == 36000000ull);
    assert(nvmtl_fp_mat(0, 1, 1) == 0 && nvmtl_fp_mat(-1, 1, 1) == 0);
    puts("FramePacingTests: ok");
    return 0;
}
