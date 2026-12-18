// #920 (SM0): WindowServer's `#428 frame stats gpu` readout as three log lines, so no line passes nvlog's 512-byte
// buffer. One line with the long top-3 fragment-function names cut `unread` and `query pools made` off 14 of 43 lines
// on the Surface; the counters now come first, the pass classes and the function names each have their own line.
// #923 (SM3): the first line ends with the passes that start with fixed_frag_lph_cph Xh (nvmtl_pt_fn.h) by render area,
// each area with its GPU ms per MP, and with the span of the sample in seconds of uptime (mach_absolute_time, the
// clock of the #118 workload's markers), which places the line in a workload phase.
// Include after nvmtl_vk.h (nvmtl_pass_stats).
#pragma once
#include <stdio.h>
#include <stdint.h>

enum { NVMTL_GPU_LINES = 3, NVMTL_GPU_LINE_MAX = 512 /* under nvlog_v's message buffer */ };

// names[t]: the name of the t-th fragment function by GPU ms, NULL when unknown. Fills out[] and returns the longest
// line's untruncated length (snprintf's count), which stays under NVMTL_GPU_LINE_MAX for any window's values.
static inline int nvmtl_gpu_lines(const nvmtl_pass_stats *ps, const unsigned top[3], const char *const names[3],
                                  char out[NVMTL_GPU_LINES][NVMTL_GPU_LINE_MAX])
{
    static const char *const kind[NVMTL_PTS_KINDS] = { "image (tiled)", "mapped surface pages (linear)" };
    char cls[NVMTL_PTS_KINDS][240];
    for (unsigned k = 0; k < NVMTL_PTS_KINDS; k++)
        snprintf(cls[k], sizeof cls[k], "%s: 4 MP+ %llu %.2f ms %.1f MP, 1-4 MP %llu %.2f ms %.1f MP, 0.1-1 MP %llu %.2f ms "
                 "%.1f MP, under 0.1 MP %llu %.2f ms %.1f MP", kind[k],
                 (unsigned long long)ps->n[k][0], ps->ns[k][0] / 1e6, ps->px[k][0] / 1e6,
                 (unsigned long long)ps->n[k][1], ps->ns[k][1] / 1e6, ps->px[k][1] / 1e6,
                 (unsigned long long)ps->n[k][2], ps->ns[k][2] / 1e6, ps->px[k][2] / 1e6,
                 (unsigned long long)ps->n[k][3], ps->ns[k][3] / 1e6, ps->px[k][3] / 1e6);
    char fsl[3][120];
    for (unsigned t = 0; t < 3; t++) {
        if (top[t] >= NVMTL_PTS_FS) { snprintf(fsl[t], sizeof fsl[t], "-"); continue; }
        snprintf(fsl[t], sizeof fsl[t], "%s (fs %08x) %.2f ms in %llu passes", names[t] ? names[t] : "?", ps->fs[top[t]],
                 ps->fs_ns[top[t]] / 1e6, (unsigned long long)ps->fs_n[top[t]]);
    }
    char fn[3][64];   // 4 MP+, 2-4 MP, 1-2 MP: passes, GPU ms, render-area MP and their quotient
    for (unsigned z = 0; z < 3; z++) {
        char per[24];
        if (ps->fn.px[z]) snprintf(per, sizeof per, "%.3f", (double)ps->fn.ns[z] / (double)ps->fn.px[z]);   // ns/px = ms/MP
        else snprintf(per, sizeof per, "-");
        snprintf(fn[z], sizeof fn[z], "%llu %.2f ms %.1f MP %s ms/MP", (unsigned long long)ps->fn.n[z], ps->fn.ns[z] / 1e6,
                 ps->fn.px[z] / 1e6, per);
    }
    int len[NVMTL_GPU_LINES];
    len[0] = snprintf(out[0], NVMTL_GPU_LINE_MAX, "#428 frame stats gpu: pass timer on %llu buffers (every 8th), %llu passes "
                      "%.2f ms; unread %llu; query pools made %llu; passes that start with " NVMTL_PTF_NAME " " NVMTL_PTF_SPEC
                      ": 4 MP+ %s, 2-4 MP %s, 1-2 MP %s, under 1 MP %llu %.2f ms %.1f MP; window up %.2f-%.2f s",
                      (unsigned long long)ps->buffers, (unsigned long long)ps->passes, ps->gpu_ns / 1e6,
                      (unsigned long long)ps->unread, (unsigned long long)ps->pools_made, fn[0], fn[1], fn[2],
                      (unsigned long long)ps->fn.n[3], ps->fn.ns[3] / 1e6, ps->fn.px[3] / 1e6, ps->since_ns / 1e9,
                      ps->until_ns / 1e9);
    len[1] = snprintf(out[1], NVMTL_GPU_LINE_MAX, "#428 frame stats gpu passes: %s; %s", cls[0], cls[1]);
    len[2] = snprintf(out[2], NVMTL_GPU_LINE_MAX, "#428 frame stats gpu functions by GPU ms of their passes: 1 %s, 2 %s, 3 %s, "
                      "past the %u kept %.2f ms in %llu", fsl[0], fsl[1], fsl[2], (unsigned)NVMTL_PTS_FS,
                      ps->fs_other_ns / 1e6, (unsigned long long)ps->fs_other_n);
    int longest = 0;
    for (unsigned i = 0; i < NVMTL_GPU_LINES; i++) if (len[i] > longest) longest = len[i];
    return longest;
}
