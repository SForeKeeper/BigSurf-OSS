#ifndef NVMTL_RECOVER_H
#define NVMTL_RECOVER_H

#include <stdint.h>

// Queue-loss recovery (#624): after xe bans the render exec queue, the backend gets a
// new exec queue on the same VM and VkDevice (Mesa patch 9008, bigsurf_anv_replace_queues) instead of turning itself
// off. Every submit records the queue generation it went to (g_queue_gen, under nvmtl_submit_mutex). The rules:
// - A buffer of an older generation is a victim, whatever its fence wait returned: xe signals the fences of the jobs
//   it cancels, and after a replacement ANV's check_status reads the new queue (amendment 1).
// - In the current generation, a failed submit, a failed fence wait or a missing completion witness is a loss. Its
//   observer takes nvmtl_submit_mutex and replaces the queue only if the generation is still the one the buffer went
//   to (amendment 3): that observer is the guilty buffer, any later one a victim. One guilty buffer per loss.
// - With the backend off (no export, the export failed, or an earlier unrecoverable failure) nothing is recovered.

// What one finished (or failed) submission was, for the Metal layer (nvmtl_vk_inflight_loss).
enum { NVMTL_LOSS_NONE = 0, NVMTL_LOSS_VICTIM = 1, NVMTL_LOSS_GUILTY = 2, NVMTL_LOSS_OFF = 3 };
// nvmtl_recover_decide's answer.
enum { NVMTL_RECOVER_OK = 0, NVMTL_RECOVER_VICTIM = 1, NVMTL_RECOVER_LOSS = 2, NVMTL_RECOVER_OFF = 3 };
// What saw the loss (the recovery log line's cause=).
enum { NVMTL_CAUSE_SUBMIT = 0, NVMTL_CAUSE_WAIT = 1, NVMTL_CAUSE_WITNESS = 2, NVMTL_CAUSE_SPARSE = 3 };

// The completion witness is read only for a buffer that can still complete normally: the backend is up, its fence wait
// succeeded and no replacement happened since its submit. A victim's witness slot is never written (its job was
// cancelled); polling it would cost the witness wait (1000 ms) per victim.
static inline int nvmtl_recover_needs_witness(int on, int wait_ok, uint32_t fgen, uint32_t gen)
{
    return on && wait_ok && fgen == gen;
}

// on: g_state == 1. wait_ok: the fence wait (or submit) returned VK_SUCCESS. witness: nvmtl_keep_verdict's value
// (1 seen, 0 none or overwritten by a later witness, -1 missing); 0 when it was not read. fgen: the generation the
// buffer was submitted to; gen: the current one, read after the wait and the witness.
static inline int nvmtl_recover_decide(int on, int wait_ok, int witness, uint32_t fgen, uint32_t gen)
{
    if (!on) return NVMTL_RECOVER_OFF;
    if (fgen != gen) return NVMTL_RECOVER_VICTIM;
    if (!wait_ok || witness < 0) return NVMTL_RECOVER_LOSS;
    return NVMTL_RECOVER_OK;
}

// Under nvmtl_submit_mutex, for an observer of a loss: guilty (it replaces the queue) when no replacement happened
// since its buffer was submitted, else a victim of the replacement that did.
static inline int nvmtl_recover_claim(uint32_t fgen, uint32_t gen)
{
    return fgen == gen ? NVMTL_LOSS_GUILTY : NVMTL_LOSS_VICTIM;
}

// The guilty claimant's result: GUILTY when the export exists and replaced the queues, else OFF (backend off, as
// before the export existed).
static inline int nvmtl_recover_outcome(int have_export, int export_ok)
{
    return have_export && export_ok ? NVMTL_LOSS_GUILTY : NVMTL_LOSS_OFF;
}

// Metal's command-buffer error for a loss, as Metal.framework maps IOAccel's errors (PLAN section 2):
// guilty -> MTLCommandBufferErrorTimeout (2), victim -> MTLCommandBufferErrorInternal (1); 0 for anything else.
static inline long nvmtl_loss_mtl_code(int loss)
{
    return loss == NVMTL_LOSS_GUILTY ? 2 : loss == NVMTL_LOSS_VICTIM ? 1 : 0;
}
static inline const char *nvmtl_loss_mtl_text(int loss)
{
    return loss == NVMTL_LOSS_GUILTY ? "Caused GPU Timeout Error"
         : loss == NVMTL_LOSS_VICTIM ? "Discarded (victim of GPU error/recovery)" : 0;
}

static inline const char *nvmtl_recover_cause_name(int cause)
{
    switch (cause) {
    case NVMTL_CAUSE_SUBMIT: return "submit";
    case NVMTL_CAUSE_WAIT: return "wait";
    case NVMTL_CAUSE_WITNESS: return "witness";
    case NVMTL_CAUSE_SPARSE: return "sparse";
    default: return "?";
    }
}

#endif
