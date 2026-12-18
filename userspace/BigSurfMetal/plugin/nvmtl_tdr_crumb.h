/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef NVMTL_TDR_CRUMB_H
#define NVMTL_TDR_CRUMB_H
/* #731: this process's job-timeout breadcrumb (kexts/BigSurfXe/glue/include/bsxe_tdr_crumb.h). One host-visible
   buffer in ANV's VM, named to BigSurfXe once; each command buffer gets a sequence number at its start, which the GPU
   writes to `started` at the top of the pipe as the command buffer's first command (vkCmdWriteBufferMarkerAMD); each
   submit writes the command buffer's slot (its handle, the last pipeline it bound, that pipeline's function name and
   variant key) before vkQueueSubmit. A job timeout's capture prints the slot whose number equals `started`.

   The CPU never writes `started`. A slot's fields are written before its `seq`, and `submitted` last, so the kernel
   reading a slot whose seq matches sees that submit's fields; a slot reused 16 submits later no longer matches. */
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include "../../../kexts/BigSurfXe/glue/include/bsxe_tdr_crumb.h"

typedef struct {
    uint32_t kind;          /* BSXE_TDR_CRUMB_KIND_* */
    uint32_t variant[3];    /* compute: the variant's threadgroup lengths; render: 0 (its identity is the
                               function name: the plugin keeps no stable key for a vertex+fragment pair, since
                               every render pipeline is created with VK_NULL_HANDLE and nvk_pipeline holds no
                               key — a made-up one would name nothing an operator could look up) */
    uint64_t pipeline;      /* the VkPipeline bound */
    const char *function;   /* the nvk_pipeline's name, or NULL */
} nvmtl_crumb_bind;

static inline void nvmtl_crumb_init(struct bsxe_tdr_crumb *k)
{
    memset(k, 0, sizeof *k);
    k->magic = BSXE_TDR_CRUMB_MAGIC;
    k->version = BSXE_TDR_CRUMB_VERSION;
}

/* A pipeline's name for the crumb: "a" or "a/b" (vertex/fragment), cut to the slot's size. */
static inline void nvmtl_crumb_name(char out[BSXE_TDR_CRUMB_NAME], const char *a, const char *b)
{
    size_t n = 0;
    for (const char *s = a ? a : ""; *s && n + 1 < BSXE_TDR_CRUMB_NAME; s++) out[n++] = *s;
    if (b && *b && n + 1 < BSXE_TDR_CRUMB_NAME) {
        out[n++] = '/';
        for (const char *s = b; *s && n + 1 < BSXE_TDR_CRUMB_NAME; s++) out[n++] = *s;
    }
    out[n] = '\0';
}

/* The next command buffer's number: never 0 (an empty slot), wraps past 2^32 - 1. */
static inline uint32_t nvmtl_crumb_next(_Atomic uint32_t *counter)
{
    uint32_t seq;
    do seq = atomic_fetch_add_explicit(counter, 1, memory_order_relaxed) + 1; while (!seq);
    return seq;
}

/* At submit, under the submit lock (submits are ordered): the command buffer's slot, then `submitted`. */
static inline void nvmtl_crumb_submit(struct bsxe_tdr_crumb *k, uint32_t seq, uint64_t cmdbuf, const nvmtl_crumb_bind *b)
{
    struct bsxe_tdr_crumb_slot *s = &k->slot[seq % BSXE_TDR_CRUMB_SLOTS];
    s->seq = 0;
    atomic_thread_fence(memory_order_release);
    s->kind = b ? b->kind : BSXE_TDR_CRUMB_KIND_NONE;
    s->cmdbuf = cmdbuf;
    s->pipeline = b ? b->pipeline : 0;
    for (int d = 0; d < 3; d++) s->variant[d] = b ? b->variant[d] : 0;
    s->pad = 0;
    nvmtl_crumb_name(s->function, b ? b->function : NULL, NULL);
    atomic_thread_fence(memory_order_release);
    s->seq = seq;
    atomic_thread_fence(memory_order_release);
    k->submitted = seq;
}
#endif
