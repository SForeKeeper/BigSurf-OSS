#ifndef NVMTL_SUBMIT_ORDER_H
#define NVMTL_SUBMIT_ORDER_H

// Submit at commit (PLAN-drag 1d). A committing thread may submit its command buffer itself, without waiting for the
// execution worker, when every buffer ahead of it on its queue is already submitted. Entries are the queue's
// reservations in order, up to and including the new buffer. The buffer the worker is advancing (it runs
// nvmtlAdvancePart outside the class lock) is never submitted from here: it is passed only when all of its parts were
// already submitted ahead. Any other buffer gets submit(ctx, index), nvmtlSubmitAhead, which submits what it can in
// part order and returns nonzero only when nothing of that buffer is left unsubmitted.
typedef struct {
    unsigned char advancing;       // the worker is inside nvmtlAdvancePart for this buffer
    unsigned char ahead_complete;  // every part of it is submitted (set by nvmtlSubmitAhead)
} nvmtl_submit_order_entry;

typedef int (*nvmtl_submit_order_fn)(void *ctx, unsigned index);

// Returns how many leading entries are fully submitted after the walk; the walk stops at the first that is not,
// so nothing is ever submitted ahead of an earlier buffer's unsubmitted part.
static inline unsigned nvmtl_submit_order_walk(const nvmtl_submit_order_entry *entries, unsigned count,
                                               nvmtl_submit_order_fn submit, void *ctx)
{
    for (unsigned i = 0; i < count; ++i) {
        if (entries[i].advancing) {
            if (!entries[i].ahead_complete) return i;
            continue;
        }
        if (!submit(ctx, i)) return i;
    }
    return count;
}

#endif
