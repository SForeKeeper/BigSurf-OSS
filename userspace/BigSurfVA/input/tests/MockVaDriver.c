/* SPDX-License-Identifier: MIT */
/* Minimal libva backend (mock_drv_video.so) exercising real libavcodec
 * h264_vaapi, libavutil hwcontext_vaapi, and BigSurfVA zero-copy input paths on
 * the host without GPU access (#781).
 */
#include "MockVaDriver.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>

#define MOCK_MAX_CONFIGS 16
#define MOCK_MAX_CONTEXTS 16
#define MOCK_MAX_BUFFERS 256
#define MOCK_MAX_IMAGES 32

typedef struct {
    int used;
    VAProfile profile;
    VAEntrypoint entrypoint;
    uint32_t rc_mode;
} mock_config_t;

typedef struct {
    int used;
    VAConfigID config_id;
    VAEntrypoint entrypoint;
    VASurfaceID current_target;
    VABufferID current_coded_buf;
    int current_is_idr;
} mock_context_t;

typedef struct {
    int used;
    VABufferType type;
    unsigned int size;
    void *storage;
    VACodedBufferSegment coded_seg;
} mock_buffer_t;

typedef struct {
    int used;
    VABufferID buf_id;
} mock_image_t;

typedef struct {
    mock_config_t configs[MOCK_MAX_CONFIGS];
    mock_context_t contexts[MOCK_MAX_CONTEXTS];
    mock_buffer_t buffers[MOCK_MAX_BUFFERS];
    mock_image_t images[MOCK_MAX_IMAGES];
} mock_driver_priv_t;

mock_va_state_t mock_va_state;

void mock_va_reset(void)
{
    memset(&mock_va_state, 0, sizeof(mock_va_state));
}

static mock_driver_priv_t *priv_of(VADriverContextP ctx)
{
    return (mock_driver_priv_t *)ctx->pDriverData;
}

