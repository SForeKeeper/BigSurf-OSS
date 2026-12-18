// Host VA-API unit double for libbsvenc_vt.dylib's VA backend (#772); see bsv_mock_va.h.
// Injects hardware capability tables matching Intel iHD 26.3.5 on Lunar Lake (H.264
// ConstrainedBaseline/Main/High and HEVC Main EncSlice with CBR/VBR/CQP and packed
// sequence/picture/slice headers) and optionally injects initialization failure to test
// clean session refusal without leaked CoreMedia or VA objects.
#include "bsv_mock_va.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>

enum {
    MAX_CONFIGS = 32,
    MAX_CONTEXTS = 32,
    MAX_SURFACES = 128,
    MAX_BUFFERS = 512,
    MAX_IMAGES = 64,
    CODED_CAP = 65536,
};

typedef struct {
    bool alive;
    VAProfile profile;
    VAEntrypoint entrypoint;
    uint32_t rc_mode;
} mock_config;

typedef struct {
    bool alive;
    VAConfigID config;
    VAProfile profile;
    uint32_t width, height;
    uint32_t intra_period, intra_idr_period, ip_period;
    uint32_t rc_mode;
    uint32_t bits_per_second, target_percentage, window_size, max_qp;
    uint32_t hrd_buffer_size, hrd_initial_fullness;
    uint32_t framerate;
    VASurfaceID active_surface;
    VABufferID active_coded_buf;
    bool active_idr;
    uint32_t active_slices;
    uint32_t pending_packed_type;
    uint32_t pending_packed_bits;
    uint8_t stream_accum[CODED_CAP];
    size_t stream_len;
} mock_context;

typedef struct {
    bool alive;
    uint32_t width, height;
    uint8_t *nv12;
    size_t nv12_size;
} mock_surface;

typedef struct {
    bool alive;
    VABufferType type;
    uint8_t *data;
    size_t size;
    VASurfaceID derived_surface;
    VACodedBufferSegment coded_seg;
    uint8_t *coded_bytes;
} mock_buffer;

typedef struct {
    bool alive;
    VASurfaceID surface;
    VABufferID buf;
    uint32_t width, height;
} mock_image;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_fail_init;
static int g_display_token = 0x5641;
static mock_config g_configs[MAX_CONFIGS];
static mock_context g_contexts[MAX_CONTEXTS];
static mock_surface g_surfaces[MAX_SURFACES];
static mock_buffer g_buffers[MAX_BUFFERS];
static mock_image g_images[MAX_IMAGES];
static bsv_mock_va_snapshot g_snap;

static bool valid_dpy(VADisplay dpy)
{
    return dpy == (VADisplay)&g_display_token;
}

static bool is_hevc_profile(VAProfile p)
{
    return p == VAProfileHEVCMain || p == VAProfileHEVCMain10;
}

void bsv_mock_va_reset(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_SURFACES; ++i) { free(g_surfaces[i].nv12); }
    for (int i = 0; i < MAX_BUFFERS; ++i) {
        if (!g_buffers[i].derived_surface) free(g_buffers[i].data);
        free(g_buffers[i].coded_bytes);
    }
    memset(g_configs, 0, sizeof g_configs);
    memset(g_contexts, 0, sizeof g_contexts);
    memset(g_surfaces, 0, sizeof g_surfaces);
    memset(g_buffers, 0, sizeof g_buffers);
    memset(g_images, 0, sizeof g_images);
    memset(&g_snap, 0, sizeof g_snap);
    g_fail_init = 0;
    pthread_mutex_unlock(&g_lock);
}

void bsv_mock_va_set_fail_init(int fail)
{
    pthread_mutex_lock(&g_lock);
    g_fail_init = fail;
    pthread_mutex_unlock(&g_lock);
}

void bsv_mock_va_get_snapshot(bsv_mock_va_snapshot *out)
{
    if (!out) return;
    pthread_mutex_lock(&g_lock);
    *out = g_snap;
    pthread_mutex_unlock(&g_lock);
}

