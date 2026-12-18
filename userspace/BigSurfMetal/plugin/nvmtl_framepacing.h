// Apple's Metal Performance HUD (MTL_HUD_ENABLED=1, /usr/lib/libMTLHud.dylib) takes its per-frame GPU time from
// FramePacing.framework: Metal's own command buffer class calls FPCommandBufferCreated/Committed/Scheduled/Completed,
// FramePacing passes them to the HUD's observer (-[MTLHUDService_FramePacing framePacingCommandBuffer...] on macOS
// 26.7.1), and the HUD adds a frame's buffers between two drawable presents (QuartzCore reports those itself). Our
// command buffer is not Metal's class, so without these calls the HUD shows frame times but no GPU time.
// Signatures (FramePacing on macOS 27 disassembled; the 26.7.1 HUD's observer selectors take the same arguments):
//   FPCommandBufferCreated(id cb, uint64_t creationMAT)    FPCommandBufferCommitted(id cb)   (it reads the clock)
//   FPCommandBufferScheduled(id cb, uint64_t kernelStartMAT, uint64_t kernelEndMAT)
//   FPCommandBufferCompleted(id cb, uint64_t gpuStartMAT, uint64_t gpuEndMAT)
// The plugin calls them only while the HUD is loaded in the process (or NVMTL_FRAMEPACING=1), decided when a command
// queue is made; otherwise a command buffer pays one load of a flag it copied at commit.
#pragma once
#include <stdint.h>

typedef struct {
    void (*created)(void *cb, uint64_t creation_mat);
    void (*committed)(void *cb);
    void (*scheduled)(void *cb, uint64_t kernel_start_mat, uint64_t kernel_end_mat);
    void (*completed)(void *cb, uint64_t gpu_start_mat, uint64_t gpu_end_mat);
} nvmtl_fp_hooks;

// on: every hook resolved and (the HUD is loaded or env "1"); env "0" turns it off. env: NVMTL_FRAMEPACING.
static inline int nvmtl_fp_decide(const nvmtl_fp_hooks *h, int hud_loaded, const char *env)
{
    if (!h->created || !h->committed || !h->scheduled || !h->completed) return 0;
    if (env && env[0] == '0' && !env[1]) return 0;
    return hud_loaded || (env && env[0] == '1' && !env[1]);
}

// Seconds on CLOCK_UPTIME_RAW (the plugin's GPUStartTime/GPUEndTime) to mach absolute ticks; 0 stays 0 (no time).
static inline uint64_t nvmtl_fp_mat(double seconds, uint32_t numer, uint32_t denom)
{
    if (!(seconds > 0) || !numer) return 0;
    return (uint64_t)(seconds * 1e9 * (double)denom / (double)numer + 0.5);
}

// Per command buffer: what has been sent, so each committed buffer gets Created+Committed, then one Scheduled, then
// one Completed, in that order, whatever path (early parts, errors, loss) gets it there.
typedef struct { uint8_t on, committed, scheduled, completed; } nvmtl_fp_cb;

static inline void nvmtl_fp_commit(nvmtl_fp_cb *s, const nvmtl_fp_hooks *h, int on, void *cb, uint64_t creation_mat)
{
    s->on = (uint8_t)(on != 0);
    if (!s->on || s->committed) return;
    s->committed = 1;
    h->created(cb, creation_mat); h->committed(cb);
}
static inline void nvmtl_fp_scheduled(nvmtl_fp_cb *s, const nvmtl_fp_hooks *h, void *cb, uint64_t kstart, uint64_t kend)
{
    if (!s->on || !s->committed || s->scheduled) return;
    s->scheduled = 1;
    h->scheduled(cb, kstart, kend);
}
// gpu_* 0: the buffer has no GPU time (failed, or its timestamps were unreadable); FramePacing still retires it.
static inline void nvmtl_fp_completed(nvmtl_fp_cb *s, const nvmtl_fp_hooks *h, void *cb, uint64_t kend, uint64_t gpu_start,
                                      uint64_t gpu_end)
{
    if (!s->on || !s->committed || s->completed) return;
    if (!s->scheduled) { s->scheduled = 1; h->scheduled(cb, kend, kend); }
    s->completed = 1;
    h->completed(cb, gpu_start, gpu_end);
}
