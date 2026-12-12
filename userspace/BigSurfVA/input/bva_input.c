/* SPDX-License-Identifier: MIT */
#include "bva_input.h"
#include <limits.h>
#include <string.h>

bva_result bva_input_descriptor(const bva_layout *l, VASurfaceAttribExternalBuffers *d, uintptr_t *buffer)
{
    if (!l || !d || !buffer) return BVA_BAD_LAYOUT;
    size_t mapped_size = l->mapped_size ? l->mapped_size : l->size;
    if (!l->base || !l->size || mapped_size < l->size || mapped_size > UINT32_MAX ||
        mapped_size > UINTPTR_MAX - l->base || !l->width || !l->height ||
        l->width > INT_MAX || l->height > INT_MAX ||
        l->page_size < 4096 || (l->page_size & (l->page_size - 1)) ||
        l->base % l->page_size || mapped_size % l->page_size)
        return BVA_BAD_LAYOUT;
    uint64_t row, rows[2];
    if (l->fourcc == VA_FOURCC_NV12) {
        if (l->planes != 2 || (l->width & 1) || (l->height & 1)) return BVA_BAD_LAYOUT;
        row = l->width;
        rows[0] = l->height;
        rows[1] = l->height / 2;
    } else if (l->fourcc == VA_FOURCC_BGRA) {
        if (l->planes != 1) return BVA_BAD_LAYOUT;
        row = (uint64_t)l->width * 4;
        rows[0] = l->height;
        rows[1] = 0;
    } else return BVA_BAD_LAYOUT;
    uint64_t end = 0;
    for (unsigned p = 0; p < l->planes; ++p) {
        if (l->pitch[p] < row || l->pitch[p] > UINT32_MAX ||
            l->offset[p] > l->size || l->offset[p] < end ||
            rows[p] > (l->size - l->offset[p]) / l->pitch[p])
            return BVA_BAD_LAYOUT;
        end = l->offset[p] + rows[p] * l->pitch[p];
    }
    /* Patched iHD preserves NV12 byte remainders after custom GMM creation.
     * VDENC takes a 64-byte aligned raw base and integral UV rows relative to
     * that base: the pitches and the two subrow remainders must match.
     * Keep the BGRA/VPP path's existing zero-offset contract.
     */
    if (l->fourcc == VA_FOURCC_NV12) {
        if (l->offset[0] % 64 || l->pitch[0] != l->pitch[1] ||
            (l->offset[1] - l->offset[0]) % l->pitch[0])
            return BVA_NEEDS_ALIAS;
    } else if (l->offset[0]) return BVA_NEEDS_ALIAS;
    memset(d, 0, sizeof(*d));
    *buffer = l->base;
    d->pixel_format = l->fourcc;
    d->width = l->width;
    d->height = l->height;
    d->data_size = (uint32_t)mapped_size;
    d->num_planes = l->planes;
    for (unsigned p = 0; p < l->planes; ++p) {
        d->pitches[p] = (uint32_t)l->pitch[p];
        d->offsets[p] = (uint32_t)l->offset[p];
    }
    d->buffers = buffer;
    d->num_buffers = 1;
    return BVA_OK;
}

bva_result bva_input_open(bva_input *in, VADisplay display, const bva_source_ops *ops, void *source)
{
    if (!in || !ops || !ops->retain || !ops->wait || !ops->lock ||
        !ops->describe || !ops->unlock || !ops->release) return BVA_SOURCE_FAILED;
    if (in->active) return BVA_BUSY;
    ops->retain(source);
    if (ops->wait(source) || ops->lock(source)) {
        ops->release(source);
        return BVA_SOURCE_FAILED;
    }
    bva_layout l = {0};
    VASurfaceAttribExternalBuffers d;
    uintptr_t pointer;
    bva_result result = BVA_SOURCE_FAILED;
    if (ops->describe(source, &l)) goto fail;
    result = bva_input_descriptor(&l, &d, &pointer);
    if (result != BVA_OK) goto fail;
    VASurfaceAttrib a[3] = {0};
    a[0].type = VASurfaceAttribPixelFormat;
    a[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[0].value.type = VAGenericValueTypeInteger;
    a[0].value.value.i = l.fourcc;
    a[1].type = VASurfaceAttribMemoryType;
    a[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[1].value.type = VAGenericValueTypeInteger;
    a[1].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR;
    a[2].type = VASurfaceAttribExternalBufferDescriptor;
    a[2].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[2].value.type = VAGenericValueTypePointer;
    a[2].value.value.p = &d;
    VASurfaceID id = VA_INVALID_SURFACE;
    in->va_status = vaCreateSurfaces(display,
        l.fourcc == VA_FOURCC_NV12 ? VA_RT_FORMAT_YUV420 : VA_RT_FORMAT_RGB32,
        l.width, l.height, &id, 1, a, 3);
    if (in->va_status != VA_STATUS_SUCCESS) { result = BVA_VA_FAILED; goto fail; }
    in->display = display;
    in->surface = id;
    in->source = source;
    in->ops = ops;
    in->layout = l;
    in->active = 1;
    return BVA_OK;
fail:
    ops->unlock(source);
    ops->release(source);
    return result;
}

bva_result bva_input_close(bva_input *in)
{
    if (!in) return BVA_SOURCE_FAILED;
    if (!in->active) return BVA_OK;
    in->va_status = vaSyncSurface(in->display, in->surface);
    if (in->va_status != VA_STATUS_SUCCESS) return BVA_VA_FAILED;
    in->va_status = vaDestroySurfaces(in->display, &in->surface, 1);
    if (in->va_status != VA_STATUS_SUCCESS) return BVA_VA_FAILED;
    in->ops->unlock(in->source);
    in->ops->release(in->source);
    in->active = 0;
    in->surface = VA_INVALID_SURFACE;
    in->layout = (bva_layout){0};
    return BVA_OK;
}