VADisplay vaGetDisplayDRM(int fd)
{
    if (fd < 0) return NULL;
    pthread_mutex_lock(&g_lock);
    ++g_snap.displays_opened;
    pthread_mutex_unlock(&g_lock);
    return (VADisplay)&g_display_token;
}

VAStatus vaInitialize(VADisplay dpy, int *major_version, int *minor_version)
{
    if (!valid_dpy(dpy)) return VA_STATUS_ERROR_INVALID_DISPLAY;
    pthread_mutex_lock(&g_lock);
    int fail = g_fail_init;
    pthread_mutex_unlock(&g_lock);
    if (fail) return VA_STATUS_ERROR_OPERATION_FAILED;
    if (major_version) *major_version = VA_MAJOR_VERSION;
    if (minor_version) *minor_version = VA_MINOR_VERSION;
    return VA_STATUS_SUCCESS;
}

VAStatus vaTerminate(VADisplay dpy)
{
    if (!valid_dpy(dpy)) return VA_STATUS_ERROR_INVALID_DISPLAY;
    pthread_mutex_lock(&g_lock);
    ++g_snap.displays_terminated;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

const char *vaErrorStr(VAStatus error_status)
{
    return error_status == VA_STATUS_SUCCESS ? "success" : "mock VA error";
}

const char *vaProfileStr(VAProfile profile)
{
    (void)profile;
    return "VAProfileMock";
}

const char *vaEntrypointStr(VAEntrypoint entrypoint)
{
    (void)entrypoint;
    return "VAEntrypointEncSlice";
}

VAMessageCallback vaSetErrorCallback(VADisplay dpy, VAMessageCallback cb, void *ctx)
{
    (void)dpy; (void)cb; (void)ctx;
    return NULL;
}

VAMessageCallback vaSetInfoCallback(VADisplay dpy, VAMessageCallback cb, void *ctx)
{
    (void)dpy; (void)cb; (void)ctx;
    return NULL;
}

const char *vaQueryVendorString(VADisplay dpy)
{
    return valid_dpy(dpy) ? "Intel iHD driver for Intel(R) Gen Graphics - 26.3.5 (mock)" : NULL;
}

static const VAProfile k_profiles[] = {
    VAProfileH264ConstrainedBaseline,
    VAProfileH264Main,
    VAProfileH264High,
    VAProfileHEVCMain,
};

int vaMaxNumProfiles(VADisplay dpy)
{
    return valid_dpy(dpy) ? (int)(sizeof k_profiles / sizeof k_profiles[0]) : 0;
}

VAStatus vaQueryConfigProfiles(VADisplay dpy, VAProfile *profile_list, int *num_profiles)
{
    if (!valid_dpy(dpy) || !profile_list || !num_profiles) return VA_STATUS_ERROR_INVALID_PARAMETER;
    int n = (int)(sizeof k_profiles / sizeof k_profiles[0]);
    memcpy(profile_list, k_profiles, sizeof k_profiles);
    *num_profiles = n;
    return VA_STATUS_SUCCESS;
}

int vaMaxNumEntrypoints(VADisplay dpy)
{
    return valid_dpy(dpy) ? 2 : 0;
}

VAStatus vaQueryConfigEntrypoints(VADisplay dpy, VAProfile profile, VAEntrypoint *entrypoint_list, int *num_entrypoints)
{
    if (!valid_dpy(dpy) || !entrypoint_list || !num_entrypoints) return VA_STATUS_ERROR_INVALID_PARAMETER;
    for (size_t i = 0; i < sizeof k_profiles / sizeof k_profiles[0]; ++i) {
        if (k_profiles[i] == profile) {
            entrypoint_list[0] = VAEntrypointEncSlice;
            *num_entrypoints = 1;
            return VA_STATUS_SUCCESS;
        }
    }
    *num_entrypoints = 0;
    return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
}

VAStatus vaGetConfigAttributes(VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint,
                               VAConfigAttrib *attrib_list, int num_attribs)
{
    (void)profile;
    if (!valid_dpy(dpy) || entrypoint != VAEntrypointEncSlice) return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    for (int i = 0; i < num_attribs; ++i) {
        switch (attrib_list[i].type) {
        case VAConfigAttribRTFormat:
            attrib_list[i].value = VA_RT_FORMAT_YUV420;
            break;
        case VAConfigAttribRateControl:
            attrib_list[i].value = VA_RC_CBR | VA_RC_VBR | VA_RC_CQP;
            break;
        case VAConfigAttribEncPackedHeaders:
            attrib_list[i].value = VA_ENC_PACKED_HEADER_SEQUENCE |
                                   VA_ENC_PACKED_HEADER_PICTURE |
                                   VA_ENC_PACKED_HEADER_SLICE;
            break;
        case VAConfigAttribEncMaxRefFrames:
            attrib_list[i].value = 1;
            break;
        case VAConfigAttribEncMaxSlices:
            attrib_list[i].value = 8;
            break;
        case VAConfigAttribEncSliceStructure:
            attrib_list[i].value = VA_ENC_SLICE_STRUCTURE_ARBITRARY_ROWS;
            break;
        case VAConfigAttribEncQualityRange:
            attrib_list[i].value = 7;
            break;
        default:
            attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
            break;
        }
    }
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateConfig(VADisplay dpy, VAProfile profile, VAEntrypoint entrypoint,
                        VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id)
{
    if (!valid_dpy(dpy) || !config_id) return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&g_lock);
    for (int i = 1; i < MAX_CONFIGS; ++i) {
        if (!g_configs[i].alive) {
            uint32_t rc = VA_RC_CQP;
            for (int j = 0; j < num_attribs; ++j)
                if (attrib_list[j].type == VAConfigAttribRateControl) rc = attrib_list[j].value;
            g_configs[i] = (mock_config){ .alive = true, .profile = profile, .entrypoint = entrypoint, .rc_mode = rc };
            *config_id = (VAConfigID)i;
            ++g_snap.configs_created;
            pthread_mutex_unlock(&g_lock);
            return VA_STATUS_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

VAStatus vaDestroyConfig(VADisplay dpy, VAConfigID config_id)
{
    if (!valid_dpy(dpy) || config_id <= 0 || config_id >= MAX_CONFIGS) return VA_STATUS_ERROR_INVALID_CONFIG;
    pthread_mutex_lock(&g_lock);
    if (g_configs[config_id].alive) {
        g_configs[config_id].alive = false;
        ++g_snap.configs_destroyed;
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaQuerySurfaceAttributes(VADisplay dpy, VAConfigID config, VASurfaceAttrib *attrib_list, unsigned int *num_attribs)
{
    if (!valid_dpy(dpy) || !num_attribs || config <= 0 || config >= MAX_CONFIGS) return VA_STATUS_ERROR_INVALID_CONFIG;
    static const VASurfaceAttrib k_attrs[3] = {
        { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value.i = VA_FOURCC_NV12 } },
        { .type = VASurfaceAttribMinWidth, .flags = VA_SURFACE_ATTRIB_GETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value.i = 16 } },
        { .type = VASurfaceAttribMaxWidth, .flags = VA_SURFACE_ATTRIB_GETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value.i = 8192 } },
    };
    if (!attrib_list) {
        *num_attribs = 3;
        return VA_STATUS_SUCCESS;
    }
    unsigned n = *num_attribs < 3 ? *num_attribs : 3;
    memcpy(attrib_list, k_attrs, n * sizeof k_attrs[0]);
    *num_attribs = n;
    return VA_STATUS_SUCCESS;
}

int vaMaxNumImageFormats(VADisplay dpy)
{
    return valid_dpy(dpy) ? 1 : 0;
}

VAStatus vaQueryImageFormats(VADisplay dpy, VAImageFormat *format_list, int *num_formats)
{
    if (!valid_dpy(dpy) || !format_list || !num_formats) return VA_STATUS_ERROR_INVALID_PARAMETER;
    format_list[0] = (VAImageFormat){
        .fourcc = VA_FOURCC_NV12,
        .byte_order = VA_LSB_FIRST,
        .bits_per_pixel = 12,
    };
    *num_formats = 1;
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateSurfaces(VADisplay dpy, unsigned int format, unsigned int width, unsigned int height,
                          VASurfaceID *surfaces, unsigned int num_surfaces,
                          VASurfaceAttrib *attrib_list, unsigned int num_attribs)
{
    (void)format; (void)attrib_list; (void)num_attribs;
    if (!valid_dpy(dpy) || !surfaces || !width || !height) return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&g_lock);
    unsigned created = 0;
    for (int i = 1; i < MAX_SURFACES && created < num_surfaces; ++i) {
        if (g_surfaces[i].alive) continue;
        uint32_t w = (width + 1u) & ~1u, h = (height + 1u) & ~1u;
        size_t sz = (size_t)w * (size_t)h * 3 / 2;
        uint8_t *mem = calloc(1, sz);
        if (!mem) {
            pthread_mutex_unlock(&g_lock);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        g_surfaces[i] = (mock_surface){ .alive = true, .width = w, .height = h, .nv12 = mem, .nv12_size = sz };
        surfaces[created++] = (VASurfaceID)i;
        ++g_snap.surfaces_created;
    }
    pthread_mutex_unlock(&g_lock);
    return created == num_surfaces ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_ALLOCATION_FAILED;
}

VAStatus vaDestroySurfaces(VADisplay dpy, VASurfaceID *surfaces, int num_surfaces)
{
    if (!valid_dpy(dpy) || !surfaces) return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < num_surfaces; ++i) {
        VASurfaceID id = surfaces[i];
        if (id > 0 && id < MAX_SURFACES && g_surfaces[id].alive) {
            free(g_surfaces[id].nv12);
            g_surfaces[id] = (mock_surface){ 0 };
            ++g_snap.surfaces_destroyed;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateContext(VADisplay dpy, VAConfigID config_id, int picture_width, int picture_height,
                         int flag, VASurfaceID *render_targets, int num_render_targets, VAContextID *context)
{
    (void)flag; (void)render_targets; (void)num_render_targets;
    if (!valid_dpy(dpy) || !context || config_id <= 0 || config_id >= MAX_CONFIGS) return VA_STATUS_ERROR_INVALID_CONFIG;
    pthread_mutex_lock(&g_lock);
    if (!g_configs[config_id].alive) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    for (int i = 1; i < MAX_CONTEXTS; ++i) {
        if (!g_contexts[i].alive) {
            memset(&g_contexts[i], 0, sizeof g_contexts[i]);
            g_contexts[i].alive = true;
            g_contexts[i].config = config_id;
            g_contexts[i].profile = g_configs[config_id].profile;
            g_contexts[i].rc_mode = g_configs[config_id].rc_mode;
            g_contexts[i].width = (uint32_t)picture_width;
            g_contexts[i].height = (uint32_t)picture_height;
            *context = (VAContextID)i;
            ++g_snap.contexts_created;
            pthread_mutex_unlock(&g_lock);
            return VA_STATUS_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_ERROR_ALLOCATION_FAILED;
}

VAStatus vaDestroyContext(VADisplay dpy, VAContextID context)
{
    if (!valid_dpy(dpy) || context <= 0 || context >= MAX_CONTEXTS) return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&g_lock);
    if (g_contexts[context].alive) {
        g_contexts[context].alive = false;
        ++g_snap.contexts_destroyed;
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

static int alloc_buffer_locked(VABufferType type, size_t size, const void *data, VASurfaceID derived_surface)
{
    for (int i = 1; i < MAX_BUFFERS; ++i) {
        if (g_buffers[i].alive) continue;
        memset(&g_buffers[i], 0, sizeof g_buffers[i]);
        g_buffers[i].alive = true;
        g_buffers[i].type = type;
        g_buffers[i].size = size;
        g_buffers[i].derived_surface = derived_surface;
        if (type == VAEncCodedBufferType) {
            g_buffers[i].coded_bytes = calloc(1, CODED_CAP);
            if (!g_buffers[i].coded_bytes) { g_buffers[i].alive = false; return -1; }
            g_buffers[i].coded_seg = (VACodedBufferSegment){
                .size = 0, .bit_offset = 0, .status = 0, .buf = g_buffers[i].coded_bytes, .next = NULL,
            };
        } else if (derived_surface) {
            g_buffers[i].data = g_surfaces[derived_surface].nv12;
        } else if (size > 0) {
            g_buffers[i].data = calloc(1, size);
            if (!g_buffers[i].data) { g_buffers[i].alive = false; return -1; }
            if (data) memcpy(g_buffers[i].data, data, size);
        }
        ++g_snap.buffers_created;
        return i;
    }
    return -1;
}

VAStatus vaCreateBuffer(VADisplay dpy, VAContextID context, VABufferType type, unsigned int size,
                        unsigned int num_elements, void *data, VABufferID *buf_id)
{
    (void)context;
    if (!valid_dpy(dpy) || !buf_id) return VA_STATUS_ERROR_INVALID_PARAMETER;
    pthread_mutex_lock(&g_lock);
    int id = alloc_buffer_locked(type, (size_t)size * (size_t)num_elements, data, 0);
    pthread_mutex_unlock(&g_lock);
    if (id < 0) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    *buf_id = (VABufferID)id;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDestroyBuffer(VADisplay dpy, VABufferID buffer_id)
{
    if (!valid_dpy(dpy) || buffer_id <= 0 || buffer_id >= MAX_BUFFERS) return VA_STATUS_ERROR_INVALID_BUFFER;
    pthread_mutex_lock(&g_lock);
    if (g_buffers[buffer_id].alive) {
        if (!g_buffers[buffer_id].derived_surface) free(g_buffers[buffer_id].data);
        free(g_buffers[buffer_id].coded_bytes);
        g_buffers[buffer_id] = (mock_buffer){ 0 };
        ++g_snap.buffers_destroyed;
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaMapBuffer(VADisplay dpy, VABufferID buf_id, void **pbuf)
{
    if (!valid_dpy(dpy) || !pbuf || buf_id <= 0 || buf_id >= MAX_BUFFERS) return VA_STATUS_ERROR_INVALID_BUFFER;
    pthread_mutex_lock(&g_lock);
    if (!g_buffers[buf_id].alive) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    *pbuf = (g_buffers[buf_id].type == VAEncCodedBufferType) ? (void *)&g_buffers[buf_id].coded_seg : (void *)g_buffers[buf_id].data;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaMapBuffer2(VADisplay dpy, VABufferID buf_id, void **pbuf, uint32_t flags)
{
    (void)flags;
    return vaMapBuffer(dpy, buf_id, pbuf);
}

VAStatus vaUnmapBuffer(VADisplay dpy, VABufferID buf_id)
{
    if (!valid_dpy(dpy) || buf_id <= 0 || buf_id >= MAX_BUFFERS) return VA_STATUS_ERROR_INVALID_BUFFER;
    return VA_STATUS_SUCCESS;
}

VAStatus vaDeriveImage(VADisplay dpy, VASurfaceID surface, VAImage *image)
{
    if (!valid_dpy(dpy) || !image || surface <= 0 || surface >= MAX_SURFACES) return VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_lock(&g_lock);
    if (!g_surfaces[surface].alive) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    int img_id = -1;
    for (int i = 1; i < MAX_IMAGES; ++i) {
        if (!g_images[i].alive) { img_id = i; break; }
    }
    if (img_id < 0) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    mock_surface *surf = &g_surfaces[surface];
    int buf_id = alloc_buffer_locked(VAImageBufferType, surf->nv12_size, NULL, surface);
    if (buf_id < 0) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    g_images[img_id] = (mock_image){ .alive = true, .surface = surface, .buf = (VABufferID)buf_id, .width = surf->width, .height = surf->height };
    memset(image, 0, sizeof *image);
    image->image_id = (VAImageID)img_id;
    image->buf = (VABufferID)buf_id;
    image->format = (VAImageFormat){ .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    image->width = (uint16_t)surf->width;
    image->height = (uint16_t)surf->height;
    image->data_size = (uint32_t)surf->nv12_size;
    image->num_planes = 2;
    image->pitches[0] = surf->width;
    image->pitches[1] = surf->width;
    image->offsets[0] = 0;
    image->offsets[1] = surf->width * surf->height;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaCreateImage(VADisplay dpy, VAImageFormat *format, int width, int height, VAImage *image)
{
    (void)format; (void)width; (void)height; (void)image;
    if (!valid_dpy(dpy)) return VA_STATUS_ERROR_INVALID_DISPLAY;
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus vaDestroyImage(VADisplay dpy, VAImageID image)
{
    if (!valid_dpy(dpy) || image <= 0 || image >= MAX_IMAGES) return VA_STATUS_ERROR_INVALID_IMAGE;
    pthread_mutex_lock(&g_lock);
    if (g_images[image].alive) {
        VABufferID bid = g_images[image].buf;
        g_images[image] = (mock_image){ 0 };
        if (bid > 0 && bid < MAX_BUFFERS && g_buffers[bid].alive) {
            g_buffers[bid] = (mock_buffer){ 0 };
            ++g_snap.buffers_destroyed;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaPutImage(VADisplay dpy, VASurfaceID surface, VAImageID image, int src_x, int src_y,
                    unsigned int src_width, unsigned int src_height, int dest_x, int dest_y,
                    unsigned int dest_width, unsigned int dest_height)
{
    (void)surface; (void)image; (void)src_x; (void)src_y; (void)src_width; (void)src_height;
    (void)dest_x; (void)dest_y; (void)dest_width; (void)dest_height;
    return valid_dpy(dpy) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_DISPLAY;
}

VAStatus vaGetImage(VADisplay dpy, VASurfaceID surface, int x, int y,
                    unsigned int width, unsigned int height, VAImageID image)
{
    (void)surface; (void)x; (void)y; (void)width; (void)height; (void)image;
    return valid_dpy(dpy) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_DISPLAY;
}

VAStatus vaBeginPicture(VADisplay dpy, VAContextID context, VASurfaceID render_target)
{
    if (!valid_dpy(dpy) || context <= 0 || context >= MAX_CONTEXTS) return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&g_lock);
    mock_context *ctx = &g_contexts[context];
    if (!ctx->alive || render_target <= 0 || render_target >= MAX_SURFACES || !g_surfaces[render_target].alive) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    ctx->active_surface = render_target;
    ctx->active_coded_buf = 0;
    ctx->active_idr = false;
    ctx->active_slices = 0;
    ctx->pending_packed_type = 0;
    ctx->pending_packed_bits = 0;
    ctx->stream_len = 0;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaRenderPicture(VADisplay dpy, VAContextID context, VABufferID *buffers, int num_buffers)
{
    if (!valid_dpy(dpy) || context <= 0 || context >= MAX_CONTEXTS || !buffers) return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&g_lock);
    mock_context *ctx = &g_contexts[context];
    if (!ctx->alive) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    const bool hevc = is_hevc_profile(ctx->profile);
    for (int i = 0; i < num_buffers; ++i) {
        VABufferID id = buffers[i];
        if (id <= 0 || id >= MAX_BUFFERS || !g_buffers[id].alive) {
            pthread_mutex_unlock(&g_lock);
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        mock_buffer *buf = &g_buffers[id];
        switch (buf->type) {
        case VAEncSequenceParameterBufferType:
            if (hevc && buf->size >= sizeof(VAEncSequenceParameterBufferHEVC)) {
                const VAEncSequenceParameterBufferHEVC *seq = (const VAEncSequenceParameterBufferHEVC *)buf->data;
                ctx->intra_period = seq->intra_period;
                ctx->intra_idr_period = seq->intra_idr_period;
                ctx->ip_period = seq->ip_period;
            } else if (!hevc && buf->size >= sizeof(VAEncSequenceParameterBufferH264)) {
                const VAEncSequenceParameterBufferH264 *seq = (const VAEncSequenceParameterBufferH264 *)buf->data;
                ctx->intra_period = seq->intra_period;
                ctx->intra_idr_period = seq->intra_idr_period;
                ctx->ip_period = seq->ip_period;
            }
            break;
        case VAEncPictureParameterBufferType:
            if (hevc && buf->size >= sizeof(VAEncPictureParameterBufferHEVC)) {
                const VAEncPictureParameterBufferHEVC *pic = (const VAEncPictureParameterBufferHEVC *)buf->data;
                ctx->active_coded_buf = pic->coded_buf;
                ctx->active_idr = pic->pic_fields.bits.idr_pic_flag != 0;
            } else if (!hevc && buf->size >= sizeof(VAEncPictureParameterBufferH264)) {
                const VAEncPictureParameterBufferH264 *pic = (const VAEncPictureParameterBufferH264 *)buf->data;
                ctx->active_coded_buf = pic->coded_buf;
                ctx->active_idr = pic->pic_fields.bits.idr_pic_flag != 0;
            }
            break;
        case VAEncSliceParameterBufferType:
            ++ctx->active_slices;
            break;
        case VAEncMiscParameterBufferType:
            if (buf->size >= sizeof(VAEncMiscParameterBuffer)) {
                const VAEncMiscParameterBuffer *misc = (const VAEncMiscParameterBuffer *)buf->data;
                if (misc->type == VAEncMiscParameterTypeRateControl &&
                    buf->size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)) {
                    const VAEncMiscParameterRateControl *rc = (const VAEncMiscParameterRateControl *)misc->data;
                    ctx->bits_per_second = rc->bits_per_second;
                    ctx->target_percentage = rc->target_percentage;
                    ctx->window_size = rc->window_size;
                    ctx->max_qp = rc->max_qp;
                } else if (misc->type == VAEncMiscParameterTypeHRD &&
                           buf->size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterHRD)) {
                    const VAEncMiscParameterHRD *hrd = (const VAEncMiscParameterHRD *)misc->data;
                    ctx->hrd_buffer_size = hrd->buffer_size;
                    ctx->hrd_initial_fullness = hrd->initial_buffer_fullness;
                } else if (misc->type == VAEncMiscParameterTypeFrameRate &&
                           buf->size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate)) {
                    const VAEncMiscParameterFrameRate *fr = (const VAEncMiscParameterFrameRate *)misc->data;
                    ctx->framerate = fr->framerate;
                }
            }
            break;
        case VAEncPackedHeaderParameterBufferType:
            if (buf->size >= sizeof(VAEncPackedHeaderParameterBuffer)) {
                const VAEncPackedHeaderParameterBuffer *ph = (const VAEncPackedHeaderParameterBuffer *)buf->data;
                ctx->pending_packed_type = ph->type;
                ctx->pending_packed_bits = ph->bit_length;
            }
            break;
        case VAEncPackedHeaderDataBufferType: {
            size_t bytes = (ctx->pending_packed_bits + 7u) / 8u;
            if (bytes > buf->size) bytes = buf->size;
            if (ctx->stream_len + bytes + 8 <= CODED_CAP) {
                memcpy(ctx->stream_accum + ctx->stream_len, buf->data, bytes);
                ctx->stream_len += bytes;
                if (ctx->pending_packed_type == VAEncPackedHeaderSlice) {
                    // Append minimal non-zero slice body + RBSP stop bit after the packed slice header.
                    static const uint8_t k_tail[4] = { 0x00, 0x00, 0x03, 0x80 };
                    memcpy(ctx->stream_accum + ctx->stream_len, k_tail, sizeof k_tail);
                    ctx->stream_len += sizeof k_tail;
                }
            }
            ctx->pending_packed_bits = 0;
            break;
        }
        default:
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaEndPicture(VADisplay dpy, VAContextID context)
{
    if (!valid_dpy(dpy) || context <= 0 || context >= MAX_CONTEXTS) return VA_STATUS_ERROR_INVALID_CONTEXT;
    pthread_mutex_lock(&g_lock);
    mock_context *ctx = &g_contexts[context];
    if (!ctx->alive || ctx->active_coded_buf <= 0 || ctx->active_coded_buf >= MAX_BUFFERS ||
        !g_buffers[ctx->active_coded_buf].alive) {
        pthread_mutex_unlock(&g_lock);
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    mock_buffer *coded = &g_buffers[ctx->active_coded_buf];
    memcpy(coded->coded_bytes, ctx->stream_accum, ctx->stream_len);
    coded->coded_seg.size = (uint32_t)ctx->stream_len;
    coded->coded_seg.bit_offset = 0;
    coded->coded_seg.status = 0;
    coded->coded_seg.buf = coded->coded_bytes;
    coded->coded_seg.next = NULL;

    if (g_snap.pic_count < BSV_MOCK_VA_MAX_PICS) {
        uint8_t y0 = (ctx->active_surface > 0 && ctx->active_surface < MAX_SURFACES && g_surfaces[ctx->active_surface].nv12)
                   ? g_surfaces[ctx->active_surface].nv12[0] : 0;
        g_snap.pics[g_snap.pic_count++] = (bsv_mock_va_pic){
            .profile = (int)ctx->profile,
            .is_hevc = is_hevc_profile(ctx->profile),
            .is_idr = ctx->active_idr,
            .width = ctx->width,
            .height = ctx->height,
            .intra_period = ctx->intra_period,
            .intra_idr_period = ctx->intra_idr_period,
            .ip_period = ctx->ip_period,
            .rc_mode = ctx->rc_mode,
            .bits_per_second = ctx->bits_per_second,
            .target_percentage = ctx->target_percentage,
            .window_size = ctx->window_size,
            .max_qp = ctx->max_qp,
            .hrd_buffer_size = ctx->hrd_buffer_size,
            .hrd_initial_fullness = ctx->hrd_initial_fullness,
            .framerate = ctx->framerate,
            .slices = ctx->active_slices,
            .surface_y0 = y0,
        };
    }
    ++g_snap.pictures_submitted;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaSyncSurface(VADisplay dpy, VASurfaceID render_target)
{
    if (!valid_dpy(dpy)) return VA_STATUS_ERROR_INVALID_DISPLAY;
    if (render_target <= 0 || render_target >= MAX_SURFACES) return VA_STATUS_ERROR_INVALID_SURFACE;
    pthread_mutex_lock(&g_lock);
    ++g_snap.sync_calls;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}

VAStatus vaSyncBuffer(VADisplay dpy, VABufferID buf_id, uint64_t timeout_ns)
{
    (void)timeout_ns;
    if (!valid_dpy(dpy)) return VA_STATUS_ERROR_INVALID_DISPLAY;
    // FFmpeg n9.0.2 vaapi_encode.c:2328 probes vaSyncBuffer(dpy, VA_INVALID_ID, 0)
    // during init and enables async_encode whenever the return is not UNIMPLEMENTED.
    if (buf_id == VA_INVALID_ID) return VA_STATUS_ERROR_INVALID_BUFFER;
    if (buf_id <= 0 || buf_id >= MAX_BUFFERS) return VA_STATUS_ERROR_INVALID_BUFFER;
    pthread_mutex_lock(&g_lock);
    ++g_snap.sync_calls;
    pthread_mutex_unlock(&g_lock);
    return VA_STATUS_SUCCESS;
}