static VAStatus mock_terminate(VADriverContextP ctx)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (p) {
        for (int i = 1; i < MOCK_MAX_BUFFERS; ++i)
            free(p->buffers[i].storage);
        free(p);
        ctx->pDriverData = NULL;
    }
    ++mock_va_state.terminate_calls;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_query_config_profiles(VADriverContextP ctx, VAProfile *list, int *num)
{
    (void)ctx;
    list[0] = VAProfileH264ConstrainedBaseline;
    list[1] = VAProfileH264Main;
    list[2] = VAProfileH264High;
    list[3] = VAProfileNone;
    *num = 4;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_query_config_entrypoints(VADriverContextP ctx, VAProfile profile,
                                              VAEntrypoint *list, int *num)
{
    (void)ctx;
    if (profile == VAProfileNone) {
        list[0] = VAEntrypointVideoProc;
        *num = 1;
        return VA_STATUS_SUCCESS;
    }
    if (profile == VAProfileH264High || profile == VAProfileH264Main ||
        profile == VAProfileH264ConstrainedBaseline) {
        list[0] = VAEntrypointEncSlice;
        if (mock_va_state.disable_enc_slice_lp) {
            *num = 1;
        } else {
            list[1] = VAEntrypointEncSliceLP;
            *num = 2;
        }
        return VA_STATUS_SUCCESS;
    }
    *num = 0;
    return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
}

static VAStatus mock_get_config_attributes(VADriverContextP ctx, VAProfile profile,
                                           VAEntrypoint entrypoint, VAConfigAttrib *list, int n)
{
    (void)ctx;
    (void)profile;
    for (int i = 0; i < n; ++i) {
        switch (list[i].type) {
        case VAConfigAttribRTFormat:
            list[i].value = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_RGB32;
            break;
        case VAConfigAttribRateControl:
            list[i].value = entrypoint == VAEntrypointVideoProc
                ? 0 : (VA_RC_CBR | VA_RC_VBR | VA_RC_CQP);
            break;
        case VAConfigAttribEncMaxRefFrames:
            list[i].value = 1u | (1u << 16);
            break;
        case VAConfigAttribEncMaxSlices:
            list[i].value = 8;
            break;
        case VAConfigAttribEncSliceStructure:
            list[i].value = VA_ENC_SLICE_STRUCTURE_ARBITRARY_ROWS;
            break;
        case VAConfigAttribEncPackedHeaders:
            list[i].value = VA_ENC_PACKED_HEADER_SEQUENCE |
                            VA_ENC_PACKED_HEADER_PICTURE |
                            VA_ENC_PACKED_HEADER_SLICE |
                            VA_ENC_PACKED_HEADER_MISC;
            break;
        default:
            list[i].value = VA_ATTRIB_NOT_SUPPORTED;
            break;
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_create_config(VADriverContextP ctx, VAProfile profile,
                                   VAEntrypoint entrypoint, VAConfigAttrib *attribs,
                                   int num_attribs, VAConfigID *out_id)
{
    mock_driver_priv_t *p = priv_of(ctx);
    for (int i = 1; i < MOCK_MAX_CONFIGS; ++i) {
        if (!p->configs[i].used) {
            p->configs[i].used = 1;
            p->configs[i].profile = profile;
            p->configs[i].entrypoint = entrypoint;
            p->configs[i].rc_mode = 0;
            for (int a = 0; a < num_attribs; ++a) {
                if (attribs[a].type == VAConfigAttribRateControl)
                    p->configs[i].rc_mode = attribs[a].value;
            }
            if (entrypoint == VAEntrypointEncSlice || entrypoint == VAEntrypointEncSliceLP) {
                mock_va_state.last_enc_profile = profile;
                mock_va_state.last_enc_entrypoint = entrypoint;
                mock_va_state.last_rc_mode = p->configs[i].rc_mode;
            }
            *out_id = (VAConfigID)i;
            return VA_STATUS_SUCCESS;
        }
    }
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus mock_destroy_config(VADriverContextP ctx, VAConfigID id)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (id < 1 || id >= MOCK_MAX_CONFIGS || !p->configs[id].used)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    memset(&p->configs[id], 0, sizeof(p->configs[id]));
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_query_surface_attributes(VADriverContextP ctx, VAConfigID config,
                                              VASurfaceAttrib *attribs, unsigned int *num)
{
    (void)ctx;
    (void)config;
    if (!attribs) {
        *num = 2;
        return VA_STATUS_SUCCESS;
    }
    if (*num < 2) {
        *num = 2;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    memset(attribs, 0, 2 * sizeof(*attribs));
    attribs[0].type = VASurfaceAttribPixelFormat;
    attribs[0].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_FOURCC_NV12;
    attribs[1].type = VASurfaceAttribPixelFormat;
    attribs[1].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type = VAGenericValueTypeInteger;
    attribs[1].value.value.i = VA_FOURCC_BGRA;
    *num = 2;
    return VA_STATUS_SUCCESS;
}

static VASurfaceID alloc_surface_slot(void)
{
    for (unsigned i = 1; i < MOCK_MAX_SURFACES; ++i) {
        if (!mock_va_state.surfaces[i].active)
            return i;
    }
    return VA_INVALID_SURFACE;
}

static VAStatus mock_create_surfaces2(VADriverContextP ctx, unsigned int format,
                                      unsigned int width, unsigned int height,
                                      VASurfaceID *surfaces, unsigned int num_surfaces,
                                      VASurfaceAttrib *attribs, unsigned int num_attribs)
{
    (void)ctx;
    (void)format;
    int is_userptr = 0;
    uint32_t fourcc = VA_FOURCC_NV12;
    const VASurfaceAttribExternalBuffers *ext = NULL;
    for (unsigned a = 0; a < num_attribs; ++a) {
        if (attribs[a].type == VASurfaceAttribPixelFormat)
            fourcc = (uint32_t)attribs[a].value.value.i;
        else if (attribs[a].type == VASurfaceAttribMemoryType &&
                 attribs[a].value.value.i == VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR)
            is_userptr = 1;
        else if (attribs[a].type == VASurfaceAttribExternalBufferDescriptor)
            ext = (const VASurfaceAttribExternalBuffers *)attribs[a].value.value.p;
    }
    if (is_userptr && mock_va_state.fail_userptr_create)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;

    for (unsigned n = 0; n < num_surfaces; ++n) {
        VASurfaceID id = alloc_surface_slot();
        if (id == VA_INVALID_SURFACE)
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        mock_surface_info *s = &mock_va_state.surfaces[id];
        memset(s, 0, sizeof(*s));
        s->active = 1;
        s->is_userptr = is_userptr;
        s->fourcc = fourcc;
        s->width = width;
        s->height = height;
        if (is_userptr && ext) {
            s->userptr_base = ext->buffers ? ext->buffers[0] : 0;
            s->data_size = ext->data_size;
            s->num_planes = ext->num_planes;
            for (unsigned p = 0; p < 2 && p < ext->num_planes; ++p) {
                s->pitches[p] = ext->pitches[p];
                s->offsets[p] = ext->offsets[p];
            }
            ++mock_va_state.userptr_imports;
            ++mock_va_state.active_userptr_surfaces;
            mock_va_state.last_userptr_surface = id;
        } else {
            ++mock_va_state.pool_surfaces_created;
            ++mock_va_state.active_pool_surfaces;
        }
        surfaces[n] = id;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_create_surfaces(VADriverContextP ctx, int width, int height,
                                     int format, int num_surfaces, VASurfaceID *surfaces)
{
    return mock_create_surfaces2(ctx, (unsigned)format, (unsigned)width, (unsigned)height,
                                 surfaces, (unsigned)num_surfaces, NULL, 0);
}

static VAStatus mock_destroy_surfaces(VADriverContextP ctx, VASurfaceID *list, int n)
{
    (void)ctx;
    for (int i = 0; i < n; ++i) {
        VASurfaceID id = list[i];
        if (id < 1 || id >= MOCK_MAX_SURFACES || !mock_va_state.surfaces[id].active)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (mock_va_state.surfaces[id].is_userptr)
            --mock_va_state.active_userptr_surfaces;
        else
            --mock_va_state.active_pool_surfaces;
        mock_va_state.surfaces[id].active = 0;
        ++mock_va_state.surfaces_destroyed;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_create_context(VADriverContextP ctx, VAConfigID config_id,
                                    int width, int height, int flag,
                                    VASurfaceID *targets, int num_targets,
                                    VAContextID *out_ctx)
{
    (void)width;
    (void)height;
    (void)flag;
    (void)targets;
    (void)num_targets;
    mock_driver_priv_t *p = priv_of(ctx);
    if (config_id < 1 || config_id >= MOCK_MAX_CONFIGS || !p->configs[config_id].used)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    for (int i = 1; i < MOCK_MAX_CONTEXTS; ++i) {
        if (!p->contexts[i].used) {
            p->contexts[i].used = 1;
            p->contexts[i].config_id = config_id;
            p->contexts[i].entrypoint = p->configs[config_id].entrypoint;
            p->contexts[i].current_target = VA_INVALID_SURFACE;
            p->contexts[i].current_coded_buf = VA_INVALID_ID;
            *out_ctx = (VAContextID)i;
            return VA_STATUS_SUCCESS;
        }
    }
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus mock_destroy_context(VADriverContextP ctx, VAContextID id)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (id < 1 || id >= MOCK_MAX_CONTEXTS || !p->contexts[id].used)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    memset(&p->contexts[id], 0, sizeof(p->contexts[id]));
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_create_buffer(VADriverContextP ctx, VAContextID context,
                                   VABufferType type, unsigned int size,
                                   unsigned int num_elements, void *data,
                                   VABufferID *out_buf)
{
    (void)context;
    mock_driver_priv_t *p = priv_of(ctx);
    size_t total = (size_t)size * (num_elements ? num_elements : 1);
    if (total < 64)
        total = 64;
    for (int i = 1; i < MOCK_MAX_BUFFERS; ++i) {
        if (!p->buffers[i].used) {
            void *mem = calloc(1, total);
            if (!mem)
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            if (data && size * num_elements > 0)
                memcpy(mem, data, (size_t)size * num_elements);
            p->buffers[i].used = 1;
            p->buffers[i].type = type;
            p->buffers[i].size = (unsigned int)total;
            p->buffers[i].storage = mem;
            *out_buf = (VABufferID)i;
            return VA_STATUS_SUCCESS;
        }
    }
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus mock_destroy_buffer(VADriverContextP ctx, VABufferID id)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (id < 1 || id >= MOCK_MAX_BUFFERS || !p->buffers[id].used)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    free(p->buffers[id].storage);
    memset(&p->buffers[id], 0, sizeof(p->buffers[id]));
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_map_buffer(VADriverContextP ctx, VABufferID id, void **pbuf)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (id < 1 || id >= MOCK_MAX_BUFFERS || !p->buffers[id].used)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (p->buffers[id].type == VAEncCodedBufferType) {
        *pbuf = &p->buffers[id].coded_seg;
    } else {
        if (p->buffers[id].type == VAImageBufferType)
            ++mock_va_state.cpu_image_maps;
        *pbuf = p->buffers[id].storage;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_map_buffer2(VADriverContextP ctx, VABufferID id, void **pbuf, uint32_t flags)
{
    (void)flags;
    return mock_map_buffer(ctx, id, pbuf);
}

static VAStatus mock_unmap_buffer(VADriverContextP ctx, VABufferID id)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (id < 1 || id >= MOCK_MAX_BUFFERS || !p->buffers[id].used)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_begin_picture(VADriverContextP ctx, VAContextID context, VASurfaceID target)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (context < 1 || context >= MOCK_MAX_CONTEXTS || !p->contexts[context].used)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (target < 1 || target >= MOCK_MAX_SURFACES || !mock_va_state.surfaces[target].active)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (p->contexts[context].entrypoint != VAEntrypointVideoProc &&
        mock_va_state.fail_encode_begin)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    p->contexts[context].current_target = target;
    p->contexts[context].current_coded_buf = VA_INVALID_ID;
    p->contexts[context].current_is_idr = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_render_picture(VADriverContextP ctx, VAContextID context,
                                    VABufferID *buffers, int num_buffers)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (context < 1 || context >= MOCK_MAX_CONTEXTS || !p->contexts[context].used)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    mock_context_t *mc = &p->contexts[context];
    for (int i = 0; i < num_buffers; ++i) {
        VABufferID bid = buffers[i];
        if (bid < 1 || bid >= MOCK_MAX_BUFFERS || !p->buffers[bid].used)
            return VA_STATUS_ERROR_INVALID_BUFFER;
        mock_buffer_t *b = &p->buffers[bid];
        if (b->type == VAProcPipelineParameterBufferType) {
            const VAProcPipelineParameterBuffer *vp = b->storage;
            if (vp->surface < 1 || vp->surface >= MOCK_MAX_SURFACES ||
                !mock_va_state.surfaces[vp->surface].active)
                return VA_STATUS_ERROR_INVALID_SURFACE;
            mock_va_state.has_vpp = 1;
            mock_va_state.vpp_input_surface = vp->surface;
            mock_va_state.vpp_output_surface = mc->current_target;
            mock_va_state.vpp_in_std = vp->surface_color_standard;
            mock_va_state.vpp_out_std = vp->output_color_standard;
            mock_va_state.vpp_in_range = vp->input_color_properties.color_range;
            mock_va_state.vpp_out_range = vp->output_color_properties.color_range;
            if (vp->surface_region)
                mock_va_state.vpp_in_rect = *vp->surface_region;
            if (vp->output_region)
                mock_va_state.vpp_out_rect = *vp->output_region;
        } else if (b->type == VAEncSequenceParameterBufferType) {
            memcpy(&mock_va_state.last_seq, b->storage, sizeof(mock_va_state.last_seq));
            mock_va_state.has_seq = 1;
        } else if (b->type == VAEncPictureParameterBufferType) {
            memcpy(&mock_va_state.last_pic, b->storage, sizeof(mock_va_state.last_pic));
            mock_va_state.has_pic = 1;
            mc->current_coded_buf = mock_va_state.last_pic.coded_buf;
            mc->current_is_idr = mock_va_state.last_pic.pic_fields.bits.idr_pic_flag;
        } else if (b->type == VAEncMiscParameterBufferType) {
            const VAEncMiscParameterBuffer *m = b->storage;
            if (m->type == VAEncMiscParameterTypeRateControl) {
                memcpy(&mock_va_state.last_rc, m->data, sizeof(mock_va_state.last_rc));
                mock_va_state.has_rc = 1;
            } else if (m->type == VAEncMiscParameterTypeHRD) {
                memcpy(&mock_va_state.last_hrd, m->data, sizeof(mock_va_state.last_hrd));
                mock_va_state.has_hrd = 1;
            } else if (m->type == VAEncMiscParameterTypeFrameRate) {
                memcpy(&mock_va_state.last_fr, m->data, sizeof(mock_va_state.last_fr));
                mock_va_state.has_fr = 1;
            }
        }
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_end_picture(VADriverContextP ctx, VAContextID context)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (context < 1 || context >= MOCK_MAX_CONTEXTS || !p->contexts[context].used)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    mock_context_t *mc = &p->contexts[context];
    if (mc->entrypoint == VAEntrypointVideoProc) {
        if (mock_va_state.fail_vpp_end)
            return VA_STATUS_ERROR_OPERATION_FAILED;
        ++mock_va_state.vpp_renders;
        return VA_STATUS_SUCCESS;
    }
    if (mock_va_state.fail_encode_end)
        return VA_STATUS_ERROR_OPERATION_FAILED;
    if (mc->current_coded_buf >= 1 && mc->current_coded_buf < MOCK_MAX_BUFFERS &&
        p->buffers[mc->current_coded_buf].used) {
        mock_buffer_t *cb = &p->buffers[mc->current_coded_buf];
        uint8_t *nal = cb->storage;
        nal[0] = 0x00;
        nal[1] = 0x00;
        nal[2] = 0x00;
        nal[3] = 0x01;
        nal[4] = mc->current_is_idr ? 0x65 : 0x41;
        nal[5] = (uint8_t)(mock_va_state.enc_pictures & 0xffu);
        cb->coded_seg.size = 16;
        cb->coded_seg.bit_offset = 0;
        cb->coded_seg.status = 0;
        cb->coded_seg.reserved = 0;
        cb->coded_seg.buf = nal;
        cb->coded_seg.next = NULL;
    }
    ++mock_va_state.enc_pictures;
    if (mc->current_is_idr)
        ++mock_va_state.idr_pictures;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_sync_surface(VADriverContextP ctx, VASurfaceID target)
{
    (void)ctx;
    if (target < 1 || target >= MOCK_MAX_SURFACES || !mock_va_state.surfaces[target].active)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    ++mock_va_state.sync_surface_calls;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_sync_surface2(VADriverContextP ctx, VASurfaceID target, uint64_t timeout_ns)
{
    (void)timeout_ns;
    return mock_sync_surface(ctx, target);
}

static VAStatus mock_sync_buffer(VADriverContextP ctx, VABufferID buf_id, uint64_t timeout_ns)
{
    (void)timeout_ns;
    if (buf_id == VA_INVALID_ID) {
        ++mock_va_state.sync_buffer_probes;
        return VA_STATUS_SUCCESS;
    }
    mock_driver_priv_t *p = priv_of(ctx);
    if (buf_id < 1 || buf_id >= MOCK_MAX_BUFFERS || !p->buffers[buf_id].used)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (mock_va_state.fail_sync_buffer)
        return VA_STATUS_ERROR_TIMEDOUT;
    if (mock_va_state.sync_delay_ns > 0) {
        struct timespec ts = {
            .tv_sec = (time_t)(mock_va_state.sync_delay_ns / 1000000000ull),
            .tv_nsec = (long)(mock_va_state.sync_delay_ns % 1000000000ull),
        };
        nanosleep(&ts, NULL);
    }
    ++mock_va_state.sync_buffer_waits;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_query_image_formats(VADriverContextP ctx, VAImageFormat *list, int *num)
{
    (void)ctx;
    memset(list, 0, 2 * sizeof(*list));
    list[0].fourcc = VA_FOURCC_NV12;
    list[0].byte_order = VA_LSB_FIRST;
    list[0].bits_per_pixel = 12;
    list[1].fourcc = VA_FOURCC_BGRA;
    list[1].byte_order = VA_LSB_FIRST;
    list[1].bits_per_pixel = 32;
    list[1].depth = 32;
    list[1].red_mask = 0x00ff0000u;
    list[1].green_mask = 0x0000ff00u;
    list[1].blue_mask = 0x000000ffu;
    list[1].alpha_mask = 0xff000000u;
    *num = 2;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_derive_image(VADriverContextP ctx, VASurfaceID surface, VAImage *image)
{
    if (surface < 1 || surface >= MOCK_MAX_SURFACES || !mock_va_state.surfaces[surface].active)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    mock_driver_priv_t *p = priv_of(ctx);
    const mock_surface_info *s = &mock_va_state.surfaces[surface];
    unsigned int size = s->width * s->height * 3 / 2;
    VABufferID bid = VA_INVALID_ID;
    if (mock_create_buffer(ctx, 0, VAImageBufferType, size, 1, NULL, &bid) != VA_STATUS_SUCCESS)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    for (int i = 1; i < MOCK_MAX_IMAGES; ++i) {
        if (!p->images[i].used) {
            p->images[i].used = 1;
            p->images[i].buf_id = bid;
            memset(image, 0, sizeof(*image));
            image->image_id = (VAImageID)i;
            image->buf = bid;
            image->format.fourcc = VA_FOURCC_NV12;
            image->format.byte_order = VA_LSB_FIRST;
            image->format.bits_per_pixel = 12;
            image->width = (uint16_t)s->width;
            image->height = (uint16_t)s->height;
            image->data_size = size;
            image->num_planes = 2;
            image->pitches[0] = s->width;
            image->pitches[1] = s->width;
            image->offsets[0] = 0;
            image->offsets[1] = s->width * s->height;
            ++mock_va_state.cpu_image_ops;
            return VA_STATUS_SUCCESS;
        }
    }
    mock_destroy_buffer(ctx, bid);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

static VAStatus mock_destroy_image(VADriverContextP ctx, VAImageID image)
{
    mock_driver_priv_t *p = priv_of(ctx);
    if (image < 1 || image >= MOCK_MAX_IMAGES || !p->images[image].used)
        return VA_STATUS_ERROR_INVALID_IMAGE;
    mock_destroy_buffer(ctx, p->images[image].buf_id);
    memset(&p->images[image], 0, sizeof(p->images[image]));
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_query_config_attributes(VADriverContextP ctx, VAConfigID config_id,
                                             VAProfile *profile, VAEntrypoint *entrypoint,
                                             VAConfigAttrib *attrib_list, int *num_attribs)
{
    (void)attrib_list;
    mock_driver_priv_t *p = priv_of(ctx);
    if (config_id < 1 || config_id >= MOCK_MAX_CONFIGS || !p->configs[config_id].used)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    if (profile)
        *profile = p->configs[config_id].profile;
    if (entrypoint)
        *entrypoint = p->configs[config_id].entrypoint;
    if (num_attribs)
        *num_attribs = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_buffer_set_num_elements(VADriverContextP ctx, VABufferID id, unsigned int n)
{
    (void)ctx;
    (void)id;
    (void)n;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_query_surface_status(VADriverContextP ctx, VASurfaceID target,
                                          VASurfaceStatus *status)
{
    (void)ctx;
    if (target < 1 || target >= MOCK_MAX_SURFACES || !mock_va_state.surfaces[target].active)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    *status = VASurfaceReady;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_create_image(VADriverContextP ctx, VAImageFormat *format,
                                  int width, int height, VAImage *image)
{
    (void)ctx;
    (void)format;
    (void)width;
    (void)height;
    (void)image;
    ++mock_va_state.cpu_image_ops;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_set_image_palette(VADriverContextP ctx, VAImageID image, unsigned char *pal)
{
    (void)ctx;
    (void)image;
    (void)pal;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_get_image(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                               unsigned int width, unsigned int height, VAImageID image)
{
    (void)ctx;
    (void)surface;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    (void)image;
    ++mock_va_state.cpu_image_ops;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_put_image(VADriverContextP ctx, VASurfaceID surface, VAImageID image,
                               int src_x, int src_y, unsigned int src_w, unsigned int src_h,
                               int dst_x, int dst_y, unsigned int dst_w, unsigned int dst_h)
{
    (void)ctx;
    (void)surface;
    (void)image;
    (void)src_x;
    (void)src_y;
    (void)src_w;
    (void)src_h;
    (void)dst_x;
    (void)dst_y;
    (void)dst_w;
    (void)dst_h;
    ++mock_va_state.cpu_image_ops;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_query_subpic_formats(VADriverContextP ctx, VAImageFormat *list,
                                          unsigned int *flags, unsigned int *num)
{
    (void)ctx;
    (void)list;
    (void)flags;
    if (num)
        *num = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_create_subpic(VADriverContextP ctx, VAImageID img, VASubpictureID *sub)
{
    (void)ctx;
    (void)img;
    (void)sub;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_destroy_subpic(VADriverContextP ctx, VASubpictureID sub)
{
    (void)ctx;
    (void)sub;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_set_subpic_image(VADriverContextP ctx, VASubpictureID sub, VAImageID img)
{
    (void)ctx;
    (void)sub;
    (void)img;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_set_subpic_chromakey(VADriverContextP ctx, VASubpictureID sub,
                                          unsigned int lo, unsigned int hi, unsigned int mask)
{
    (void)ctx;
    (void)sub;
    (void)lo;
    (void)hi;
    (void)mask;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_set_subpic_alpha(VADriverContextP ctx, VASubpictureID sub, float alpha)
{
    (void)ctx;
    (void)sub;
    (void)alpha;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_assoc_subpic(VADriverContextP ctx, VASubpictureID sub, VASurfaceID *targets,
                                  int num, short sx, short sy, unsigned short sw, unsigned short sh,
                                  short dx, short dy, unsigned short dw, unsigned short dh,
                                  unsigned int flags)
{
    (void)ctx;
    (void)sub;
    (void)targets;
    (void)num;
    (void)sx;
    (void)sy;
    (void)sw;
    (void)sh;
    (void)dx;
    (void)dy;
    (void)dw;
    (void)dh;
    (void)flags;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_deassoc_subpic(VADriverContextP ctx, VASubpictureID sub,
                                    VASurfaceID *targets, int num)
{
    (void)ctx;
    (void)sub;
    (void)targets;
    (void)num;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus mock_query_display_attribs(VADriverContextP ctx, VADisplayAttribute *list, int *num)
{
    (void)ctx;
    (void)list;
    if (num)
        *num = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_get_display_attribs(VADriverContextP ctx, VADisplayAttribute *list, int num)
{
    (void)ctx;
    (void)list;
    (void)num;
    return VA_STATUS_SUCCESS;
}

static VAStatus mock_set_display_attribs(VADriverContextP ctx, VADisplayAttribute *list, int num)
{
    (void)ctx;
    (void)list;
    (void)num;
    return VA_STATUS_SUCCESS;
}

VAStatus __vaDriverInit_1_0(VADriverContextP ctx);
VAStatus __vaDriverInit_1_0(VADriverContextP ctx)
{
    mock_driver_priv_t *p = calloc(1, sizeof(*p));
    if (!p)
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    ctx->pDriverData = p;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    ctx->max_profiles = 8;
    ctx->max_entrypoints = 4;
    ctx->max_attributes = 16;
    ctx->max_image_formats = 4;
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 1;
    ctx->str_vendor = "BigSurf Mock iHD VA Driver";

    struct VADriverVTable *vt = ctx->vtable;
    vt->vaTerminate = mock_terminate;
    vt->vaQueryConfigProfiles = mock_query_config_profiles;
    vt->vaQueryConfigEntrypoints = mock_query_config_entrypoints;
    vt->vaQueryConfigAttributes = mock_query_config_attributes;
    vt->vaGetConfigAttributes = mock_get_config_attributes;
    vt->vaCreateConfig = mock_create_config;
    vt->vaDestroyConfig = mock_destroy_config;
    vt->vaCreateSurfaces = mock_create_surfaces;
    vt->vaCreateSurfaces2 = mock_create_surfaces2;
    vt->vaDestroySurfaces = mock_destroy_surfaces;
    vt->vaQuerySurfaceAttributes = mock_query_surface_attributes;
    vt->vaCreateContext = mock_create_context;
    vt->vaDestroyContext = mock_destroy_context;
    vt->vaCreateBuffer = mock_create_buffer;
    vt->vaBufferSetNumElements = mock_buffer_set_num_elements;
    vt->vaDestroyBuffer = mock_destroy_buffer;
    vt->vaMapBuffer = mock_map_buffer;
    vt->vaMapBuffer2 = mock_map_buffer2;
    vt->vaUnmapBuffer = mock_unmap_buffer;
    vt->vaBeginPicture = mock_begin_picture;
    vt->vaRenderPicture = mock_render_picture;
    vt->vaEndPicture = mock_end_picture;
    vt->vaSyncSurface = mock_sync_surface;
    vt->vaSyncSurface2 = mock_sync_surface2;
    vt->vaQuerySurfaceStatus = mock_query_surface_status;
    vt->vaSyncBuffer = mock_sync_buffer;
    vt->vaQueryImageFormats = mock_query_image_formats;
    vt->vaCreateImage = mock_create_image;
    vt->vaDeriveImage = mock_derive_image;
    vt->vaDestroyImage = mock_destroy_image;
    vt->vaSetImagePalette = mock_set_image_palette;
    vt->vaGetImage = mock_get_image;
    vt->vaPutImage = mock_put_image;
    vt->vaQuerySubpictureFormats = mock_query_subpic_formats;
    vt->vaCreateSubpicture = mock_create_subpic;
    vt->vaDestroySubpicture = mock_destroy_subpic;
    vt->vaSetSubpictureImage = mock_set_subpic_image;
    vt->vaSetSubpictureChromakey = mock_set_subpic_chromakey;
    vt->vaSetSubpictureGlobalAlpha = mock_set_subpic_alpha;
    vt->vaAssociateSubpicture = mock_assoc_subpic;
    vt->vaDeassociateSubpicture = mock_deassoc_subpic;
    vt->vaQueryDisplayAttributes = mock_query_display_attribs;
    vt->vaGetDisplayAttributes = mock_get_display_attribs;
    vt->vaSetDisplayAttributes = mock_set_display_attribs;
    return VA_STATUS_SUCCESS;
}
