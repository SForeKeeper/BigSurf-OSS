#ifndef NVMTL_DYN_STATE_H
#define NVMTL_DYN_STATE_H
#include <stdint.h>
#include <string.h>

// What the command buffer last received for state a draw sets every time (PLAN-drawpath DP7): the graphics
// pipeline, the primitive topology and the vertex buffer bindings. Each set call marks ANV state dirty and the
// next draw re-emits it, so an equal value is not sent again. Bound pipelines, dynamic topology and vertex buffer
// bindings persist across pipeline binds and render passes; the state is still forgotten at every render pass begin
// and whenever the plugin sets one of them by other means. Binding a pipeline with dynamic vertex strides needs the
// strides set again, so it forgets the vertex buffers.
// #971: the provoking vertex mode and the index buffer binding are kept the same way. A GL quad draw binds the
// plugin's quad pattern buffer, the same one for every such draw of a pass.
#define NVMTL_DYN_NVB 32
typedef struct { const void *buf; uint64_t off, stride; } nvmtl_dyn_vb;
typedef struct { const void *pipe; uint32_t topo1; uint32_t vb_known; nvmtl_dyn_vb vb[NVMTL_DYN_NVB];
                 uint32_t prov1 /* 0 unknown, 1 first vertex, 2 last vertex */, ib32_1 /* 0 unknown, 1 16-bit, 2 32-bit */;
                 const void *ib; uint64_t ib_off; } nvmtl_dyn_state;

static inline void nvmtl_dyn_forget(nvmtl_dyn_state *d) { d->pipe = NULL; d->topo1 = 0; d->vb_known = 0; d->prov1 = 0; d->ib32_1 = 0; d->ib = NULL; }
// 1: bind it (and it is now known)
static inline int nvmtl_dyn_pipeline(nvmtl_dyn_state *d, const void *pipe, int dynamic_strides)
{
    if (pipe && d->pipe == pipe) return 0;
    d->pipe = pipe;
    if (dynamic_strides) d->vb_known = 0;
    return 1;
}
// 1: set it (topology and primitive restart; both follow the Metal primitive type)
static inline int nvmtl_dyn_topology(nvmtl_dyn_state *d, uint32_t type)
{
    if (d->topo1 == type + 1) return 0;
    d->topo1 = type + 1;
    return 1;
}
// 1: set it (VK_EXT_provoking_vertex mode)
static inline int nvmtl_dyn_provoking(nvmtl_dyn_state *d, int last)
{
    const uint32_t v = last ? 2u : 1u;
    if (d->prov1 == v) return 0;
    d->prov1 = v;
    return 1;
}
// 1: bind it (the index buffer, its offset and index size)
static inline int nvmtl_dyn_index_buffer(nvmtl_dyn_state *d, const void *buf, uint64_t off, int is32)
{
    const uint32_t v = is32 ? 2u : 1u;
    if (d->ib32_1 == v && d->ib == buf && d->ib_off == off) return 0;
    d->ib32_1 = v; d->ib = buf; d->ib_off = off;
    return 1;
}
// 1: bind it. stride is 0 for a pipeline with static strides.
static inline int nvmtl_dyn_vertex_buffer(nvmtl_dyn_state *d, uint32_t i, const void *buf, uint64_t off, uint64_t stride)
{
    if (i >= NVMTL_DYN_NVB) return 1;
    nvmtl_dyn_vb *v = &d->vb[i];
    if (((d->vb_known >> i) & 1) && v->buf == buf && v->off == off && v->stride == stride) return 0;
    v->buf = buf; v->off = off; v->stride = stride; d->vb_known |= 1u << i;
    return 1;
}
#endif
